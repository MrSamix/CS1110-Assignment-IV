#include "inventory.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <exception>
#include <fstream>
#include <istream>
#include <iterator>
#include <map>
#include <optional>
#include <ostream>
#include <random>
#include <stdexcept>
#include <system_error>
#include <tuple>
#include <unordered_map>
#include <utility>

namespace inventory {
namespace {

namespace fs = std::filesystem;

constexpr std::int64_t kMaxNumber = 1'000'000'000;
constexpr std::size_t kMaxNameLength = 32;
constexpr std::string_view kHeader = "event_id,op,sku,from,to,qty";

// Both input formats share one number syntax: 1 to 1'000'000'000, digits only, no leading zeros.
std::optional<std::int64_t> parse_number(std::string_view text) {
    if (text.empty() || text.front() < '1' || text.front() > '9') {
        return std::nullopt;
    }
    std::int64_t value = 0;
    const char* const end = text.data() + text.size();
    const auto [stop, error] = std::from_chars(text.data(), end, value);
    if (error != std::errc{} || stop != end || value > kMaxNumber) {
        return std::nullopt;
    }
    return value;
}

// ---------------------------------------------------------------- journal rows

struct Event {
    std::string id;
    std::string op;
    std::string sku;
    std::string from;
    std::string to;
    std::int64_t qty;
};

bool same_event(const Event& left, const Event& right) {
    return std::tie(left.id, left.op, left.sku, left.from, left.to, left.qty) ==
           std::tie(right.id, right.op, right.sku, right.from, right.to, right.qty);
}

void require_name(std::string_view text, const std::string& field) {
    const bool valid = !text.empty() && text.size() <= kMaxNameLength &&
                       std::all_of(text.begin(), text.end(), [](char c) {
                           return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
                       });
    if (!valid) {
        throw std::runtime_error(field + " must be 1 to 32 characters from A-Z, 0-9 and _");
    }
}

// A warehouse column is either mandatory or must stay empty, depending on the operation.
void require_warehouse(std::string_view text, const std::string& field, bool expected,
                       const std::string& op) {
    if (expected) {
        require_name(text, field);
    } else if (!text.empty()) {
        throw std::runtime_error(field + " must be empty for " + op);
    }
}

std::array<std::string_view, 6> split_row(std::string_view line) {
    if (line.empty()) {
        throw std::runtime_error("empty line");
    }
    if (std::count(line.begin(), line.end(), ',') != 5) {
        throw std::runtime_error("expected exactly 6 fields");
    }
    std::array<std::string_view, 6> fields;
    for (auto& field : fields) {
        const std::size_t comma = line.find(',');
        field = line.substr(0, comma);
        line.remove_prefix(comma == std::string_view::npos ? line.size() : comma + 1);
    }
    return fields;
}

// Check everything that can be decided from the row alone, without the current balances.
Event parse_event(std::string_view line) {
    const auto [id, op, sku, from, to, qty] = split_row(line);
    require_name(id, "event_id");
    if (op != "RECEIVE" && op != "MOVE" && op != "ISSUE") {
        throw std::runtime_error("op must be RECEIVE, MOVE or ISSUE");
    }
    require_name(sku, "sku");
    require_warehouse(from, "from", op != "RECEIVE", std::string(op));
    require_warehouse(to, "to", op != "ISSUE", std::string(op));
    const auto number = parse_number(qty);
    if (!number) {
        throw std::runtime_error("qty must be an integer from 1 to 1000000000 without leading zeros");
    }
    if (from == to) {
        throw std::runtime_error("event " + std::string(id) + ": MOVE needs two different warehouses");
    }
    return {std::string(id), std::string(op), std::string(sku),
            std::string(from), std::string(to), *number};
}

// Accept LF, CRLF and a missing final line break. A CR that is not part of CRLF stays in the
// line and is rejected later as an invalid character.
bool read_line(std::istream& input, std::string& line) {
    if (!std::getline(input, line)) {
        return false;
    }
    const bool ended_with_lf = !input.eof();
    if (ended_with_lf && !line.empty() && line.back() == '\r') {
        line.pop_back();
    }
    return true;
}

// --------------------------------------------------------------- current state

class Ledger {
public:
    explicit Ledger(std::int64_t max_stock) : max_stock_(max_stock) {}

    void apply(const Event& event) {
        const auto known = applied_.find(event.id);
        if (known == applied_.end()) {
            change_balances(event);
            applied_.emplace(event.id, event);
        } else if (same_event(known->second, event)) {
            ++duplicates_;
        } else {
            throw std::runtime_error("event " + event.id +
                                     ": this ID was already used with different data");
        }
    }

    Report snapshot() const {
        Report report;
        report.applied = applied_.size();
        report.duplicates = duplicates_;
        for (const auto& [key, qty] : balances_) {
            if (qty > 0) {
                report.total_units += qty;
                report.stock.push_back({key.first, key.second, qty});
            }
        }
        return report;
    }

private:
    // RECEIVE has no source and ISSUE has no target, so one routine covers all operations.
    // Both checks run before either balance changes.
    void change_balances(const Event& event) {
        std::int64_t* const source = balance(event.from, event.sku);
        std::int64_t* const target = balance(event.to, event.sku);
        if (source && event.qty > *source) {
            throw std::runtime_error("event " + event.id + ": cannot take " +
                                     std::to_string(event.qty) + " " + event.sku + " from " +
                                     event.from + ", only " + std::to_string(*source) +
                                     " in stock");
        }
        if (target && event.qty > max_stock_ - *target) {
            throw std::runtime_error("event " + event.id + ": cannot add " +
                                     std::to_string(event.qty) + " " + event.sku + " to " +
                                     event.to + ", it holds " + std::to_string(*target) +
                                     " and max_stock is " + std::to_string(max_stock_));
        }
        if (source) {
            *source -= event.qty;
        }
        if (target) {
            *target += event.qty;
        }
    }

    // std::map keeps element addresses stable, so both pointers stay valid after insertion.
    std::int64_t* balance(const std::string& warehouse, const std::string& sku) {
        return warehouse.empty() ? nullptr : &balances_[{warehouse, sku}];
    }

    std::int64_t max_stock_;
    std::size_t duplicates_ = 0;
    std::map<std::pair<std::string, std::string>, std::int64_t> balances_;  // (warehouse, sku)
    std::unordered_map<std::string, Event> applied_;                        // by event_id
};

// ----------------------------------------------------------------------- files

std::runtime_error io_error(std::string message) {
    if (errno != 0) {
        message += ": " + std::generic_category().message(errno);
    }
    return std::runtime_error(message);
}

std::ifstream open_input(const fs::path& path) {
    errno = 0;
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        throw io_error("cannot open file");
    }
    return input;
}

std::string display(const fs::path& path) {
    try {
        return path.string();
    } catch (const std::system_error&) {
        // Windows: the name has characters outside the active code page.
        const auto utf8 = path.u8string();
        return std::string(utf8.begin(), utf8.end());
    }
}

fs::path unused_sibling(const fs::path& destination) {
    std::random_device random;
    for (;;) {
        fs::path candidate = destination.parent_path() /
                             (".inventory-" + std::to_string(random()) + ".tmp");
        if (!fs::exists(fs::symlink_status(candidate))) {
            return candidate;
        }
    }
}

class FileReportPublisher final : public ReportPublisher {
public:
    void publish(const fs::path& destination, std::string_view json) override {
        const fs::path temporary = unused_sibling(destination);
        errno = 0;
        std::ofstream output(temporary, std::ios::binary);
        if (!output) {
            throw io_error("cannot create a temporary file for the report");
        }
        // From here on the temporary file is ours and must not outlive a failure.
        try {
            output.write(json.data(), static_cast<std::streamsize>(json.size()));
            output.close();
            if (!output) {
                throw io_error("cannot write the report");
            }
            std::error_code error;
            fs::rename(temporary, destination, error);
            if (error) {
                throw std::runtime_error("cannot replace the report: " + error.message());
            }
        } catch (...) {
            std::error_code ignored;
            fs::remove(temporary, ignored);
            throw;
        }
    }
};

}  // namespace

Config read_config(std::istream& input) {
    const std::string text{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    std::string_view rest = text;
    const auto skip_space = [&rest] {
        rest.remove_prefix(std::min(rest.find_first_not_of(" \t\r\n"), rest.size()));
    };
    const auto expect = [&](std::string_view token) {
        skip_space();
        if (rest.substr(0, token.size()) != token) {
            throw std::runtime_error("invalid configuration: expected " + std::string(token));
        }
        rest.remove_prefix(token.size());
    };

    expect("{");
    expect("\"max_stock\"");
    expect(":");
    skip_space();
    const std::string_view digits = rest.substr(0, rest.find_first_not_of("0123456789"));
    const auto max_stock = parse_number(digits);
    if (!max_stock) {
        throw std::runtime_error("invalid configuration: max_stock must be an integer from 1 to "
                                 "1000000000 without leading zeros");
    }
    rest.remove_prefix(digits.size());
    expect("}");
    skip_space();
    if (!rest.empty()) {
        throw std::runtime_error("invalid configuration: unexpected data after the object");
    }
    return {*max_stock};
}

Report replay(std::istream& csv, const Config& config) {
    Ledger ledger(config.max_stock);
    std::string line;
    const bool has_header = read_line(csv, line);
    if (!csv.bad() && (!has_header || line != kHeader)) {
        throw std::runtime_error("line 1: the header must be " + std::string(kHeader));
    }
    for (std::size_t number = 2; read_line(csv, line); ++number) {
        try {
            ledger.apply(parse_event(line));
        } catch (const std::runtime_error& error) {
            throw std::runtime_error("line " + std::to_string(number) + ": " + error.what());
        }
    }
    if (csv.bad()) {
        throw std::runtime_error("cannot read the journal");
    }
    return ledger.snapshot();
}

// Names come from replay, which only lets through characters that need no JSON escaping.
// std::to_string is used instead of a stream so that the output does not depend on the locale.
std::string render_json(const Report& report) {
    std::string json = "{\n  \"applied\": " + std::to_string(report.applied) +
                       ",\n  \"duplicates\": " + std::to_string(report.duplicates) +
                       ",\n  \"total_units\": " + std::to_string(report.total_units) +
                       ",\n  \"stock\": [";
    const char* separator = "\n";
    for (const auto& entry : report.stock) {
        json += separator;
        json += "    {\"warehouse\": \"" + entry.warehouse + "\", \"sku\": \"" + entry.sku +
                "\", \"qty\": " + std::to_string(entry.qty) + "}";
        separator = ",\n";
    }
    json += report.stock.empty() ? "]\n}\n" : "\n  ]\n}\n";
    return json;
}

int run_with_publisher(const fs::path& config_path,
                       const fs::path& events_path,
                       const fs::path& report_path,
                       ReportPublisher& publisher,
                       std::ostream& errors) {
    const fs::path* current = &config_path;  // The file to blame if this step fails.
    try {
        std::ifstream config_input = open_input(config_path);
        const Config config = read_config(config_input);

        current = &events_path;
        std::ifstream events_input = open_input(events_path);
        const std::string json = render_json(replay(events_input, config));

        current = &report_path;
        publisher.publish(report_path, json);
        return 0;
    } catch (const std::exception& error) {
        errors << "inventory: " << display(*current) << ": " << error.what() << '\n';
        return 1;
    }
}

int run(const fs::path& config_path,
        const fs::path& events_path,
        const fs::path& report_path,
        std::ostream& errors) {
    FileReportPublisher publisher;
    return run_with_publisher(config_path, events_path, report_path, publisher, errors);
}

}  // namespace inventory
