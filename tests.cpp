#include "inventory.hpp"

#include <exception>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

namespace fs = std::filesystem;

const std::string kHeader = "event_id,op,sku,from,to,qty\n";

// The same content as examples/events.csv and examples/expected.json.
const std::string kExampleJournal = kHeader +
                                    "E01,RECEIVE,SCOPE,,LAB_A,6\n"
                                    "E02,MOVE,SCOPE,LAB_A,LAB_B,4\n"
                                    "E03,ISSUE,SCOPE,LAB_B,,3\n"
                                    "E02,MOVE,SCOPE,LAB_A,LAB_B,4\n"
                                    "E04,RECEIVE,METER,,LAB_A,2\n";
const std::string kExampleReport =
    "{\n"
    "  \"applied\": 4,\n"
    "  \"duplicates\": 1,\n"
    "  \"total_units\": 5,\n"
    "  \"stock\": [\n"
    "    {\"warehouse\": \"LAB_A\", \"sku\": \"METER\", \"qty\": 2},\n"
    "    {\"warehouse\": \"LAB_A\", \"sku\": \"SCOPE\", \"qty\": 2},\n"
    "    {\"warehouse\": \"LAB_B\", \"sku\": \"SCOPE\", \"qty\": 1}\n"
    "  ]\n"
    "}\n";

// -------------------------------------------------------------------- helpers

void require(bool condition, const std::string& message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

void require_contains(const std::string& text, std::initializer_list<std::string> parts) {
    for (const auto& part : parts) {
        require(text.find(part) != std::string::npos,
                "expected \"" + part + "\" in \"" + text + "\"");
    }
}

inventory::Config parse_config(const std::string& text) {
    std::istringstream input(text);
    return inventory::read_config(input);
}

inventory::Report replay_text(const std::string& journal, std::int64_t max_stock) {
    std::istringstream input(journal);
    return inventory::replay(input, {max_stock});
}

// Expect std::runtime_error from replay and check its message.
void require_rejected(const std::string& journal, std::int64_t max_stock,
                      std::initializer_list<std::string> message_parts) {
    std::string message;
    try {
        replay_text(journal, max_stock);
    } catch (const std::runtime_error& error) {
        message = error.what();
    }
    require(!message.empty(), "journal should be rejected: " + journal);
    require_contains(message, message_parts);
}

std::string describe(const inventory::Report& report) {
    std::string text;
    for (const auto& entry : report.stock) {
        text += entry.warehouse + "/" + entry.sku + "=" + std::to_string(entry.qty) + " ";
    }
    return text;
}

void require_stock(const inventory::Report& report, const std::string& expected) {
    require(describe(report) == expected,
            "expected stock \"" + expected + "\", got \"" + describe(report) + "\"");
}

// A fresh directory with a valid configuration, removed at the end of the test.
class Workspace {
public:
    Workspace()
        : root(fs::temp_directory_path() /
               ("inventory-tests-" + std::to_string(std::random_device{}()))) {
        require(fs::create_directory(root), "cannot create a directory for the test");
        write(config, "{\"max_stock\": 10}\n");
    }
    ~Workspace() {
        std::error_code ignored;
        fs::remove_all(root, ignored);
    }
    Workspace(const Workspace&) = delete;
    Workspace& operator=(const Workspace&) = delete;

    static void write(const fs::path& path, std::string_view content) {
        std::ofstream output(path, std::ios::binary);
        output << content;
        output.close();
        require(!output.fail(), "cannot write a test file");
    }
    static std::string read(const fs::path& path) {
        std::ifstream input(path, std::ios::binary);
        require(input.is_open(), "cannot read a test file");
        return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    }

    std::size_t file_count() const {
        return static_cast<std::size_t>(
            std::distance(fs::directory_iterator(root), fs::directory_iterator()));
    }

    const fs::path root;
    const fs::path config = root / "config.json";
    const fs::path events = root / "events.csv";
    const fs::path report = root / "report.json";
};

// Records calls instead of writing files and optionally simulates a failed write.
class FakePublisher final : public inventory::ReportPublisher {
public:
    void publish(const fs::path& destination, std::string_view json) override {
        ++calls;
        last_destination = destination;
        last_json = json;
        if (fail) {
            throw std::runtime_error("simulated disk failure");
        }
    }

    bool fail = false;
    int calls = 0;
    fs::path last_destination;
    std::string last_json;
};

// -------------------------------------------------------- unit: configuration

void accepts_config_with_whitespace() {
    std::istringstream input("{\n  \"max_stock\" : 5\n}\n");
    require(inventory::read_config(input).max_stock == 5, "max_stock should be 5");
    require(parse_config("\r\n\t {\r\n\t\"max_stock\"\t:\r\n 7 \r\n}\r\n \t").max_stock == 7,
            "CRLF and tabs should be accepted between all tokens");
}

void accepts_config_bounds() {
    require(parse_config("{\"max_stock\":1}").max_stock == 1, "1 should be accepted");
    require(parse_config("{\"max_stock\":1000000000}").max_stock == 1'000'000'000,
            "1000000000 should be accepted");
}

void rejects_invalid_config() {
    const std::string invalid[] = {
        "",
        "{}",
        "[]",
        "{\"max_stock\":}",
        "{\"max_stock\":0}",
        "{\"max_stock\":05}",
        "{\"max_stock\":-5}",
        "{\"max_stock\":+5}",
        "{\"max_stock\":5.0}",
        "{\"max_stock\":5e1}",
        "{\"max_stock\":1 0}",
        "{\"max_stock\":1000000001}",
        "{\"max_stock\":99999999999999999999999999}",
        "{\"max_stock\":\"5\"}",
        "{\"max_stock\":null}",
        "{\"max_stock\" 5}",
        "{\"max_stock\":5",
        "\"max_stock\":5}",
        "{\"max_stock\":5,}",
        "{\"max_stock\":5}}",
        "{\"max_stock\":5} x",
        "{\"max_stock\":5}{\"max_stock\":5}",
        "{\"max_stock\":5,\"max_stock\":5}",
        "{\"max_stock\":5,\"extra\":1}",
        "{\"extra\":1,\"max_stock\":5}",
        "{\"MAX_STOCK\":5}",
        "{\" max_stock\":5}",
        "{\"max\\u005fstock\":5}",
        "{max_stock:5}",
        "{'max_stock':5}",
        "{\"max_stock\":\v5}",
        "\xEF\xBB\xBF{\"max_stock\":5}",
        std::string("{\"max_stock\":5}\0", 16),
    };
    for (const auto& text : invalid) {
        bool rejected = false;
        try {
            parse_config(text);
        } catch (const std::runtime_error&) {
            rejected = true;
        }
        require(rejected, "configuration should be rejected: " + text);
    }
}

// ------------------------------------------------------- unit: journal format

void accepts_header_only_journal() {
    for (const std::string header : {"event_id,op,sku,from,to,qty", "event_id,op,sku,from,to,qty\n",
                                     "event_id,op,sku,from,to,qty\r\n"}) {
        const auto report = replay_text(header, 5);
        require(report.applied == 0 && report.duplicates == 0 && report.total_units == 0 &&
                    report.stock.empty(),
                "a journal without events should give an empty report");
    }
}

void accepts_field_bounds() {
    const std::string name = "ABCXYZ_0123456789_ABCXYZ_0123456";
    require(name.size() == 32, "the test name should have 32 characters");
    const auto report = replay_text(
        kHeader + name + ",RECEIVE," + name + ",," + name + ",1000000000\n", 1'000'000'000);
    require_stock(report, name + "/" + name + "=1000000000 ");
}

void rejects_invalid_header() {
    const std::string invalid[] = {
        "",
        "\n",
        "E1,RECEIVE,SCOPE,,LAB_A,1\n",
        "event_id,op,sku,from,to\n",
        "event_id,op,sku,from,to,qty,\n",
        "event_id,op,sku,from,to,qty \n",
        "Event_id,op,sku,from,to,qty\n",
        "event_id,op,sku,from,to,qty\r\r\n",
        "\xEF\xBB\xBF" "event_id,op,sku,from,to,qty\n",
    };
    for (const auto& journal : invalid) {
        require_rejected(journal, 5, {"line 1:"});
    }
}

void rejects_invalid_rows() {
    const std::string invalid[] = {
        "",
        " ",
        "E2,RECEIVE,SCOPE,,LAB_A",
        "E2,RECEIVE,SCOPE,,LAB_A,1,",
        "E2;RECEIVE;SCOPE;;LAB_A;1",
        // Names.
        ",RECEIVE,SCOPE,,LAB_A,1",
        "E2,RECEIVE,,,LAB_A,1",
        "e2,RECEIVE,SCOPE,,LAB_A,1",
        "E-2,RECEIVE,SCOPE,,LAB_A,1",
        " E2,RECEIVE,SCOPE,,LAB_A,1",
        "E2,RECEIVE,SCOPE ,,LAB_A,1",
        "E2,RECEIVE,\"SCOPE\",,LAB_A,1",
        "E2,RECEIVE,SCOPE,,LAB A,1",
        "ABCXYZ_0123456789_ABCXYZ_01234567,RECEIVE,SCOPE,,LAB_A,1",
        // Quantity.
        "E2,RECEIVE,SCOPE,,LAB_A,",
        "E2,RECEIVE,SCOPE,,LAB_A,0",
        "E2,RECEIVE,SCOPE,,LAB_A,01",
        "E2,RECEIVE,SCOPE,,LAB_A,-1",
        "E2,RECEIVE,SCOPE,,LAB_A,+1",
        "E2,RECEIVE,SCOPE,,LAB_A,1.0",
        "E2,RECEIVE,SCOPE,,LAB_A,1 ",
        "E2,RECEIVE,SCOPE,,LAB_A,1\r\r",
        "E2,RECEIVE,SCOPE,,LAB_A,1000000001",
        "E2,RECEIVE,SCOPE,,LAB_A,99999999999999999999999999",
        // Operation and its warehouses.
        "E2,,SCOPE,,LAB_A,1",
        "E2,receive,SCOPE,,LAB_A,1",
        "E2,RETURN,SCOPE,,LAB_A,1",
        "E2,RECEIVE,SCOPE,LAB_A,LAB_B,1",
        "E2,RECEIVE,SCOPE,,,1",
        "E2,MOVE,SCOPE,,LAB_B,1",
        "E2,MOVE,SCOPE,LAB_A,,1",
        "E2,MOVE,SCOPE,LAB_A,LAB_A,1",
        "E2,ISSUE,SCOPE,LAB_A,LAB_B,1",
        "E2,ISSUE,SCOPE,,,1",
    };
    for (const auto& row : invalid) {
        // The bad row is physical line 3: after the header and one valid event.
        // The limit is far above any valid qty, so only the format check can reject the row.
        require_rejected(kHeader + "E1,RECEIVE,SCOPE,,LAB_A,5\n" + row +
                             "\nE3,ISSUE,SCOPE,LAB_A,,1\n",
                         1'000'000'000'000, {"line 3:"});
    }
}

void rejects_trailing_empty_line_and_stray_cr() {
    require_rejected(kHeader + "E1,RECEIVE,SCOPE,,LAB_A,1\n\n", 5, {"line 3:", "empty line"});
    require_rejected(kHeader + "E1,RECEIVE,SCOPE,,LAB_A,1\r", 5, {"line 2:", "qty"});
}

void counts_physical_lines_with_repeats() {
    require_rejected(kHeader + "E1,RECEIVE,SCOPE,,LAB_A,1\r\nE1,RECEIVE,SCOPE,,LAB_A,1\r\n"
                               "E1,RECEIVE,SCOPE,,LAB_A,1\r\nbroken\r\n",
                     5, {"line 5:"});
}

// ---------------------------------------------- unit: operations and the limit

void applies_each_operation() {
    const std::string receive = kHeader + "E1,RECEIVE,SCOPE,,LAB_A,5\n";
    const std::string move = receive + "E2,MOVE,SCOPE,LAB_A,LAB_B,2\n";
    const std::string issue = move + "E3,ISSUE,SCOPE,LAB_A,,1\n";
    require_stock(replay_text(receive, 5), "LAB_A/SCOPE=5 ");
    require_stock(replay_text(move, 5), "LAB_A/SCOPE=3 LAB_B/SCOPE=2 ");
    require_stock(replay_text(issue, 5), "LAB_A/SCOPE=2 LAB_B/SCOPE=2 ");
    require(replay_text(issue, 5).total_units == 4, "expected four units in total");
}

void accepts_exact_limit() {
    require_stock(replay_text(kHeader + "E1,RECEIVE,SCOPE,,LAB_A,3\n"
                                        "E2,RECEIVE,SCOPE,,LAB_A,2\n"
                                        "E3,RECEIVE,SCOPE,,LAB_B,1\n"
                                        "E4,MOVE,SCOPE,LAB_A,LAB_B,4\n",
                              5),
                  "LAB_A/SCOPE=1 LAB_B/SCOPE=5 ");
}

void rejects_receive_above_limit() {
    require_rejected(kHeader + "E1,RECEIVE,SCOPE,,LAB_A,6\n", 5, {"line 2:", "E1", "max_stock"});
    require_rejected(kHeader + "E1,RECEIVE,SCOPE,,LAB_A,5\nE2,RECEIVE,SCOPE,,LAB_A,1\n", 5,
                     {"line 3:", "E2", "max_stock"});
}

void rejects_move_above_target_limit() {
    require_rejected(kHeader + "E1,RECEIVE,SCOPE,,LAB_A,5\n"
                               "E2,RECEIVE,SCOPE,,LAB_B,4\n"
                               "E3,MOVE,SCOPE,LAB_A,LAB_B,2\n",
                     5, {"line 4:", "E3", "LAB_B", "max_stock"});
}

void limits_each_pair_separately() {
    const auto report = replay_text(kHeader + "E1,RECEIVE,SCOPE,,LAB_A,5\n"
                                              "E2,RECEIVE,METER,,LAB_A,5\n"
                                              "E3,RECEIVE,SCOPE,,LAB_B,5\n",
                                    5);
    require_stock(report, "LAB_A/METER=5 LAB_A/SCOPE=5 LAB_B/SCOPE=5 ");
}

void rejects_taking_more_than_stock() {
    const std::string receive = kHeader + "E1,RECEIVE,SCOPE,,LAB_A,2\n";
    require_rejected(receive + "E2,ISSUE,SCOPE,LAB_A,,3\n", 5, {"line 3:", "E2", "LAB_A"});
    require_rejected(receive + "E2,MOVE,SCOPE,LAB_A,LAB_B,3\n", 5, {"line 3:", "E2", "LAB_A"});
    // Stock of another item or in another warehouse does not help.
    require_rejected(receive + "E2,ISSUE,METER,LAB_A,,1\n", 5, {"line 3:", "E2"});
    require_rejected(receive + "E2,ISSUE,SCOPE,LAB_B,,1\n", 5, {"line 3:", "E2"});
}

// ------------------------------------------------------ unit: repeats and IDs

void repeats_do_not_apply_twice() {
    std::istringstream journal(
        "event_id,op,sku,from,to,qty\r\n"
        "E1,RECEIVE,SCOPE,,LAB_A,4\r\n"
        "E2,ISSUE,SCOPE,LAB_A,,3\r\n"
        "E2,ISSUE,SCOPE,LAB_A,,3");
    const auto report = inventory::replay(journal, {5});
    require(report.applied == 2, "expected two applied events");
    require(report.duplicates == 1, "expected one duplicate");
    require(report.total_units == 1, "expected one unit across all warehouses");
    require(report.stock.size() == 1, "expected one stock entry");
    const auto& entry = report.stock.front();
    require(entry.warehouse == "LAB_A" && entry.sku == "SCOPE" && entry.qty == 1,
            "expected one SCOPE at LAB_A");
}

void skips_repeats_after_state_changes() {
    // When E1 repeats the warehouse is full, when E2 repeats it is empty.
    const auto report = replay_text(kHeader + "E1,RECEIVE,SCOPE,,LAB_A,5\n"
                                              "E1,RECEIVE,SCOPE,,LAB_A,5\n"
                                              "E2,MOVE,SCOPE,LAB_A,LAB_B,5\n"
                                              "E3,ISSUE,SCOPE,LAB_B,,4\n"
                                              "E2,MOVE,SCOPE,LAB_A,LAB_B,5\n"
                                              "E1,RECEIVE,SCOPE,,LAB_A,5\n",
                                    5);
    require(report.applied == 3, "expected three applied events");
    require(report.duplicates == 3, "expected three duplicates");
    require_stock(report, "LAB_B/SCOPE=1 ");
}

void rejects_conflicting_id() {
    const std::string start = kHeader + "E1,RECEIVE,SCOPE,,LAB_A,5\nE2,MOVE,SCOPE,LAB_A,LAB_B,1\n";
    const std::string conflicting[] = {
        "E2,ISSUE,SCOPE,LAB_A,,1",
        "E2,MOVE,METER,LAB_A,LAB_B,1",
        "E2,MOVE,SCOPE,LAB_C,LAB_B,1",
        "E2,MOVE,SCOPE,LAB_A,LAB_C,1",
        "E2,MOVE,SCOPE,LAB_A,LAB_B,2",
        // Impossible as a new operation, but still reported as a conflict.
        "E2,MOVE,SCOPE,LAB_A,LAB_B,1000",
    };
    for (const auto& row : conflicting) {
        require_rejected(start + row + "\n", 5, {"line 4:", "E2", "different data"});
    }
}

void checks_format_before_repeats() {
    require_rejected(kHeader + "E1,RECEIVE,SCOPE,,LAB_A,5\nE1,RECEIVE,SCOPE,,LAB_A,05\n", 5,
                     {"line 3:", "qty"});
}

// ------------------------------------------------------------ unit: the report

void sorts_stock_and_omits_zero_balances() {
    const auto report = replay_text(kHeader + "E1,RECEIVE,SCOPE,,LAB_B,1\n"
                                              "E2,RECEIVE,SCOPE,,LAB_A,2\n"
                                              "E3,RECEIVE,METER,,LAB_A,3\n"
                                              "E4,RECEIVE,CABLE,,LAB_A,4\n"
                                              "E5,RECEIVE,SCOPE,,LAB_10,5\n"
                                              "E6,RECEIVE,SCOPE,,LAB,1\n"
                                              "E7,RECEIVE,ADAPTER,,LAB_A,5\n"
                                              "E8,ISSUE,ADAPTER,LAB_A,,5\n",
                                    5);
    require_stock(report,
                  "LAB/SCOPE=1 LAB_10/SCOPE=5 LAB_A/CABLE=4 LAB_A/METER=3 LAB_A/SCOPE=2 "
                  "LAB_B/SCOPE=1 ");
}

void sums_beyond_32_bits() {
    const auto report = replay_text(kHeader + "E1,RECEIVE,SCOPE,,LAB_A,1000000000\n"
                                              "E2,RECEIVE,SCOPE,,LAB_B,1000000000\n"
                                              "E3,RECEIVE,SCOPE,,LAB_C,1000000000\n",
                                    1'000'000'000);
    require(report.total_units == 3'000'000'000LL, "expected three billion units in total");
    require_contains(inventory::render_json(report), {"\"total_units\": 3000000000,"});
}

void renders_json() {
    require(inventory::render_json(replay_text(kExampleJournal, 10)) == kExampleReport,
            "the example journal should give the example report");
    require(inventory::render_json({}) ==
                "{\n  \"applied\": 0,\n  \"duplicates\": 0,\n  \"total_units\": 0,\n"
                "  \"stock\": []\n}\n",
            "an empty report should still have all four fields");
}

// ---------------------------------------------------------- integration: files

void replaces_old_report() {
    const Workspace files;
    files.write(files.events, kExampleJournal);
    files.write(files.report, "old report that is much longer than nothing\n");
    for (int attempt = 0; attempt < 2; ++attempt) {
        std::ostringstream errors;
        require(inventory::run(files.config, files.events, files.report, errors) == 0,
                "expected exit code 0, got: " + errors.str());
        require(errors.str().empty(), "a successful run should print nothing");
        require(files.read(files.report) == kExampleReport,
                "every run should write the same expected bytes");
    }
    require(files.file_count() == 3, "no temporary files should remain");
}

void missing_input_keeps_old_report() {
    const Workspace files;
    files.write(files.events, kExampleJournal);
    files.write(files.report, "old\r\nreport");
    const fs::path missing = files.root / "missing.file";

    std::ostringstream config_errors;
    require(inventory::run(missing, files.events, files.report, config_errors) == 1,
            "a missing configuration should give exit code 1");
    require_contains(config_errors.str(), {missing.string(), "cannot open"});

    std::ostringstream events_errors;
    require(inventory::run(files.config, missing, files.report, events_errors) == 1,
            "a missing journal should give exit code 1");
    require_contains(events_errors.str(), {missing.string(), "cannot open"});

    require(files.read(files.report) == "old\r\nreport", "the old report should not change");
    require(files.file_count() == 3, "no new files should appear");
}

void error_in_last_row_keeps_old_report() {
    const Workspace files;
    files.write(files.events, kExampleJournal + "E05,ISSUE,SCOPE,LAB_B,,2");
    files.write(files.report, "old\r\nreport");
    std::ostringstream errors;
    require(inventory::run(files.config, files.events, files.report, errors) == 1,
            "expected exit code 1");
    require_contains(errors.str(), {files.events.string(), "line 7:", "E05"});
    require(files.read(files.report) == "old\r\nreport", "the old report should not change");
    require(files.file_count() == 3, "no new files should appear");
}

void invalid_config_creates_no_report() {
    const Workspace files;
    files.write(files.config, "{\"max_stock\": 0}");
    files.write(files.events, kExampleJournal);
    std::ostringstream errors;
    require(inventory::run(files.config, files.events, files.report, errors) == 1,
            "expected exit code 1");
    require_contains(errors.str(), {files.config.string(), "max_stock"});
    require(!fs::exists(files.report), "no report should be created");
    require(files.file_count() == 2, "no new files should appear");
}

void failed_rename_removes_only_own_temporary_file() {
    const Workspace files;
    files.write(files.events, kExampleJournal);
    files.write(files.root / ".inventory-1.tmp", "left by someone else");
    // A non-empty directory cannot be replaced by a file, so the final rename fails.
    fs::create_directory(files.report);
    files.write(files.report / "keep.txt", "keep");

    std::ostringstream errors;
    require(inventory::run(files.config, files.events, files.report, errors) == 1,
            "expected exit code 1");
    require_contains(errors.str(), {files.report.string(), "cannot replace the report"});
    require(files.read(files.report / "keep.txt") == "keep", "the destination should not change");
    require(files.read(files.root / ".inventory-1.tmp") == "left by someone else",
            "files of other programs should not change");
    require(files.file_count() == 4, "the temporary file should be removed");
}

void missing_report_directory_is_an_error() {
    const Workspace files;
    files.write(files.events, kExampleJournal);
    const fs::path report = files.root / "missing" / "report.json";
    std::ostringstream errors;
    require(inventory::run(files.config, files.events, report, errors) == 1,
            "expected exit code 1");
    require_contains(errors.str(), {report.string(), "cannot create"});
    require(files.file_count() == 2, "no new files should appear");
}

// ------------------------------------------- integration: substitute publisher

void publishes_valid_journal_once() {
    const Workspace files;
    files.write(files.events, kExampleJournal);
    FakePublisher publisher;
    std::ostringstream errors;
    require(inventory::run_with_publisher(files.config, files.events, files.report, publisher,
                                          errors) == 0,
            "expected exit code 0, got: " + errors.str());
    require(publisher.calls == 1, "the publisher should be called exactly once");
    require(publisher.last_destination == files.report, "expected the requested report path");
    require(publisher.last_json == kExampleReport, "expected the complete report");
    require(!fs::exists(files.report), "only the publisher may write the report");
}

void does_not_publish_invalid_input() {
    const Workspace files;
    FakePublisher publisher;
    std::ostringstream errors;
    const auto run = [&] {
        return inventory::run_with_publisher(files.config, files.events, files.report, publisher,
                                             errors);
    };
    require(run() == 1, "a missing journal should give exit code 1");
    files.write(files.events, kExampleJournal + "broken\n");
    require(run() == 1, "a malformed last row should give exit code 1");
    files.write(files.events, kExampleJournal + "E04,RECEIVE,METER,,LAB_A,3\n");
    require(run() == 1, "a conflicting ID should give exit code 1");
    files.write(files.events, kExampleJournal + "E05,RECEIVE,METER,,LAB_A,9\n");
    require(run() == 1, "exceeding the limit should give exit code 1");
    files.write(files.events, kExampleJournal);
    files.write(files.config, "{}");
    require(run() == 1, "an invalid configuration should give exit code 1");
    require(publisher.calls == 0, "the publisher should never be called");
}

void reports_failed_publication() {
    const Workspace files;
    files.write(files.events, kExampleJournal);
    files.write(files.report, "old\r\nreport");
    FakePublisher publisher;
    publisher.fail = true;
    std::ostringstream errors;
    require(inventory::run_with_publisher(files.config, files.events, files.report, publisher,
                                          errors) == 1,
            "expected exit code 1");
    require(publisher.calls == 1, "a failed publication should not be retried");
    require_contains(errors.str(), {files.report.string(), "simulated disk failure"});
    require(files.read(files.report) == "old\r\nreport", "the old report should not change");
}

}  // namespace

int main() {
    const struct Test {
        const char* name;
        void (*run)();
    } tests[] = {
        {"configuration accepts whitespace", accepts_config_with_whitespace},
        {"configuration accepts bounds", accepts_config_bounds},
        {"configuration rejects invalid input", rejects_invalid_config},
        {"journal may contain only a header", accepts_header_only_journal},
        {"journal accepts field bounds", accepts_field_bounds},
        {"journal rejects an invalid header", rejects_invalid_header},
        {"journal rejects invalid rows", rejects_invalid_rows},
        {"journal rejects a trailing empty line and a stray CR",
         rejects_trailing_empty_line_and_stray_cr},
        {"journal errors use physical line numbers", counts_physical_lines_with_repeats},
        {"each operation changes balances", applies_each_operation},
        {"exact limit accepted", accepts_exact_limit},
        {"receive above limit rejected", rejects_receive_above_limit},
        {"move above target limit rejected", rejects_move_above_target_limit},
        {"limit applies to each pair separately", limits_each_pair_separately},
        {"taking more than stock rejected", rejects_taking_more_than_stock},
        {"repeated events applied once", repeats_do_not_apply_twice},
        {"repeats skipped after state changes", skips_repeats_after_state_changes},
        {"conflicting ID rejected", rejects_conflicting_id},
        {"format checked before repeats", checks_format_before_repeats},
        {"stock sorted without zero balances", sorts_stock_and_omits_zero_balances},
        {"total exceeds 32 bits", sums_beyond_32_bits},
        {"JSON has the expected bytes", renders_json},
        {"files: old report replaced", replaces_old_report},
        {"files: missing input keeps old report", missing_input_keeps_old_report},
        {"files: error in last row keeps old report", error_in_last_row_keeps_old_report},
        {"files: invalid configuration creates no report", invalid_config_creates_no_report},
        {"files: failed rename removes only own temporary file",
         failed_rename_removes_only_own_temporary_file},
        {"files: missing report directory is an error", missing_report_directory_is_an_error},
        {"publisher: called once for a valid journal", publishes_valid_journal_once},
        {"publisher: not called for invalid input", does_not_publish_invalid_input},
        {"publisher: failure reported", reports_failed_publication},
    };
    int failed = 0;
    for (const auto& test : tests) {
        try {
            test.run();
        } catch (const std::exception& error) {
            ++failed;
            std::cerr << "FAIL " << test.name << ": " << error.what() << '\n';
        }
    }
    std::cout << std::size(tests) - static_cast<std::size_t>(failed) << " of " << std::size(tests)
              << " tests passed\n";
    return failed == 0 ? 0 : 1;
}
