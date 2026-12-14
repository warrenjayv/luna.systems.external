#include "conjure.h"
#include "network.h"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iomanip>
#include <sstream>
#include <map>
#include <optional>
#include <vector>
#include <psapi.h>
#include <cstring>
#include <algorithm>
#include <cctype>
#include <thread>
#include <atomic>

namespace fs = std::filesystem;
const fs::path kRecordsFilePath = fs::path("config") / "records";

// Native NT Undocumented Definitions & Structures
typedef LONG NTSTATUS;
#define STATUS_SUCCESS ((NTSTATUS)0x00000000)

typedef LONG KPRIORITY;

typedef struct _UNICODE_STRING {
    USHORT Length;
    USHORT MaximumLength;
    PWSTR  Buffer;
} UNICODE_STRING, *PUNICODE_STRING;

typedef struct _CLIENT_ID {
    HANDLE UniqueProcess;
    HANDLE UniqueThread;
} CLIENT_ID, *PCLIENT_ID;

typedef struct _SYSTEM_THREAD_INFORMATION {
    LARGE_INTEGER KernelTime;
    LARGE_INTEGER UserTime;
    LARGE_INTEGER CreateTime;
    ULONG         WaitTime;
    PVOID         StartAddress;
    CLIENT_ID     ClientId;
    KPRIORITY     Priority;
    LONG          BasePriority;
    ULONG         ContextSwitches;
    ULONG         ThreadState;
    ULONG         WaitReason;
} SYSTEM_THREAD_INFORMATION, *PSYSTEM_THREAD_INFORMATION;

typedef struct _SYSTEM_PROCESS_INFORMATION {
    ULONG           NextEntryOffset;
    ULONG           NumberOfThreads;
    LARGE_INTEGER   WorkingSetPrivate;
    ULONG           HardFaultCount;
    ULONG           NumberOfThreadsHighWatermark;
    ULONGLONG       CycleTime;
    LARGE_INTEGER   CreateTime;
    LARGE_INTEGER   UserTime;
    LARGE_INTEGER   KernelTime;
    UNICODE_STRING  ImageName;
    KPRIORITY       BasePriority;
    HANDLE          UniqueProcessId;
    HANDLE          InheritedFromUniqueProcessId;
    ULONG           HandleCount;
    ULONG           SessionId;
    ULONG_PTR       UniqueProcessKey;
    SIZE_T          PeakVirtualSize;
    SIZE_T          VirtualSize;
    ULONG           PageFaultCount;
    SIZE_T          PeakPageWriteCount;
    SIZE_T          PeakWorkingSetSize;
    SIZE_T          WorkingSetSize;
    SIZE_T          QuotaPeakPagedPoolUsage;
    SIZE_T          QuotaPagedPoolUsage;
    SIZE_T          QuotaPeakNonPagedPoolUsage;
    SIZE_T          QuotaNonPagedPoolUsage;
    SIZE_T          PageSize;
    SIZE_T          PageFileUsage;
    SIZE_T          PeakPagePeakPageFileUsage;
    SIZE_T          PrivatePageCount;
    LARGE_INTEGER   LireTime;
} SYSTEM_PROCESS_INFORMATION, *PSYSTEM_PROCESS_INFORMATION;

typedef NTSTATUS(WINAPI* pfnNtQuerySystemInformation)(ULONG, PVOID, ULONG, PULONG);
typedef NTSTATUS(WINAPI* pfnNtSuspendThread)(HANDLE, PULONG);
typedef NTSTATUS(WINAPI* pfnNtResumeThread)(HANDLE, PULONG);
typedef NTSTATUS(WINAPI* pfnNtGetContextThread)(HANDLE, PCONTEXT);
typedef NTSTATUS(WINAPI* pfnNtQueryVirtualMemory)(
    HANDLE ProcessHandle,
    PVOID BaseAddress,
    ULONG MemoryInformationClass,
    PVOID MemoryInformation,
    SIZE_T MemoryInformationLength,
    PSIZE_T ReturnLength
);
typedef NTSTATUS(WINAPI* pfnNtReadVirtualMemory)(
    HANDLE ProcessHandle,
    PVOID BaseAddress,
    PVOID Buffer,
    SIZE_T NumberOfBytesToRead,
    PSIZE_T NumberOfBytesRead
);

struct ActiveSignatureTarget {
    std::string key;
    HANDLE hProcess = nullptr;
    uintptr_t address = 0;
    std::string ptyPath;
    int intervalMs = 100;
};

namespace Conjure {

        std::atomic<bool> g_isSigMonitorRunning{false};
        std::thread g_sigMonitorThread;
        std::mutex g_sigMonitorMutex;
        std::mutex g_sigMonitorLifecycleMutex;
        std::mutex g_sigTargetsMutex;
        std::map<std::string, ActiveSignatureTarget> g_activeSigTargets;

        const std::string kRegistryFile = "config/conjure_registry.cfg";
        const std::string kRecordsFile  = "config/records";

        struct ModuleSpan {
                std::string name;
                uintptr_t base;
                uintptr_t end;
        }; //\ ModuleSpan

        struct NtMemoryApis {
                pfnNtQueryVirtualMemory QueryVirtualMemory = nullptr;
                pfnNtReadVirtualMemory  ReadVirtualMemory  = nullptr;
                bool valid = false;
        }; //\ NtMemoryApis

        NtMemoryApis ResolveNtMemoryApis() {
                NtMemoryApis apis;
                HMODULE hNtdll = GetModuleHandleA("ntdll.dll");
                if (!hNtdll) return apis;

                apis.QueryVirtualMemory = reinterpret_cast<pfnNtQueryVirtualMemory>(
                    GetProcAddress(hNtdll, "NtQueryVirtualMemory"));
                apis.ReadVirtualMemory = reinterpret_cast<pfnNtReadVirtualMemory>(
                    GetProcAddress(hNtdll, "NtReadVirtualMemory"));

                apis.valid = (apis.QueryVirtualMemory != nullptr && apis.ReadVirtualMemory != nullptr);
                return apis;
        } //\ ResolveNtMemoryApis

        std::string GetBaseName(const std::string& fullPath) {
                size_t pos = fullPath.find_last_of("\\/");
                return (pos == std::string::npos) ? fullPath : fullPath.substr(pos + 1);
        } // GetBaseName

        std::vector<ModuleSpan> EnumerateStaticModules(HANDLE hProcess, DWORD processId) {
                std::vector<ModuleSpan> modules;
                (void)processId;

                HMODULE mods[1024];
                DWORD cbNeeded = 0;
                if (!EnumProcessModulesEx(hProcess, mods, sizeof(mods), &cbNeeded, LIST_MODULES_ALL)) {
                    return modules;
                }

                size_t count = cbNeeded / sizeof(HMODULE);
                for (size_t i = 0; i < count; ++i) {
                    MODULEINFO info{};
                    char pathBuf[MAX_PATH] = {0};
                    if (GetModuleInformation(hProcess, mods[i], &info, sizeof(info)) &&
                        GetModuleFileNameExA(hProcess, mods[i], pathBuf, MAX_PATH) > 0) {
                        uintptr_t base = reinterpret_cast<uintptr_t>(info.lpBaseOfDll);
                        uintptr_t end  = base + static_cast<uintptr_t>(info.SizeOfImage);
                        modules.push_back({ GetBaseName(pathBuf), base, end });
                    }
                }
                return modules;
        } //\ EnumerateStaticModules

        void ScanModuleForPointers (
                    HANDLE hProcess,
                    const NtMemoryApis& ntMem,
                    const ModuleSpan& mod,
                    uintptr_t targetAddress,
                    ptrdiff_t radius,
                    const std::string& mode,
                    std::vector<PointerScanMatch>& outMatches)
        {
                    if (!ntMem.valid || mod.end <= mod.base) return;

                    const ULONG kMemoryBasicInformation = 0; // MemoryBasicInformation
                    uintptr_t cursor = mod.base;

                    while (cursor < mod.end) {
                        MEMORY_BASIC_INFORMATION mbi{};
                        SIZE_T returnLength = 0;

                        NTSTATUS qStatus = ntMem.QueryVirtualMemory(
                            hProcess,
                            reinterpret_cast<PVOID>(cursor),
                            kMemoryBasicInformation,
                            &mbi,
                            sizeof(mbi),
                            &returnLength);

                        if (qStatus != STATUS_SUCCESS || mbi.RegionSize == 0) {
                            cursor += 0x1000;
                            continue;
                        }

                        uintptr_t regionStart = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
                        uintptr_t regionEnd   = regionStart + mbi.RegionSize;
                        if (regionEnd > mod.end) regionEnd = mod.end;

                        bool readable = (mbi.State == MEM_COMMIT) &&
                                        !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD));

                        if (readable && regionEnd > regionStart + sizeof(uintptr_t)) {
                            SIZE_T regionSize = static_cast<SIZE_T>(regionEnd - regionStart);
                            std::vector<BYTE> buf(regionSize);
                            SIZE_T bytesRead = 0;

                            NTSTATUS rStatus = ntMem.ReadVirtualMemory(
                                hProcess,
                                reinterpret_cast<PVOID>(regionStart),
                                buf.data(),
                                regionSize,
                                &bytesRead);

                            if (rStatus == STATUS_SUCCESS && bytesRead >= sizeof(uintptr_t)) {
                                for (SIZE_T off = 0; off + sizeof(uintptr_t) <= bytesRead; off += sizeof(uintptr_t)) {
                                    uintptr_t val = 0;
                                    std::memcpy(&val, buf.data() + off, sizeof(uintptr_t));

                                    if (val == 0) continue;

                                    ptrdiff_t diff = static_cast<ptrdiff_t>(targetAddress) - static_cast<ptrdiff_t>(val);
                                    ptrdiff_t absDiff = (diff < 0) ? -diff : diff;

                                    bool matched = (radius == 0) ? (diff == 0) : (absDiff <= radius);
                                    if (matched) {
                                        uintptr_t ptrAddr = regionStart + off;
                                        PointerScanMatch match{
                                            mode,
                                            mod.name,
                                            ptrAddr,
                                            ptrAddr - mod.base,
                                            val,
                                            targetAddress,
                                            diff
                                        };

                                        bool duplicate = false;
                                        for (const auto& existing : outMatches) {
                                            if (existing.pointerAddress == match.pointerAddress &&
                                                existing.pointedValue == match.pointedValue) {
                                                duplicate = true;
                                                break;
                                            }
                                        }
                                        if (!duplicate) {
                                            outMatches.push_back(match);
                                        }
                                    }
                                }
                            }
                        }

                        if (regionEnd <= cursor) break;
                        cursor = regionEnd;
                    }
        } //\ ScanModuleForPointers

        std::vector<PointerScanMatch> PointerScan(HANDLE hProcess, DWORD processId, uintptr_t targetAddress, ptrdiff_t fallbackRadius) {
            std::vector<PointerScanMatch> results;
            if (!hProcess) return results;

            NtMemoryApis ntMem = ResolveNtMemoryApis();
            if (!ntMem.valid) return results;

            auto modules = EnumerateStaticModules(hProcess, processId);
            if (modules.empty()) return results;

            // Pass 1: Direct static pointers pointing to targetAddress
            for (const auto& mod : modules) {
                ScanModuleForPointers(hProcess, ntMem, mod, targetAddress, 0, "DIRECT", results);
            }

            // Pass 2: Fallback if no direct static pointer found -> search +/- fallbackRadius
            if (results.empty() && fallbackRadius > 0) {
                for (const auto& mod : modules) {
                    ScanModuleForPointers(hProcess, ntMem, mod, targetAddress, fallbackRadius, "NEAR_1000B", results);
                }
            }

            return results;
        } //\ PointerScan

        bool SavePointerRecords(const std::string& label, uintptr_t targetAddress, const std::vector<PointerScanMatch>& matches) {
            CreateDirectoryA("config", nullptr);

            std::ofstream ofs(kRecordsFile, std::ios::out | std::ios::app);
            if (!ofs.is_open()) {
                std::cerr << "[-] Failed to open records file '" << kRecordsFile << "' for writing.\n";
                return false;
            }

            ofs << "# Pointer Scan | Label: " << label
                << " | Target: 0x" << std::hex << targetAddress << std::dec << "\n";
            ofs << "# FORMAT: MODE | MODULE+OFFSET | PTR_ADDR_HEX | POINTED_VAL_HEX | DELTA_FROM_TARGET\n";

            for (const auto& m : matches) {
                ofs << std::left << std::setw(12) << m.mode << " | "
                    << m.moduleName << "+0x" << std::hex << m.moduleOffset << " | 0x"
                    << std::setw(12) << std::setfill('0') << m.pointerAddress << " | 0x"
                    << std::setw(12) << std::setfill('0') << m.pointedValue << std::dec << std::setfill(' ') << " | ";

                if (m.deltaFromTarget >= 0) {
                    ofs << "+0x" << std::hex << m.deltaFromTarget << std::dec;
                } else {
                    ofs << "-0x" << std::hex << (-m.deltaFromTarget) << std::dec;
                }
                ofs << "\n";
            }
            ofs << "\n";
            ofs.close();

            std::cout << "[+] Appended " << matches.size() << " pointer record(s) to '" << kRecordsFile << "'.\n";
            return true;
        } //\ SavePointerRecords

        // ... (Keep LoadRegistry, SaveRange, GetRange unchanged) ...
        std::vector<RegisterMatch> FindRegisterOffset(HANDLE hProcess, DWORD processId, uintptr_t targetAddress, int maxOffset) {
            std::vector<RegisterMatch> results;
            (void)hProcess;

            HMODULE hNtdll = GetModuleHandleA("ntdll.dll");
            if (!hNtdll) return results;

            auto NtQuerySystemInformation = reinterpret_cast<pfnNtQuerySystemInformation>(
                GetProcAddress(hNtdll, "NtQuerySystemInformation"));
            auto NtSuspendThread = reinterpret_cast<pfnNtSuspendThread>(
                GetProcAddress(hNtdll, "NtSuspendThread"));
            auto NtResumeThread = reinterpret_cast<pfnNtResumeThread>(
                GetProcAddress(hNtdll, "NtResumeThread"));
            auto NtGetContextThread = reinterpret_cast<pfnNtGetContextThread>(
                GetProcAddress(hNtdll, "NtGetContextThread"));

            if (!NtQuerySystemInformation || !NtSuspendThread || !NtResumeThread || !NtGetContextThread) {
                return results;
            }

            const NTSTATUS STATUS_INFO_LENGTH_MISMATCH = static_cast<NTSTATUS>(0xC0000004L);
            ULONG bufferSize = 1024 * 1024;
            std::vector<BYTE> buffer(bufferSize);
            ULONG returnLength = 0;

            NTSTATUS status = NtQuerySystemInformation(5 /* SystemProcessInformation */, buffer.data(), bufferSize, &returnLength);
            while (status == STATUS_INFO_LENGTH_MISMATCH) {
                bufferSize = (returnLength > bufferSize) ? (returnLength + 65536) : (bufferSize * 2);
                buffer.resize(bufferSize);
                status = NtQuerySystemInformation(5 /* SystemProcessInformation */, buffer.data(), bufferSize, &returnLength);
            }

            if (status != STATUS_SUCCESS) {
                return results;
            }

            auto* procInfo = reinterpret_cast<PSYSTEM_PROCESS_INFORMATION>(buffer.data());
            while (true) {
                if (HandleToULong(procInfo->UniqueProcessId) == processId) {
                    auto* threadArray = reinterpret_cast<PSYSTEM_THREAD_INFORMATION>(
                        reinterpret_cast<PBYTE>(procInfo) + sizeof(SYSTEM_PROCESS_INFORMATION));

                    for (ULONG i = 0; i < procInfo->NumberOfThreads; ++i) {
                        DWORD threadId = HandleToULong(threadArray[i].ClientId.UniqueThread);
                        if (threadId == GetCurrentThreadId()) continue;

                        HANDLE hThread = OpenThread(
                            THREAD_GET_CONTEXT | THREAD_SUSPEND_RESUME | THREAD_QUERY_INFORMATION,
                            FALSE,
                            threadId);

                        if (hThread) {
                            ULONG prevSuspendCount = 0;
                            if (NtSuspendThread(hThread, &prevSuspendCount) == STATUS_SUCCESS) {
                                alignas(16) CONTEXT ctx{};
                                ctx.ContextFlags = CONTEXT_INTEGER;

                                if (NtGetContextThread(hThread, &ctx) == STATUS_SUCCESS) {
                                    struct RegInfo {
                                        const char* name;
                                        uintptr_t val;
                                    };

                                    RegInfo regs[] = {
                                        { "RAX", ctx.Rax }, { "RBX", ctx.Rbx }, { "RCX", ctx.Rcx }, { "RDX", ctx.Rdx },
                                        { "RSI", ctx.Rsi }, { "RDI", ctx.Rdi }, { "RBP", ctx.Rbp }, { "RSP", ctx.Rsp },
                                        { "R8",  ctx.R8  }, { "R9",  ctx.R9  }, { "R10", ctx.R10 }, { "R11", ctx.R11 },
                                        { "R12", ctx.R12 }, { "R13", ctx.R13 }, { "R14", ctx.R14 }, { "R15", ctx.R15 }
                                    };

                                    for (const auto& r : regs) {
                                        if (r.val != 0 && targetAddress >= r.val) {
                                            ptrdiff_t diff = static_cast<ptrdiff_t>(targetAddress - r.val);
                                            if (diff >= 0 && diff <= maxOffset) {
                                                std::ostringstream oss;
                                                oss << r.name << "+0x" << std::hex << diff;
                                                std::string expr = oss.str();

                                                bool exists = false;
                                                for (const auto& existing : results) {
                                                    if (existing.expression == expr && existing.regValue == r.val) {
                                                        exists = true;
                                                        break;
                                                    }
                                                }
                                                if (!exists) {
                                                    results.push_back({ r.name, r.val, targetAddress, diff, expr });
                                                }
                                            }
                                        }
                                    }
                                }

                                ULONG resumeCount = 0;
                                NtResumeThread(hThread, &resumeCount);
                            }
                            CloseHandle(hThread);
                        }
                    }
                    break;
                }

                if (procInfo->NextEntryOffset == 0) break;
                procInfo = reinterpret_cast<PSYSTEM_PROCESS_INFORMATION>(
                    reinterpret_cast<PBYTE>(procInfo) + procInfo->NextEntryOffset);
            }

            return results;
        } //\ FindRegisterOffset

        bool SaveRegisterRecords(const std::string& key, const std::vector<RegisterMatch>& matches) {
            CreateDirectoryA("config", nullptr);

            std::ofstream ofs(kRecordsFile, std::ios::out | std::ios::app);
            if (!ofs.is_open()) {
                std::cerr << "[-] Failed to open records file '" << kRecordsFile << "' for writing.\n";
                return false;
            }

            ofs << "# Record Group: " << key << "\n";
            ofs << "# FORMAT: KEY | REG_NAME | REG_VALUE_HEX | TARGET_ADDR_HEX | OFFSET_HEX | EXPRESSION\n";
            for (const auto& m : matches) {
                ofs << std::left << std::setw(15) << key << " | "
                    << std::setw(6) << m.regName << " | 0x"
                    << std::hex << std::setw(12) << std::setfill('0') << m.regValue << " | 0x"
                    << std::setw(12) << std::setfill('0') << m.targetAddress << " | 0x"
                    << std::setw(8) << m.offset << std::dec << std::setfill(' ') << " | "
                    << m.expression << "\n";
            }
            ofs << "\n";
            ofs.close();

            std::cout << "[+] Successfully appended " << matches.size() << " register record(s) to '" << kRecordsFile << "'.\n";
            return true;
        } //\ SaveRegisterRecords

        std::map<std::string, RangeRecord> LoadRegistry() {
            std::map<std::string, RangeRecord> registry;
            std::ifstream ifs(kRegistryFile);
            if (!ifs.is_open()) return registry;

            std::string line;
            while (std::getline(ifs, line)) {
                if (line.empty() || line[0] == '#') continue;
                std::istringstream iss(line);
                std::string key, startStr, endStr, sizeStr;
                
                if (std::getline(iss, key, '|') && 
                    std::getline(iss, startStr, '|') && 
                    std::getline(iss, endStr, '|') &&
                    std::getline(iss, sizeStr)) {
                    
                    key.erase(0, key.find_first_not_of(" \t"));
                    key.erase(key.find_last_not_of(" \t") + 1);

                    try {
                        uintptr_t start = std::stoull(startStr, nullptr, 16);
                        uintptr_t end = std::stoull(endStr, nullptr, 16);
                        SIZE_T sz = std::stoull(sizeStr);
                        registry[key] = {start, end, sz};
                    } catch (...) {}
                }
            }
            return registry;
        }

        bool SaveRange(HANDLE hProcess, const std::string& key, uintptr_t startAddress, uintptr_t endAddress) {
            if (endAddress <= startAddress) {
                std::cerr << "[-] Error: End address must be greater than start address.\n";
                return false;
            }

            CreateDirectoryA("config", nullptr);

            auto registry = LoadRegistry();
            SIZE_T rangeSize = endAddress - startAddress;
            registry[key] = {startAddress, endAddress, rangeSize};

            std::ofstream ofs(kRegistryFile, std::ios::out | std::ios::trunc);
            if (!ofs.is_open()) {
                std::cerr << "[-] Failed to open central registry file '" << kRegistryFile << "'.\n";
                return false;
            }

            ofs << "# Nelly Conjure Central Address Registry\n";
            ofs << "# Format: KEY | START_HEX | END_HEX | SIZE_BYTES\n";
            for (const auto& pair : registry) {
                ofs << std::left << std::setw(20) << pair.first << " | 0x" 
                    << std::hex << std::setw(12) << std::setfill('0') << pair.second.startAddress 
                    << " | 0x" << std::setw(12) << std::setfill('0') << pair.second.endAddress 
                    << " | " << std::dec << std::setfill(' ') << pair.second.size << "\n";
            }
            ofs.close();

            std::cout << "[+] Successfully saved range [Key: " << key 
                    << " -> 0x" << std::hex << startAddress << " - 0x" << endAddress 
                    << std::dec << "] to central registry '" << kRegistryFile << "'.\n";
            return true;
        }

        std::optional<RangeRecord> GetRange(const std::string& key) {
            auto registry = LoadRegistry();
            auto it = registry.find(key);
            if (it != registry.end()) {
                return it->second;
            }
            return std::nullopt;
        } //\ GetRange

        std::string NormalizeHexKey(const std::string& rawKey) {
            std::string s = rawKey;
            if (s.size() >= 2 && (s[0] == '0') && (s[1] == 'x' || s[1] == 'X')) {
                s = s.substr(2);
            }
            std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
                return static_cast<char>(std::tolower(c));
            });
            return s;
        } //\ NormalizeHexKey

        fs::path GetRecordFilePath(const std::string& hexKey) {
            return fs::path("config") / "records" / (NormalizeHexKey(hexKey) + ".rec");
        } //\ GetRecordFilePath

        uintptr_t GetModuleBaseByName(HANDLE hProcess, const std::string& moduleName) {
            if (!hProcess || hProcess == INVALID_HANDLE_VALUE || moduleName.empty()) {
                return 0;
            }
            HMODULE mods[1024];
            DWORD cbNeeded = 0;
            if (!EnumProcessModules(hProcess, mods, sizeof(mods), &cbNeeded)) {
                return 0;
            }
            size_t count = cbNeeded / sizeof(HMODULE);
            for (size_t i = 0; i < count; ++i) {
                char nameBuf[MAX_PATH] = {0};
                if (GetModuleBaseNameA(hProcess, mods[i], nameBuf, sizeof(nameBuf))) {
                    if (_stricmp(nameBuf, moduleName.c_str()) == 0) {
                        return reinterpret_cast<uintptr_t>(mods[i]);
                    }
                }
            }
            return 0;
        } //\ GetModuleBaseByName

        std::string GenerateHexKey(uintptr_t address) {
            // Fold 64-bit address into an 8-hex-char identifier
            uint32_t folded = static_cast<uint32_t>((address >> 32) ^ (address & 0xFFFFFFFFULL));
            if (folded == 0) folded = 0x1A2B3C4D;
            std::ostringstream oss;
            oss << std::hex << std::nouppercase << std::setw(8) << std::setfill('0') << folded;
            return oss.str();
        } //\ GenerateHexKey
 
        bool ParseRecordFields(const std::string& rawLine, KeyedAddressRecord& outRec, std::string& outKey) {
            // Pipe-delimited record format:
            // key|target_hex|has_static|module|module_offset_hex|ptr_delta|last_float
            std::vector<std::string> parts;
            std::stringstream ss(rawLine);
            std::string token;
            while (std::getline(ss, token, '|')) {
                parts.push_back(token);
            }
            if (parts.size() < 7 || parts[0].empty()) {
                return false;
            }

            try {
                outKey = NormalizeHexKey(parts[0]);
                outRec = KeyedAddressRecord{};
                outRec.hexKey = outKey;
                outRec.targetAddress = static_cast<uintptr_t>(std::stoull(parts[1], nullptr, 16));
                outRec.hasStaticChain = (std::stoi(parts[2], nullptr, 10) != 0);
                outRec.moduleName = parts[3];
                outRec.moduleOffset = static_cast<uintptr_t>(std::stoull(parts[4], nullptr, 16));
                outRec.ptrDelta = static_cast<ptrdiff_t>(std::stoll(parts[5], nullptr, 10));
                outRec.lastKnownValue = std::stof(parts[6]);
                return !outKey.empty();
            } catch (...) {
                return false;
            }
        } //\ ParseRecordFields

        std::string SerializeRecordLine(const KeyedAddressRecord& rec) {
            std::ostringstream oss;
            oss << rec.hexKey << "|"
                << std::hex << std::nouppercase << rec.targetAddress << "|"
                << std::dec << (rec.hasStaticChain ? 1 : 0) << "|"
                << rec.moduleName << "|"
                << std::hex << std::nouppercase << rec.moduleOffset << "|"
                << std::dec << rec.ptrDelta << "|"
                << std::fixed << std::setprecision(6) << rec.lastKnownValue;
            return oss.str();
        }

        bool WriteAllLinesAtomic(const fs::path& targetFile, const std::vector<std::string>& lines) {
            std::error_code ec;
            fs::create_directories(targetFile.parent_path(), ec);

            fs::path tempFile = targetFile.string() + ".tmp";
            {
                std::ofstream out(tempFile, std::ios::out | std::ios::trunc);
                if (!out.is_open()) {
                    return false;
                }
                for (const auto& l : lines) {
                    out << l << "\n";
                }
                out.flush();
                if (!out.good()) {
                    return false;
                }
            }

            if (!MoveFileExA(tempFile.string().c_str(), targetFile.string().c_str(),
                            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                fs::remove(tempFile, ec);
                return false;
            }
            return true;
        } //\ WriteAllLinesAtomic

        bool Record(HANDLE hProcess,
                DWORD processId,
                const std::string& hexKey,
                uintptr_t targetAddress,
                float currentValue,
                bool resolveStaticPointer) {
        std::string normKey = NormalizeHexKey(hexKey);
        if (normKey.empty() || targetAddress == 0) {
            return false;
        }

        KeyedAddressRecord rec;
        rec.hexKey = normKey;
        rec.targetAddress = targetAddress;
        rec.lastKnownValue = currentValue;

        if (resolveStaticPointer && hProcess && hProcess != INVALID_HANDLE_VALUE && processId != 0) {
            auto matches = PointerScan(hProcess, processId, targetAddress, 1000);
            if (!matches.empty()) {
                // Prefer DIRECT match if available, otherwise closest match
                const PointerScanMatch* best = &matches[0];
                for (const auto& m : matches) {
                    if (m.mode == "DIRECT") {
                        best = &m;
                        break;
                    }
                }
                rec.hasStaticChain = true;
                rec.moduleName = best->moduleName;
                rec.moduleOffset = best->moduleOffset;
                rec.ptrDelta = best->deltaFromTarget;
            }
        }

        std::vector<std::string> lines;
        bool replaced = false;
        std::string newLine = SerializeRecordLine(rec);

        std::ifstream in(kRecordsFilePath);
        if (in.is_open()) {
            std::string line;
            while (std::getline(in, line)) {
                if (line.empty()) continue;
                KeyedAddressRecord existingRec;
                std::string existingKey;
                if (ParseRecordFields(line, existingRec, existingKey) && existingKey == normKey) {
                    lines.push_back(newLine);
                    replaced = true;
                } else {
                    lines.push_back(line);
                }
            }
        }

        if (!replaced) {
            lines.push_back(newLine);
        }

        return WriteAllLinesAtomic(kRecordsFilePath, lines);
    } //\ Record

    std::optional<KeyedAddressRecord> Recall(HANDLE hProcess, const std::string& hexKey) {
        std::string normKey = NormalizeHexKey(hexKey);
        if (normKey.empty()) {
            return std::nullopt;
        }

        std::ifstream in(kRecordsFilePath);
        if (!in.is_open()) {
            return std::nullopt;
        }

        std::optional<KeyedAddressRecord> found;
        std::string line;
        while (std::getline(in, line)) {
            if (line.empty()) continue;
            KeyedAddressRecord parsed;
            std::string lineKey;
            if (ParseRecordFields(line, parsed, lineKey) && lineKey == normKey) {
                found = parsed;
                break;
            }
        }

        if (!found.has_value()) {
            return std::nullopt;
        }

        KeyedAddressRecord& rec = *found;

        // Re-resolve live address using static module base + moduleOffset -> dereference pointer + ptrDelta
        if (rec.hasStaticChain && !rec.moduleName.empty() && hProcess && hProcess != INVALID_HANDLE_VALUE) {
            uintptr_t modBase = GetModuleBaseByName(hProcess, rec.moduleName);
            if (modBase != 0) {
                uintptr_t ptrAddr = modBase + rec.moduleOffset;
                uintptr_t pointedVal = 0;
                SIZE_T bytesRead = 0;
                if (ReadProcessMemory(hProcess, reinterpret_cast<LPCVOID>(ptrAddr), &pointedVal, sizeof(pointedVal), &bytesRead) &&
                    bytesRead == sizeof(pointedVal) &&
                    pointedVal != 0) {
                    rec.targetAddress = static_cast<uintptr_t>(static_cast<intptr_t>(pointedVal) + rec.ptrDelta);
                }
            }
        }

        return rec;
    } //\ Recall

    std::string SanitizeSigKey(const std::string& rawKey) {
                std::string out;
                out.reserve(rawKey.size());
                for (unsigned char c : rawKey) {
                    if (std::isalnum(c) || c == '_' || c == '-') {
                        out.push_back(static_cast<char>(c));
                    }
                }
                return out;
    } //\ SanitizeSigKey

    std::string SanitizeRecordKey(const std::string& rawKey) {
        std::string out;
        out.reserve(rawKey.size());
        for (unsigned char c : rawKey) {
            if (std::isalnum(c) || c == '_' || c == '-') {
                out.push_back(static_cast<char>(c));
            }
        }
        return out;
    } //\ SanitizeRecordKey

    fs::path GetSignatureFilePath(const std::string& key) {
        return fs::path("config") / "record" / (SanitizeRecordKey(key) + ".sig");
    } //\ GetSignatureFilePath

    std::string NormalizeSigPtyPath(const std::string& rawPty) {
        if (rawPty.rfind("/dev/", 0) == 0) {
            return rawPty;
        }
        if (rawPty.rfind("pty", 0) == 0) {
            return "/dev/" + rawPty;
        }
        return "/dev/pty" + rawPty;
    } //\ NormalizeSigPtyPath

    bool IsReadableRegion(const MEMORY_BASIC_INFORMATION& mbi) {
        if (mbi.State != MEM_COMMIT) return false;
        if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
        return (mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                              PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
    } //\ IsReadableRegion

    size_t FindPatternInBuffer(const std::vector<uint8_t>& buf,
                               const std::vector<uint8_t>& pattern,
                               const std::vector<uint8_t>& mask,
                               size_t startOffset = 0) {
        if (pattern.empty() || pattern.size() != mask.size() || buf.size() < pattern.size()) {
            return static_cast<size_t>(-1);
        }
        size_t limit = buf.size() - pattern.size();
        for (size_t i = startOffset; i <= limit; ++i) {
            bool matched = true;
            for (size_t j = 0; j < pattern.size(); ++j) {
                if (mask[j] != 0 && buf[i + j] != pattern[j]) {
                    matched = false;
                    break;
                }
            }
            if (matched) {
                return i;
            }
        }
        return static_cast<size_t>(-1);
    } //\ FindPatternInBuffer

        std::string BytesToHex(const std::vector<uint8_t>& data) {
        static constexpr char kHex[] = "0123456789abcdef";
        std::string out;
        out.reserve(data.size() * 2);
        for (uint8_t b : data) {
            out.push_back(kHex[(b >> 4) & 0x0F]);
            out.push_back(kHex[b & 0x0F]);
        }
        return out;
    } //\ BytesToHex

    bool HexToBytes(const std::string& hex, std::vector<uint8_t>& out) {
        if (hex.size() % 2 != 0) return false;
        out.clear();
        out.reserve(hex.size() / 2);
        auto hexVal = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
            if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
            return -1;
        };
        for (size_t i = 0; i < hex.size(); i += 2) {
            int hi = hexVal(hex[i]);
            int lo = hexVal(hex[i + 1]);
            if (hi < 0 || lo < 0) return false;
            out.push_back(static_cast<uint8_t>((hi << 4) | lo));
        }
        return true;
    } //\ HexToBytes

    std::optional<SignatureRecord> LoadSignatureFile(const std::string& key) {
        fs::path path = GetSignatureFilePath(key);
        std::ifstream in(path, std::ios::binary);
        if (!in.is_open()) {
            return std::nullopt;
        }

        SignatureRecord rec;
        rec.key = SanitizeRecordKey(key);

        std::string headerLine;
        size_t byteCount = 0;
        while (std::getline(in, headerLine)) {
            if (!headerLine.empty() && headerLine.back() == '\r') {
                headerLine.pop_back();
            }
            if (headerLine == "END_HEADER") {
                break;
            }
            auto eq = headerLine.find('=');
            if (eq == std::string::npos) continue;
            std::string k = headerLine.substr(0, eq);
            std::string v = headerLine.substr(eq + 1);
            if (k == "orig_addr") {
                rec.originalAddress = static_cast<uintptr_t>(std::stoull(v, nullptr, 16));
            } else if (k == "target_offset") {
                rec.targetOffsetInWindow = static_cast<ptrdiff_t>(std::stoll(v, nullptr, 10));
            } else if (k == "size") {
                byteCount = static_cast<size_t>(std::stoull(v, nullptr, 10));
            }
        }

        if (byteCount == 0 || byteCount > (16 * 1024 * 1024)) {
            return std::nullopt;
        }

        rec.bytes.resize(byteCount);
        rec.mask.resize(byteCount);
        in.read(reinterpret_cast<char*>(rec.bytes.data()), static_cast<std::streamsize>(byteCount));
        in.read(reinterpret_cast<char*>(rec.mask.data()), static_cast<std::streamsize>(byteCount));
        if (!in.good()) {
            return std::nullopt;
        }

        return rec;
    } //\ LoadSignatureFile

    void SignatureMonitorWorker() {
        while (g_isSigMonitorRunning.load()) {
            std::vector<ActiveSignatureTarget> snapshot;
            int minIntervalMs = 100;

            {
                std::lock_guard<std::mutex> lock(g_sigTargetsMutex);
                if (g_activeSigTargets.empty()) {
                    break;
                }
                snapshot.reserve(g_activeSigTargets.size());
                bool first = true;
                for (const auto& kv : g_activeSigTargets) {
                    const ActiveSignatureTarget& entry = kv.second;
                    if (!entry.hProcess || entry.hProcess == INVALID_HANDLE_VALUE || entry.address == 0) {
                        continue;
                    }
                    snapshot.push_back(entry);
                    if (first || entry.intervalMs < minIntervalMs) {
                        minIntervalMs = entry.intervalMs;
                        first = false;
                    }
                }
            }

            if (snapshot.empty()) {
                break;
            }

            for (const auto& target : snapshot) {
                if (!g_isSigMonitorRunning.load()) {
                    break;
                }

                float val = 0.0f;
                SIZE_T bytesRead = 0;
                BOOL ok = ReadProcessMemory(
                    target.hProcess,
                    reinterpret_cast<LPCVOID>(target.address),
                    &val,
                    sizeof(float),
                    &bytesRead
                );

                if (ok && bytesRead == sizeof(float)) {
                    std::ostringstream line;
                    line << "[sig:" << target.key << "] 0x"
                        << std::hex << std::nouppercase << target.address
                        << std::dec << " | " << std::fixed << std::setprecision(4) << val << "\n";

                    HANDLE hPty = CreateFileA(
                        target.ptyPath.c_str(),
                        GENERIC_WRITE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE,
                        nullptr,
                        OPEN_EXISTING,
                        FILE_ATTRIBUTE_NORMAL,
                        nullptr
                    );
                    if (hPty != INVALID_HANDLE_VALUE) {
                        const std::string& outStr = line.str();
                        DWORD written = 0;
                        WriteFile(hPty, outStr.data(), static_cast<DWORD>(outStr.size()), &written, nullptr);
                        CloseHandle(hPty);
                    }

                    if (IsServerConnected()) {
                        std::ostringstream pkt;
                        pkt << "<0x" << std::hex << std::nouppercase << target.address
                            << "," << std::dec << std::fixed << std::setprecision(6) << val << ">\n";
                        SendToServer(pkt.str());
                    }
                }
            }

            if (minIntervalMs < 10) {
                minIntervalMs = 10;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(minIntervalMs));
        }

        g_isSigMonitorRunning.store(false);
    } //\ SignatureMonitorWorker

    bool SaveSignature(HANDLE hProcess, const std::string& key, uintptr_t targetAddress, size_t radiusBytes) {
            if (!hProcess || hProcess == INVALID_HANDLE_VALUE || targetAddress == 0) {
                return false;
            }
            std::string safeKey = SanitizeSigKey(key);
            if (safeKey.empty()) {
                return false;
            }

            uintptr_t startAddr = (targetAddress > radiusBytes) ? (targetAddress - radiusBytes) : 0;
            uintptr_t endAddr = targetAddress + radiusBytes;
            if (endAddr < startAddr) {
                endAddr = static_cast<uintptr_t>(-1);
            }
            size_t windowSize = static_cast<size_t>(endAddr - startAddr);
            if (windowSize == 0) {
                return false;
            }

            std::vector<uint8_t> buf(windowSize, 0);
            SIZE_T bytesRead = 0;
            if (!ReadProcessMemory(hProcess, reinterpret_cast<LPCVOID>(startAddr), buf.data(), windowSize, &bytesRead) ||
                bytesRead < sizeof(float)) {
                return false;
            }
            buf.resize(bytesRead);

            std::vector<uint8_t> mask(buf.size(), 1);
            ptrdiff_t relOffset = static_cast<ptrdiff_t>(targetAddress) - static_cast<ptrdiff_t>(startAddr);
            if (relOffset >= 0 && static_cast<size_t>(relOffset) + sizeof(float) <= mask.size()) {
                for (size_t i = 0; i < sizeof(float); ++i) {
                    mask[static_cast<size_t>(relOffset) + i] = 0;
                }
            }

            std::ostringstream sigOss;
            sigOss << "SIG|" << safeKey << "|"
                   << std::hex << std::nouppercase << targetAddress << "|"
                   << std::dec << relOffset << "|"
                   << buf.size() << "|"
                   << BytesToHex(buf) << "|"
                   << BytesToHex(mask);
            std::string newSigLine = sigOss.str();
            std::string sigPrefix = "SIG|" + safeKey + "|";

            std::vector<std::string> lines;
            bool replaced = false;
            std::ifstream in(kRecordsFilePath);
            if (in.is_open()) {
                std::string line;
                while (std::getline(in, line)) {
                    if (line.empty()) continue;
                    if (line.rfind(sigPrefix, 0) == 0) {
                        lines.push_back(newSigLine);
                        replaced = true;
                    } else {
                        lines.push_back(line);
                    }
                }
            }

            if (!replaced) {
                lines.push_back(newSigLine);
            }

            return WriteAllLinesAtomic(kRecordsFilePath, lines);
        } //\ SaveSignature

        bool PullSignature(HANDLE hProcess, DWORD /*processId*/, const std::string& key,
                           const std::string& ptyTarget, int intervalMs) {
            if (!hProcess || hProcess == INVALID_HANDLE_VALUE) {
                return false;
            }
            std::string safeKey = SanitizeSigKey(key);
            if (safeKey.empty()) {
                return false;
            }

            std::ifstream in(kRecordsFilePath);
            if (!in.is_open()) {
                return false;
            }

            std::string sigPrefix = "SIG|" + safeKey + "|";
            SignatureRecord rec;
            bool found = false;

            std::string line;
            while (std::getline(in, line)) {
                if (line.rfind(sigPrefix, 0) != 0) continue;

                std::vector<std::string> parts;
                std::stringstream ss(line);
                std::string token;
                while (std::getline(ss, token, '|')) {
                    parts.push_back(token);
                }
                if (parts.size() < 7) continue;

                try {
                    rec.key = parts[1];
                    rec.originalAddress = static_cast<uintptr_t>(std::stoull(parts[2], nullptr, 16));
                    rec.targetOffsetInWindow = static_cast<ptrdiff_t>(std::stoll(parts[3], nullptr, 10));
                    size_t expectedSize = static_cast<size_t>(std::stoull(parts[4], nullptr, 10));
                    if (!HexToBytes(parts[5], rec.bytes) || !HexToBytes(parts[6], rec.mask)) continue;
                    if (rec.bytes.size() != expectedSize || rec.bytes.size() != rec.mask.size() || rec.bytes.empty()) {
                        continue;
                    }
                    found = true;
                    break;
                } catch (...) {
                    continue;
                }
            }

            if (!found) {
                return false;
            }

            uintptr_t resolvedTarget = 0;

            if (rec.originalAddress != 0) {
                uintptr_t origStart = static_cast<uintptr_t>(
                    static_cast<intptr_t>(rec.originalAddress) - rec.targetOffsetInWindow);
                std::vector<uint8_t> quickBuf(rec.bytes.size(), 0);
                SIZE_T quickRead = 0;
                if (ReadProcessMemory(hProcess, reinterpret_cast<LPCVOID>(origStart), quickBuf.data(),
                                      quickBuf.size(), &quickRead) &&
                    quickRead == rec.bytes.size() &&
                    FindPatternInBuffer(quickBuf, rec.bytes, rec.mask, 0) == 0) {
                    resolvedTarget = static_cast<uintptr_t>(
                        static_cast<intptr_t>(origStart) + rec.targetOffsetInWindow);
                }
            }

            if (resolvedTarget == 0) {
                SYSTEM_INFO si{};
                GetSystemInfo(&si);
                uintptr_t addr = reinterpret_cast<uintptr_t>(si.lpMinimumApplicationAddress);
                uintptr_t maxAddr = reinterpret_cast<uintptr_t>(si.lpMaximumApplicationAddress);

                while (addr < maxAddr && resolvedTarget == 0) {
                    MEMORY_BASIC_INFORMATION mbi{};
                    if (VirtualQueryEx(hProcess, reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi)) != sizeof(mbi)) {
                        break;
                    }

                    if (IsReadableRegion(mbi) && mbi.RegionSize >= rec.bytes.size()) {
                        std::vector<uint8_t> regionBuf(mbi.RegionSize, 0);
                        SIZE_T bytesRead = 0;
                        if (ReadProcessMemory(hProcess, mbi.BaseAddress, regionBuf.data(),
                                              mbi.RegionSize, &bytesRead) &&
                            bytesRead >= rec.bytes.size()) {
                            regionBuf.resize(bytesRead);
                            size_t hitIdx = FindPatternInBuffer(regionBuf, rec.bytes, rec.mask, 0);
                            if (hitIdx != static_cast<size_t>(-1)) {
                                uintptr_t matchedWindowBase = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + hitIdx;
                                resolvedTarget = static_cast<uintptr_t>(
                                    static_cast<intptr_t>(matchedWindowBase) + rec.targetOffsetInWindow);
                                break;
                            }
                        }
                    }

                    uintptr_t nextAddr = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
                    if (nextAddr <= addr) break;
                    addr = nextAddr;
                }
            }

            if (resolvedTarget == 0) {
                return false;
            }

            StopSignatureMonitor();

            if (intervalMs < 10) {
                intervalMs = 10;
            }

            std::string resolvedPty = NormalizeSigPtyPath(ptyTarget);
            if (intervalMs < 10) {
              intervalMs = 10;
            }

            {
                std::lock_guard<std::mutex> lock(g_sigTargetsMutex);
                g_activeSigTargets[safeKey] = ActiveSignatureTarget{
                    safeKey,
                    hProcess,
                    resolvedTarget,
                    resolvedPty,
                    intervalMs
                };
            }

            std::lock_guard<std::mutex> lock(g_sigMonitorMutex);
            g_isSigMonitorRunning.store(true);
            g_sigMonitorThread = std::thread(SignatureMonitorWorker);

            std::lock_guard<std::mutex> lifeLock(g_sigMonitorLifecycleMutex);
            if (!g_isSigMonitorRunning.load()) {
                if (g_sigMonitorThread.joinable()) {
                    g_sigMonitorThread.join();
                }
                g_isSigMonitorRunning.store(true);
                g_sigMonitorThread = std::thread(SignatureMonitorWorker);
            }

            return true;
        } //\ PullSignature

    void StopSignatureMonitor() {
        g_isSigMonitorRunning.store(false);
        {
            std::lock_guard<std::mutex> lock(g_sigTargetsMutex);
            g_activeSigTargets.clear();
        }
        std::lock_guard<std::mutex> lifeLock(g_sigMonitorLifecycleMutex);
        if (g_sigMonitorThread.joinable()) {
            g_sigMonitorThread.join();
        }
    } //\ StopSignatureMonitor

    bool IsSignatureMonitorRunning() {
        return g_isSigMonitorRunning.load();
    } //\ IsSignatureMonitorRunning

    fs::path GetSingleRecordFilePath() {
        return fs::path("config") / "record";
    } //\ GetSingleRecordFilePath

    std::vector<SignatureRecord> LoadAllSignaturesFromFile() {
        std::vector<SignatureRecord> records;
        std::ifstream in(GetSingleRecordFilePath(), std::ios::binary);
        if (!in.is_open()) {
            return records;
        }

        std::string line;
        bool inBlock = false;
        SignatureRecord current;

        auto trimCr = [](std::string& s) {
            if (!s.empty() && s.back() == '\r') s.pop_back();
        };

        while (std::getline(in, line)) {
            trimCr(line);
            if (!inBlock) {
                if (line.rfind("[SIG ", 0) == 0 && line.back() == ']') {
                    current = SignatureRecord{};
                    current.key = line.substr(5, line.size() - 6);
                    inBlock = true;
                }
            } else {
                if (line == "[/SIG]") {
                    if (!current.key.empty() && !current.bytes.empty() &&
                        current.bytes.size() == current.mask.size()) {
                        records.push_back(std::move(current));
                    }
                    inBlock = false;
                } else if (line.rfind("orig_addr=", 0) == 0) {
                    current.originalAddress = static_cast<uintptr_t>(
                        std::stoull(line.substr(10), nullptr, 16));
                } else if (line.rfind("target_offset=", 0) == 0) {
                    current.targetOffsetInWindow = static_cast<ptrdiff_t>(
                        std::stoll(line.substr(14), nullptr, 10));
                } else if (line.rfind("bytes=", 0) == 0) {
                    HexToBytes(line.substr(6), current.bytes);
                } else if (line.rfind("mask=", 0) == 0) {
                    HexToBytes(line.substr(5), current.mask);
                }
            }
        }

        return records;
    } //\ LoadAllSignaturesFromFile

    bool WriteAllSignaturesToFile(const std::vector<SignatureRecord>& records) {
        std::error_code ec;
        fs::create_directories(fs::path("config"), ec);

        std::ofstream out(GetSingleRecordFilePath(), std::ios::binary | std::ios::trunc);
        if (!out.is_open()) {
            return false;
        }

        for (const auto& rec : records) {
            out << "[SIG " << rec.key << "]\n"
                << "orig_addr=" << std::hex << std::nouppercase << rec.originalAddress << "\n"
                << "target_offset=" << std::dec << rec.targetOffsetInWindow << "\n"
                << "size=" << std::dec << rec.bytes.size() << "\n"
                << "bytes=" << BytesToHex(rec.bytes) << "\n"
                << "mask=" << BytesToHex(rec.mask) << "\n"
                << "[/SIG]\n";
        }

        return out.good();
    } //\ WriteAllSignaturesToFile

    std::optional<SignatureRecord> LoadSignatureByKey(const std::string& key) {
        auto all = LoadAllSignaturesFromFile();
        for (auto& rec : all) {
            if (rec.key == key) {
                return rec;
            }
        }
        return std::nullopt;
    } //\ LoadSignatureByKey

} // namespace Conjure