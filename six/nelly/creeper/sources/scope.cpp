#include "scope.h"
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <limits>

namespace Scope {

namespace {

constexpr ULONG kProcessBasicInformation = 0;
constexpr ULONG kMemoryBasicInformation = 0;
constexpr NTSTATUS kStatusInfoLengthMismatch = static_cast<NTSTATUS>(0xC0000004L);

struct NativeProcessBasicInfo {
    NTSTATUS ExitStatus;
    PVOID PebBaseAddress;
    ULONG_PTR AffinityMask;
    LONG BasePriority;
    ULONG_PTR UniqueProcessId;
    ULONG_PTR InheritedFromUniqueProcessId;
};

struct NativeMemoryBasicInfo {
    PVOID BaseAddress;
    PVOID AllocationBase;
    ULONG AllocationProtect;
    USHORT PartitionId;
    SIZE_T RegionSize;
    ULONG State;
    ULONG Protect;
    ULONG Type;
};

struct NativeApis {
    pfnNtQueryVirtualMemory QueryVirtualMemory = nullptr;
    pfnNtReadVirtualMemory ReadVirtualMemory = nullptr;
    pfnNtQueryInformationProcess QueryInformationProcess = nullptr;
    bool valid = false;
};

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
}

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
}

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
}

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
}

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
}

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
}

} // namespace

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
}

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
                std::min<uintptr_t>(regionSize, static_cast<uintptr_t>((std::numeric_limits<SIZE_T>::max)()))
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
    return report;
}

} // namespace Scope