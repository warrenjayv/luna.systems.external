#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace Printer {

enum class Align {
    Left,
    Right
};

struct ColumnSpec {
    std::string label;
    size_t width = 12;
    Align align = Align::Left;
};

struct TableSpec {
    std::string headerLine;          // Optional summary/status line above the table
    std::string emptyMessage;        // Shown when rows is empty
    std::vector<ColumnSpec> columns; // Column count = columns.size()
    size_t dividerWidth = 0;         // 0 = auto-compute from columns + separators

    size_t ColumnCount() const { return columns.size(); }
};

// Normalizes "1", "tty1", or "/dev/tty1" into a consistent channel path.
std::string NormalizeTtyPath(const std::string& channel);

// Folds a 64-bit address into "[ 0xXXXX]" matching FilterAllWorker's key format.
std::string FormatFoldedHexKey(uintptr_t address);

// Builds the standard FilterAllWorker table schema.
TableSpec MakeFilterAllTableSpec(const std::string& headerLine, float activeMaxRange);

// Renders header, divider, rows (each row must match spec.ColumnCount()), and footer.
std::string RenderTable(const TableSpec& spec, const std::vector<std::vector<std::string>>& rows);

// Writes raw text to a tty# channel (thread-safe per channel).
bool WriteRawToTty(const std::string& channel, const std::string& text);

// Renders and writes a standardized table to a tty# channel.
bool WriteTableToTty(const std::string& channel,
                     const TableSpec& spec,
                     const std::vector<std::vector<std::string>>& rows);

} //\ namespace Printer