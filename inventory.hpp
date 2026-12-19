#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iosfwd>
#include <string>
#include <string_view>
#include <vector>

namespace inventory {

struct Config {
    std::int64_t max_stock;
};

struct StockEntry {
    std::string warehouse;
    std::string sku;
    std::int64_t qty;
};

struct Report {
    std::size_t applied = 0;
    std::size_t duplicates = 0;
    std::int64_t total_units = 0;
    std::vector<StockEntry> stock;
};

class ReportPublisher {
public:
    virtual ~ReportPublisher() = default;

    // Throw std::runtime_error if the report cannot be published.
    virtual void publish(const std::filesystem::path& destination, std::string_view json) = 0;
};

// Signal invalid configuration with std::runtime_error.
Config read_config(std::istream& input);

// Return a sorted snapshot. Invalid events throw std::runtime_error with a line number.
Report replay(std::istream& csv, const Config& config);

std::string render_json(const Report& report);

// Use the supplied publisher to test whether and when a report is published.
int run_with_publisher(const std::filesystem::path& config_path,
                       const std::filesystem::path& events_path,
                       const std::filesystem::path& report_path,
                       ReportPublisher& publisher,
                       std::ostream& errors);

// Return 0 on success or 1 after printing a diagnostic to errors.
int run(const std::filesystem::path& config_path,
        const std::filesystem::path& events_path,
        const std::filesystem::path& report_path,
        std::ostream& errors);

}  // namespace inventory
