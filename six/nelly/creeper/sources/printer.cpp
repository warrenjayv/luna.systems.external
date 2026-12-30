#include "printer.h"

#include <algorithm>
#include <iomanip>
#include <map>
#include <mutex>
#include <sstream>

#if defined(_WIN32)
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace Printer {

namespace {

std::mutex g_channelMapMutex;
std::map<std::string, std::mutex> g_channelMutexes;

std::mutex& GetChannelMutex(const std::string& normalizedChannel) {
    std::lock_guard<std::mutex> lock(g_channelMapMutex);
    return g_channelMutexes[normalizedChannel];
}

std::string FormatCell(const std::string& value, const ColumnSpec& col) {
    if (value.size() >= col.width) {
        return value;
    }
    const size_t pad = col.width - value.size();
    if (col.align == Align::Right) {
        return std::string(pad, ' ') + value;
    }
    return value + std::string(pad, ' ');
}

size_t ComputeDividerWidth(const TableSpec& spec) {
    if (spec.dividerWidth > 0) {
        return spec.dividerWidth;
    }
    if (spec.columns.empty()) {
        return 0;
    }
    size_t total = 0;
    for (const auto& col : spec.columns) {
        total += col.width;
    }
    total += (spec.columns.size() - 1) * 3; // " | " separators
    return total;
}

bool WriteAllBytes(const std::string& path, const std::string& data) {
    if (data.empty()) {
        return true;
    }
#if defined(_WIN32)
    HANDLE hFile = CreateFileA(
        path.c_str(),
        GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr
    );
    if (hFile == INVALID_HANDLE_VALUE) {
        return false;
    }

    size_t totalSent = 0;
    while (totalSent < data.size()) {
        DWORD chunk = static_cast<DWORD>(
            (std::min)(data.size() - totalSent, static_cast<size_t>(65536))
        );
        DWORD written = 0;
        if (!WriteFile(hFile, data.data() + totalSent, chunk, &written, nullptr) || written == 0) {
            CloseHandle(hFile);
            return false;
        }
        totalSent += written;
    }
    CloseHandle(hFile);
    return true;
#else
    int fd = ::open(path.c_str(), O_WRONLY | O_NOCTTY);
    if (fd < 0) {
        return false;
    }

    size_t totalSent = 0;
    while (totalSent < data.size()) {
        ssize_t written = ::write(fd, data.data() + totalSent, data.size() - totalSent);
        if (written <= 0) {
            ::close(fd);
            return false;
        }
        totalSent += static_cast<size_t>(written);
    }
    ::close(fd);
    return true;
#endif
}

} // namespace

std::string NormalizeTtyPath(const std::string& channel) {
    if (channel.empty()) {
        return {};
    }
    if (channel.rfind("/dev/", 0) == 0) {
        return channel;
    }
    if (channel.rfind("tty", 0) == 0) {
        return "/dev/" + channel;
    }
    return "/dev/tty" + channel;
}

std::string FormatFoldedHexKey(uintptr_t address) {
    uint32_t folded = static_cast<uint32_t>((address >> 16) ^ (address & 0xFFFFULL));
    if (folded == 0) {
        folded = 0x1A2B;
    }
    uint16_t shortKey = static_cast<uint16_t>(folded & 0xFFFFU);
    std::ostringstream kss;
    kss << "[ 0x" << std::hex << std::nouppercase << std::setw(4) << std::setfill('0') << shortKey << "]";
    return kss.str();
}

TableSpec MakeFilterAllTableSpec(const std::string& headerLine, float activeMaxRange) {
    std::ostringstream emptyMsg;
    emptyMsg << "(Scanning batches for linear movement within maxDist=" << activeMaxRange << "m...)\n";

    TableSpec spec;
    spec.headerLine = headerLine;
    spec.emptyMessage = emptyMsg.str();
    spec.dividerWidth = 76;
    spec.columns = {
        {"Key",         10, Align::Left},
        {"Address",     18, Align::Left},
        {"Current",     11, Align::Right},
        {"DeltaOrigin", 11, Align::Right},
        {"PathDist",    11, Align::Right},
        {"Hits",         4, Align::Right},
    };
    return spec;
}

std::string RenderTable(const TableSpec& spec, const std::vector<std::vector<std::string>>& rows) {
    std::ostringstream oss;
    const size_t divWidth = ComputeDividerWidth(spec);
    const std::string divider(divWidth, '-');

    if (!spec.headerLine.empty()) {
        oss << spec.headerLine;
        if (spec.headerLine.back() != '\n') {
            oss << '\n';
        }
    }

    if (!divider.empty()) {
        oss << divider << '\n';
    }

    for (size_t i = 0; i < spec.columns.size(); ++i) {
        if (i > 0) {
            oss << " | ";
        }
        oss << FormatCell(spec.columns[i].label, spec.columns[i]);
    }
    oss << '\n';

    if (!divider.empty()) {
        oss << divider << '\n';
    }

    if (rows.empty()) {
        if (!spec.emptyMessage.empty()) {
            oss << spec.emptyMessage;
            if (spec.emptyMessage.back() != '\n') {
                oss << '\n';
            }
        }
    } else {
        for (const auto& row : rows) {
            for (size_t i = 0; i < spec.columns.size(); ++i) {
                if (i > 0) {
                    oss << " | ";
                }
                const std::string cell = (i < row.size()) ? row[i] : "";
                oss << FormatCell(cell, spec.columns[i]);
            }
            oss << '\n';
        }
    }

    if (!divider.empty()) {
        oss << divider << '\n';
    }

    return oss.str();
}

bool WriteRawToTty(const std::string& channel, const std::string& text) {
    const std::string path = NormalizeTtyPath(channel);
    if (path.empty()) {
        return false;
    }
    std::lock_guard<std::mutex> lock(GetChannelMutex(path));
    return WriteAllBytes(path, text);
}

bool WriteTableToTty(const std::string& channel,
                     const TableSpec& spec,
                     const std::vector<std::vector<std::string>>& rows) {
    return WriteRawToTty(channel, RenderTable(spec, rows));
}

} // namespace Printer