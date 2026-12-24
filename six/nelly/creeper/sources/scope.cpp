#include "scope.h"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <errno.h>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <sstream>
#include <mutex>

namespace fs = std::filesystem;

namespace Scope {

    namespace {

        constexpr ULONG kProcessBasicInformation = 0;
        constexpr ULONG kMemoryBasicInformation = 0;
        constexpr NTSTATUS kStatusInfoLengthMismatch = static_cast<NTSTATUS>(0xC0000004L);

        struct ScopeSession {
            std::mutex mutex;
            bool active = false;
            ByteWidth width = ByteWidth::Bytes4;
            std::string searchValueLabel;
            std::vector<MatchEntry> candidates;
        };

        struct NativeProcessBasicInfo {
            NTSTATUS ExitStatus;
            PVOID PebBaseAddress;
            ULONG_PTR AffinityMask;
            LONG BasePriority;
            ULONG_PTR UniqueProcessId;
            ULONG_PTR InheritedFromUniqueProcessId;
        }; //\ NativeProcessBasicInfo

        struct NativeMemoryBasicInfo {
            PVOID BaseAddress;
            PVOID AllocationBase;
            ULONG AllocationProtect;
            USHORT PartitionId;
            SIZE_T RegionSize;
            ULONG State;
            ULONG Protect;
            ULONG Type;
        }; //\ NativeMemoryBasicInfo

        struct NativeApis {
            pfnNtQueryVirtualMemory QueryVirtualMemory = nullptr;
            pfnNtReadVirtualMemory ReadVirtualMemory = nullptr;
            pfnNtQueryInformationProcess QueryInformationProcess = nullptr;
            bool valid = false;
        }; //\ NativeApis

        ScopeSession g_scopeSession;

        bool MatchesFilter(FilterMode mode, ByteWidth width, uint64_t prevVal, uint64_t curVal) {
            if (prevVal == curVal) {
                return mode == FilterMode::Unchanged;
            }
            if (mode == FilterMode::Changed) {
                return true;
            }
            if (mode == FilterMode::Unchanged) {
                return false;
            }

            // Compare signed integers for Increased / Decreased (handles 2, 4, and 8-byte two's complement)
            auto toSigned = [width](uint64_t v) -> int64_t {
                switch (width) {
                    case ByteWidth::Bytes2:
                        return static_cast<int16_t>(v & 0xFFFFULL);
                    case ByteWidth::Bytes4:
                        return static_cast<int32_t>(v & 0xFFFFFFFFULL);
                    case ByteWidth::Bytes8:
                    default:
                        return static_cast<int64_t>(v);
                }
            };

            const int64_t prevS = toSigned(prevVal);
            const int64_t curS = toSigned(curVal);
            return (mode == FilterMode::Increased) ? (curS > prevS) : (curS < prevS);
        } //\ MatchesFilter

        NativeApis ResolveNativeApis() {
            NativeApis apis;
            HMODULE hNtdll = GetModuleHandleA("ntdll.dll");
            if (!hNtdll) {
                return apis;
            }

            apis.QueryVirtualMemory = reinterpret_cast<pfnNtQueryVirtualMemory>(
                GetProcAddress(hNtdll, "NtQueryVirtualMemory"));
            apis.ReadVirtualMemory = reinterpret_cast<pfnNtReadVirtualMemory>(
                GetProcAddress(hNtdll, "NtReadVirtualMemory"));
            apis.QueryInformationProcess = reinterpret_cast<pfnNtQueryInformationProcess>(
                GetProcAddress(hNtdll, "NtQueryInformationProcess"));

            apis.valid = (apis.QueryVirtualMemory != nullptr && apis.ReadVirtualMemory != nullptr);
            return apis;
        } //\ ResolveNativeApis

        uintptr_t QueryPebBaseNative(const NativeApis& apis, HANDLE hProcess) {
            if (!apis.QueryInformationProcess) {
                return 0;
            }
            NativeProcessBasicInfo pbi{};
            ULONG returnLen = 0;
            NTSTATUS status = apis.QueryInformationProcess(
                hProcess,
                kProcessBasicInformation,
                &pbi,
                static_cast<ULONG>(sizeof(pbi)),
                &returnLen
            );
            if (!NT_SUCCESS(status) || status == kStatusInfoLengthMismatch) {
                return 0;
            }
            return reinterpret_cast<uintptr_t>(pbi.PebBaseAddress);
        } //\ QueryPebBaseNative

        bool IsTargetReadable(ULONG protect, bool includeExecutable) {
            if ((protect & PAGE_NOACCESS) != 0 || (protect & PAGE_GUARD) != 0) {
                return false;
            }

            const ULONG baseProtect = protect & 0xFF;
            const bool isData = (baseProtect == PAGE_READONLY) ||
                                (baseProtect == PAGE_READWRITE) ||
                                (baseProtect == PAGE_WRITECOPY);
            const bool isExec = (baseProtect == PAGE_EXECUTE_READ) ||
                                (baseProtect == PAGE_EXECUTE_READWRITE) ||
                                (baseProtect == PAGE_EXECUTE_WRITECOPY);

            return isData || (includeExecutable && isExec);
        } //\ IsTargetReadable

        std::string TrimWhitespace(const std::string& s) {
            size_t start = 0;
            while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) {
                ++start;
            }
            size_t end = s.size();
            while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) {
                --end;
            }
            return s.substr(start, end - start);
        } //\ TrimWhitespace

        uint64_t MaskToWidth(uint64_t val, ByteWidth width) {
            switch (width) {
                case ByteWidth::Bytes2:
                    return val & 0xFFFFULL;
                case ByteWidth::Bytes4:
                    return val & 0xFFFFFFFFULL;
                case ByteWidth::Bytes8:
                default:
                    return val;
            }
        } //\ MaskToWidth

        uint64_t ReadWidthFromBuffer(const uint8_t* ptr, ByteWidth width) {
            switch (width) {
                case ByteWidth::Bytes2: {
                    uint16_t v = 0;
                    std::memcpy(&v, ptr, sizeof(v));
                    return static_cast<uint64_t>(v);
                }
                case ByteWidth::Bytes4: {
                    uint32_t v = 0;
                    std::memcpy(&v, ptr, sizeof(v));
                    return static_cast<uint64_t>(v);
                }
                case ByteWidth::Bytes8:
                default: {
                    uint64_t v = 0;
                    std::memcpy(&v, ptr, sizeof(v));
                    return v;
                }
            }
        } //\ ReadWidthFromBuffer

        std::string FormatCurrentDateTime() {
            using clock = std::chrono::system_clock;
            auto now = clock::now();
            std::time_t tt = clock::to_time_t(now);
            std::tm tmBuf{};
        #if defined(_WIN32)
            localtime_s(&tmBuf, &tt);
        #else
            localtime_r(&tt, &tmBuf);
        #endif
            std::ostringstream oss;
            oss << std::put_time(&tmBuf, "%Y-%m-%d %H:%M:%S");
            return oss.str();
        } //\ FormatCurrentDateTime

        size_t GetNextScopeNumber(const fs::path& logPath) {
            std::ifstream in(logPath);
            if (!in.is_open()) {
                return 1;
            }

            size_t maxNum = 0;
            std::string line;
            while (std::getline(in, line)) {
                if (line.rfind("[scope ", 0) == 0) {
                    size_t closeBracket = line.find(']', 7);
                    if (closeBracket != std::string::npos) {
                        std::string numStr = line.substr(7, closeBracket - 7);
                        try {
                            size_t parsed = static_cast<size_t>(std::stoull(numStr));
                            if (parsed > maxNum) {
                                maxNum = parsed;
                            }
                        } catch (...) {
                        }
                    }
                }
            }
            return maxNum + 1;
        } //\ GetNextScopeNumber

        std::string FormatBinary(uint64_t val, ByteWidth width) 
        {
            const size_t bits = static_cast<size_t>(width) * 8;
            std::string out(bits, '0');
            for (size_t i = 0; i < bits; ++i) {
                if ((val >> (bits - 1 - i)) & 1ULL) {
                    out[i] = '1';
                }
            }
            return out;
        } //\ FormatBinary

        int64_t ToSignedWidth(uint64_t val, ByteWidth width) {
            switch (width) {
                case ByteWidth::Bytes2:
                    return static_cast<int16_t>(val & 0xFFFFULL);
                case ByteWidth::Bytes4:
                    return static_cast<int32_t>(val & 0xFFFFFFFFULL);
                case ByteWidth::Bytes8:
                default:
                    return static_cast<int64_t>(val);
            }
        } //\ ToSignedWidth

        void AppendScopeLogToFile(const ScanReport& report, uint64_t rawValue, const ScanOptions& options) {
            std::error_code ec;
            fs::path logPath = fs::path("config") / "scopes";
            fs::create_directories(logPath.parent_path(), ec);

            size_t scopeNum = GetNextScopeNumber(logPath);
            std::string timestamp = FormatCurrentDateTime();

            std::ostringstream valOss;
            if (!options.searchValueLabel.empty()) {
                valOss << options.searchValueLabel;
            } else {
                valOss << "0x" << std::hex << rawValue << std::dec;
            }

            std::ofstream out(logPath, std::ios::out | std::ios::app);
            if (!out.is_open()) {
                return;
            }

            out << "[scope " << scopeNum << "] "
                << "[" << timestamp << "] "
                << "[" << valOss.str() << "] "
                << "(width=" << static_cast<size_t>(options.width)
                << ", matches=" << report.matches.size()
                << (report.truncated ? ", truncated" : "") << ")\n";

            for (const auto& m : report.matches) {
                const uint64_t masked = MaskToWidth(m.rawValue, options.width);
                out << "  0x" << std::hex << std::nouppercase << m.address
                    << " | hex: 0x" << masked
                    << std::dec
                    << " | dec: " << masked
                    << " (signed: " << ToSignedWidth(masked, options.width) << ")"
                    << " | bin: 0b" << FormatBinary(masked, options.width) << "\n";
            }
            out << "\n";
        } //\ AppendScopeLogToFile

    } //\ namespace

    bool HasActiveScopeSession() {
        std::lock_guard<std::mutex> lock(g_scopeSession.mutex);
        return g_scopeSession.active && !g_scopeSession.candidates.empty();
    }

    size_t GetScopeSessionCount() {
        std::lock_guard<std::mutex> lock(g_scopeSession.mutex);
        return g_scopeSession.active ? g_scopeSession.candidates.size() : 0;
    }

    ByteWidth GetScopeSessionWidth() 
    {
        std::lock_guard<std::mutex> lock(g_scopeSession.mutex);
        return g_scopeSession.width;
    }


    void ClearScopeSession() {
        std::lock_guard<std::mutex> lock(g_scopeSession.mutex);
        g_scopeSession.active = false;
        g_scopeSession.candidates.clear();
        g_scopeSession.searchValueLabel.clear();
    }

    std::string FormatValueFormats(uint64_t rawValue, ByteWidth width) 
    {
        const uint64_t masked = MaskToWidth(rawValue, width);
        const size_t bits = static_cast<size_t>(width) * 8;

        std::string bin(bits, '0');
        for (size_t i = 0; i < bits; ++i) {
            if ((masked >> (bits - 1 - i)) & 1ULL) {
                bin[i] = '1';
            }
        }

        std::ostringstream oss;
        oss << "hex: 0x" << std::hex << std::nouppercase << masked
            << " | dec: " << std::dec << masked
            << " (signed: " << ToSignedWidth(masked, width) << ")"
            << " | bin: 0b" << bin;
        return oss.str();
    } //\ FormatValueFormats

    NextScanResult NextScanNative(HANDLE hProcess, FilterMode mode, size_t maxResults) {
        NextScanResult result;
        if (!hProcess || hProcess == INVALID_HANDLE_VALUE) {
            return result;
        }

        NativeApis apis = ResolveNativeApis();
        if (!apis.valid) {
            return result;
        }

        std::vector<MatchEntry> snapshot;
        ByteWidth width = ByteWidth::Bytes4;
        {
            std::lock_guard<std::mutex> lock(g_scopeSession.mutex);
            if (!g_scopeSession.active || g_scopeSession.candidates.empty()) {
                return result;
            }
            snapshot = g_scopeSession.candidates;
            width = g_scopeSession.width;
        }

        const size_t widthBytes = static_cast<size_t>(width);
        result.previousCount = snapshot.size();

        std::vector<MatchEntry> nextCandidates;
        nextCandidates.reserve(snapshot.size() / 2);

        for (const auto& prev : snapshot) {
            uint8_t rawBuf[8] = {0};
            SIZE_T bytesRead = 0;

            NTSTATUS status = apis.ReadVirtualMemory(
                hProcess,
                reinterpret_cast<PVOID>(prev.address),
                rawBuf,
                widthBytes,
                &bytesRead
            );

            if (!NT_SUCCESS(status) || bytesRead < widthBytes) {
                ++result.unreadableCount;
                continue;
            }

            const uint64_t curVal = MaskToWidth(ReadWidthFromBuffer(rawBuf, width), width);
            if (MatchesFilter(mode, width, prev.rawValue, curVal)) {
                result.entries.push_back(NextMatchEntry{
                    prev.address,
                    prev.rawValue,
                    curVal,
                    prev.protect
                });

                MatchEntry updated = prev;
                updated.rawValue = curVal;
                nextCandidates.push_back(updated);

                if (maxResults > 0 && result.entries.size() >= maxResults) {
                    break;
                }
            }
        }

        {
            std::lock_guard<std::mutex> lock(g_scopeSession.mutex);
            g_scopeSession.candidates = std::move(nextCandidates);
            g_scopeSession.active = !g_scopeSession.candidates.empty();
        }

        result.success = true;
        return result;
    } //\ NextScanNative

    bool ParseValueForWidth(const std::string& text, ByteWidth width, uint64_t& outRawValue) {
        std::string s = TrimWhitespace(text);
        if (s.empty()) {
            return false;
        }

        if (width == ByteWidth::Bytes4 && (s.back() == 'f' || s.back() == 'F') &&
            s.find("0x") != 0 && s.find("0X") != 0) {
            s.pop_back();
            if (s.empty()) return false;
        }

        const bool hasFloatMarker = (s.find('.') != std::string::npos) ||
                                    (s.find('e') != std::string::npos) ||
                                    (s.find('E') != std::string::npos);

        if (hasFloatMarker && (s.find("0x") != 0 && s.find("0X") != 0)) {
            char* endPtr = nullptr;
            if (width == ByteWidth::Bytes4) {
                errno = 0;
                float fVal = std::strtof(s.c_str(), &endPtr);
                if (endPtr == s.c_str() || *endPtr != '\0' || errno == ERANGE) {
                    return false;
                }
                uint32_t bits = 0;
                std::memcpy(&bits, &fVal, sizeof(bits));
                outRawValue = static_cast<uint64_t>(bits);
                return true;
            }
            if (width == ByteWidth::Bytes8) {
                errno = 0;
                double dVal = std::strtod(s.c_str(), &endPtr);
                if (endPtr == s.c_str() || *endPtr != '\0' || errno == ERANGE) {
                    return false;
                }
                uint64_t bits = 0;
                std::memcpy(&bits, &dVal, sizeof(bits));
                outRawValue = bits;
                return true;
            }
            return false;
        }

        char* endPtr = nullptr;
        errno = 0;
        if (!s.empty() && s.front() == '-') {
            long long signedVal = std::strtoll(s.c_str(), &endPtr, 0);
            if (endPtr == s.c_str() || *endPtr != '\0' || errno == ERANGE) {
                return false;
            }
            outRawValue = MaskToWidth(static_cast<uint64_t>(signedVal), width);
            return true;
        }

        unsigned long long unsignedVal = std::strtoull(s.c_str(), &endPtr, 0);
        if (endPtr == s.c_str() || *endPtr != '\0' || errno == ERANGE) {
            return false;
        }
        outRawValue = MaskToWidth(static_cast<uint64_t>(unsignedVal), width);
        return true;
    } //\ ParseValueForWidth

    ScanReport SearchProcessMemoryNative(HANDLE hProcess, uint64_t rawValue, const ScanOptions& options) {
        ScanReport report;
        if (!hProcess || hProcess == INVALID_HANDLE_VALUE) {
            return report;
        }

        NativeApis apis = ResolveNativeApis();
        if (!apis.valid) {
            return report;
        }

        report.pebAddress = QueryPebBaseNative(apis, hProcess);

        const size_t widthBytes = static_cast<size_t>(options.width);
        const size_t step = (options.stride == 0) ? widthBytes : options.stride;
        const uint64_t needle = MaskToWidth(rawValue, options.width);

        uintptr_t currentAddr = 0x10000ULL;
    #if defined(_WIN64)
        constexpr uintptr_t kMaxUserAddr = 0x7FFFFFFFFFFFULL;
    #else
        constexpr uintptr_t kMaxUserAddr = 0x7FFE0000ULL;
    #endif

        std::vector<uint8_t> buffer;
        buffer.reserve(1024 * 1024);

        while (currentAddr < kMaxUserAddr) {
            NativeMemoryBasicInfo mbi{};
            SIZE_T returnLen = 0;

            NTSTATUS qStatus = apis.QueryVirtualMemory(
                hProcess,
                reinterpret_cast<PVOID>(currentAddr),
                kMemoryBasicInformation,
                &mbi,
                sizeof(mbi),
                &returnLen
            );

            if (!NT_SUCCESS(qStatus)) {
                break;
            }

            const uintptr_t regionBase = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
            const uintptr_t regionSize = static_cast<uintptr_t>(mbi.RegionSize);

            if (regionSize == 0) {
                currentAddr += 0x1000ULL;
                continue;
            }

            if (mbi.State == MEM_COMMIT && IsTargetReadable(mbi.Protect, options.includeExecutable) &&
                regionSize >= widthBytes) {
                SIZE_T readCap = static_cast<SIZE_T>(
                    (std::min)(regionSize, static_cast<uintptr_t>((std::numeric_limits<SIZE_T>::max)()))
                );
                if (buffer.size() < readCap) {
                    buffer.resize(readCap);
                }

                SIZE_T bytesRead = 0;
                NTSTATUS rStatus = apis.ReadVirtualMemory(
                    hProcess,
                    reinterpret_cast<PVOID>(regionBase),
                    buffer.data(),
                    readCap,
                    &bytesRead
                );

                if (NT_SUCCESS(rStatus) && bytesRead >= widthBytes) {
                    ++report.regionsScanned;
                    report.bytesScanned += bytesRead;

                    const size_t limit = static_cast<size_t>(bytesRead) - widthBytes;
                    for (size_t offset = 0; offset <= limit; offset += step) {
                        if (ReadWidthFromBuffer(buffer.data() + offset, options.width) == needle) {
                            report.matches.push_back(MatchEntry{
                                regionBase + static_cast<uintptr_t>(offset),
                                needle,
                                mbi.Protect
                            });
                            if (options.maxResults > 0 && report.matches.size() >= options.maxResults) {
                                report.truncated = true;
                                report.success = true;

                                {
                                    std::lock_guard<std::mutex> lock(g_scopeSession.mutex);
                                    g_scopeSession.active = !report.matches.empty();
                                    g_scopeSession.width = options.width;
                                    g_scopeSession.searchValueLabel = options.searchValueLabel;
                                    g_scopeSession.candidates = report.matches;
                                }
                                
                                AppendScopeLogToFile(report, rawValue, options);
                                return report;
                            }
                        }
                        if (offset > limit - step) {
                            break;
                        }
                    }
                }
            }

            const uintptr_t nextAddr = regionBase + regionSize;
            if (nextAddr <= currentAddr) {
                break;
            }
            currentAddr = nextAddr;
        }

        report.success = true;
        AppendScopeLogToFile(report, rawValue, options);
        return report;
    } //\ SearchProcessMemoryNative
    
} // namespace Scope