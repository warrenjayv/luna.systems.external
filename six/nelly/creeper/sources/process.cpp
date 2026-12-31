#include "network.h"
#include "process.h"
#include "resolver.h"
#include "printer.h"

#include <windows.h>
#include <winternl.h>
#include <iostream>
#include <fstream>
#include <filesystem>
#include <iomanip>

#include <thread>
#include <mutex>
#include <atomic>
#include <cmath>
#include <chrono>
#include <map>
#include <unordered_map>
#include <tlhelp32.h>
#include <cstring>
#include <vector>

#include <unordered_set>
#include <algorithm>
#include <cctype>
#include <sstream>
#include <string>

#ifndef STATUS_SUCCESS
#define STATUS_SUCCESS ((NTSTATUS)0x00000000L)
#endif

#ifndef NT_SUCCESS
#define NT_SUCCESS(Status) (((NTSTATUS)(Status)) >= 0)
#endif

// Function pointer signatures for NT native APIs
typedef NTSTATUS(NTAPI* pfnNtOpenProcess)(
    PHANDLE ProcessHandle,
    ACCESS_MASK DesiredAccess,
    POBJECT_ATTRIBUTES ObjectAttributes,
    PCLIENT_ID ClientId
);

typedef NTSTATUS(NTAPI* pfnNtClose)(
    HANDLE Handle
);

typedef NTSTATUS(NTAPI* pfnNtReadVirtualMemory)(
    HANDLE ProcessHandle,
    PVOID BaseAddress,
    PVOID Buffer,
    SIZE_T BufferSize,
    PSIZE_T NumberOfBytesRead
);

typedef NTSTATUS(NTAPI* pfnNtQueryInformationProcess)(
    HANDLE ProcessHandle,
    ULONG ProcessInformationClass,
    PVOID ProcessInformation,
    ULONG ProcessInformationLength,
    PULONG ReturnLength
);

// Typedef for NtQueryVirtualMemory
typedef NTSTATUS(NTAPI* pfnNtQueryVirtualMemory)(
    HANDLE ProcessHandle,
    PVOID BaseAddress,
    int MemoryInformationClass, // 0 = MemoryBasicInformation
    PVOID MemoryInformation,
    SIZE_T MemoryInformationLength,
    PSIZE_T ReturnLength
);

struct PipeContext {
    std::string name;
    std::wstring pipeNameW;
    HANDLE activeWritePipe = INVALID_HANDLE_VALUE; // Current handle being written to
    std::mutex handleMutex;
    std::atomic<bool> isRunning{true};
};

struct FloatMonitorParams {
    HANDLE hProcess;
    DWORD processId;
    std::string ptyTarget;
    uintptr_t startAddress;
    uintptr_t endAddress;
    int intervalMs;
    SIZE_T stride;
};

struct FloatHeuristicParams {
    float maxDistance = 10000.0f;          // Max allowed distance / coordinate range (meters)
    float maxSpeedMetersPerSec = 1000.0f;    // Average human running speed cap (~10 m/s; tune as needed)
    float minChangeThreshold = 0.001f;     // Minimum delta to count as a real movement hit
}; //\ FloatHeuristicParams

struct LiveFloatEntry {
    uintptr_t address;
    float initialValue;
    float prevValue;
    float currentValue;
    float totalDistance;
    int changeCount;
    std::chrono::steady_clock::time_point lastSampleTime;
}; //\ LiveFloatEntry

std::vector<std::vector<LiveFloatEntry>> g_userBatches;
std::vector<std::vector<LiveFloatEntry>>* g_activeFilterAllBatches = nullptr;
const size_t kFilterAllBatchSize = 1000;
static std::atomic<bool> g_isMonitoring(false);
static std::thread g_monitorThread;
static std::atomic<bool> g_isFloatMonitoring(false);
static std::thread g_floatMonitorThread;
static std::mutex g_pipeMutex;
static HANDLE g_hFloatMonitorThread = NULL;
static std::atomic<bool> g_isFloatFiltering{false};
static HANDLE g_hFloatFilterThread = NULL;
std::atomic<bool> g_isFilterAllRunning{false};
std::thread g_filterAllThread;
std::thread g_refilterThread;
std::atomic<bool> g_isRefilterRunning{false};
std::unordered_map<uintptr_t, float> g_lastFilterAllSnapshot;
SIZE_T g_lastFilterAllStride = sizeof(float);
std::mutex g_userBatchMutex;
std::thread g_batchThread;
std::atomic<bool> g_isBatchRunning{false};
std::mutex g_filterAllBatchMutex;
std::vector<std::vector<LiveFloatEntry>> g_publishedFilterAllBatches;
std::mutex g_batchSenderMutex;
std::thread g_batchSenderThread;
std::atomic<bool> g_isBatchSenderRunning{false};
std::vector<std::vector<LiveFloatEntry>> g_allocatedServerBatches;
std::vector<LiveFloatEntry> g_cachedBatchEntries;
std::mutex g_cachedBatchMutex;
std::mutex g_batchLifecycleMutex;
std::string g_activeBatchPtyTarget;
std::mutex g_batchPtyMutex;
std::atomic<int> g_batchIntervalMs{200};
std::atomic<int> g_selectedServerSlotOneBased{0};
std::atomic<bool> g_isRecallFloatMonitorRunning{false};
std::thread g_recallFloatMonitorThread;
std::mutex g_recallFloatMonitorMutex;
std::atomic<float> g_filterAllMaxFloatRange{1000.0f};
std::mutex g_thresholdMutex;
TransformSignatureThresholds g_thresholds{};
std::mutex g_workerMutex;
std::thread g_workerThread;
std::mutex g_stxMTX;
std::thread g_stxTHRD;


bool IsReadableRegion(ULONG protect, bool includeExecutable) {
    if ((protect & PAGE_NOACCESS) != 0 || (protect & PAGE_GUARD) != 0) {
        return false;
    }
    const ULONG base = protect & 0xFF;
    const bool data = (base == PAGE_READONLY) || (base == PAGE_READWRITE) || (base == PAGE_WRITECOPY);
    const bool exec = (base == PAGE_EXECUTE_READ) || (base == PAGE_EXECUTE_READWRITE) ||
                      (base == PAGE_EXECUTE_WRITECOPY);
    return data || (includeExecutable && exec);
}

bool InFiniteRange(float v, float lo, float hi) {
    return std::isfinite(v) && (v >= lo) && (v <= hi);
}

#pragma pack(push, 1)
struct RawTransform40 {
    float rot[4];   // 16 bytes (x, y, z, w)
    float pos[3];   // 12 bytes (x, y, z)
    float scale[3]; // 12 bytes (x, y, z)
};

#pragma pack(pop)
static_assert(sizeof(RawTransform40) == 40, "Transform signature must be 40 bytes");

constexpr ULONG kMemBasicInfoClass = 0;

bool MatchesTransform40(const RawTransform40& block, const TransformSignatureThresholds& t) {
    for (int i = 0; i < 4; ++i) {
        if (!InFiniteRange(block.rot[i], t.quatMin, t.quatMax)) {
            return false;
        }
    }
    for (int i = 0; i < 3; ++i) {
        if (!InFiniteRange(block.pos[i], t.posMin, t.posMax)) {
            return false;
        }
    }
    for (int i = 0; i < 3; ++i) {
        const float s = block.scale[i];
        if (!std::isfinite(s) || s <= t.scaleMinExclusive || s > t.scaleMax) {
            return false;
        }
    }
    return true;
} //\  MatchesTransform40

bool IsValidQuat4(const float q[4], float lo, float hi, bool requireUnit) {
    float normSq = 0.0f;
    for (int i = 0; i < 4; ++i) {
        if (!InFiniteRange(q[i], lo, hi)) {
            return false;
        }
        normSq += q[i] * q[i];
    }
    if (normSq <= 1e-6f) {
        return false; // Rejects (0, 0, 0, 0)
    }
    if (requireUnit && (normSq < 0.5f || normSq > 1.5f)) {
        return false;
    }
    return true;
} //\ IsValidQuat4

bool IsNearZero3(const float v[3], float eps) {
    return (std::fabs(v[0]) <= eps) &&
           (std::fabs(v[1]) <= eps) &&
           (std::fabs(v[2]) <= eps);
} //\ IsNearZero

struct TrackedTransform {
    TransformSignatureMatch state{};
    bool hasPrevPos = false;
    float prevPos[3]{};
    bool hasPrevRot = false;
    float prevRot[3]{}; // RotX, RotY, RotZ
    std::chrono::steady_clock::time_point prevTime{};
    float velocity = 0.0f;
    float rotDelta[3]{};
    bool rotChanged = false;
    int unreadableStrikes = 0;
}; //\ TrackedTransform

bool HasRotXYZChanged(const float prevRot[3], const float curRot[4],
                      float minDelta, float outDelta[3]) {
    bool anyChanged = false;
    for (int axis = 0; axis < 3; ++axis) {
        const float delta = std::fabs(curRot[axis] - prevRot[axis]);
        outDelta[axis] = delta;
        if (delta >= minDelta) {
            anyChanged = true;
        }
    }
    return anyChanged;
}

float ComputeVelocity(const float prev[3], const float cur[3], double dtSec) {
    if (dtSec <= 1e-6) {
        return 0.0f;
    }
    const double dx = static_cast<double>(cur[0]) - static_cast<double>(prev[0]);
    const double dy = static_cast<double>(cur[1]) - static_cast<double>(prev[1]);
    const double dz = static_cast<double>(cur[2]) - static_cast<double>(prev[2]);
    const double dist = std::sqrt(dx * dx + dy * dy + dz * dz);
    return static_cast<float>(dist / dtSec);
} //\ ComputeVelocity

void MergeCandidates(std::vector<TrackedTransform>& tracked,
                     const std::vector<TransformSignatureMatch>& scanned,
                     size_t maxTracked) {
    for (const auto& m : scanned) {
        auto it = std::find_if(tracked.begin(), tracked.end(),
                               [&](const TrackedTransform& t) { return t.state.address == m.address; });
        if (it == tracked.end()) {
            if (tracked.size() >= maxTracked) {
                break;
            }
            TrackedTransform entry{};
            entry.state = m;
            tracked.push_back(entry);
        } else {
            it->state.protect = m.protect;
            it->unreadableStrikes = 0;
        }
    }
} //\ MergeCandidates

struct NativeMemBasicInfo {
    PVOID BaseAddress;
    PVOID AllocationBase;
    ULONG AllocationProtect;
    USHORT PartitionId;
    SIZE_T RegionSize;
    ULONG State;
    ULONG Protect;
    ULONG Type;
};

using pfnNtQueryVirtualMemoryLocal = NTSTATUS(NTAPI*)(
    HANDLE, PVOID, ULONG, PVOID, SIZE_T, PSIZE_T);
using pfnNtReadVirtualMemoryLocal = NTSTATUS(NTAPI*)(
    HANDLE, PVOID, PVOID, SIZE_T, PSIZE_T);


void JoinBatchSenderIfNeeded() {
    if (g_batchSenderThread.joinable()) {
        g_batchSenderThread.join();
    }
} //\ JoinBatchSenderIfNeeded

void JoinBatchThreadIfNeeded() {
    if (g_batchThread.joinable()) {
        g_batchThread.join();
    }
} //\ JoinBatchThreadIfNeeded

void JoinFilterAllThreadIfNeeded() {
    if (g_filterAllThread.joinable()) {
        g_filterAllThread.join();
    }
} //\ JoinFilterAllThreadIfNeeded

size_t GetFilterAllBatchCount() {
    std::lock_guard<std::mutex> lock(g_filterAllBatchMutex);
    if (!g_isFilterAllRunning.load() || g_activeFilterAllBatches == nullptr) {
        return 0;
    }
    return g_activeFilterAllBatches->size();
}//\ GetFilterAllBatchCount

struct ActivePipe {
    HANDLE hPipe = INVALID_HANDLE_VALUE;
    std::string name;
    std::thread connectionThread;
};

// active data structures
static std::map<std::string, std::unique_ptr<PipeContext>> g_activePipes;

namespace ProcessHelper {

    bool IsValidTransform40(const float rot[4],
                        const float pos[3],
                        const float scale[3],
                        const TransformSignatureThresholds& t,
                        const TransformBatchConfig& cfg) {
        // 1. Rotation: [-1, 1] and non-zero (optional unit-length check)
        if (!IsValidQuat4(rot, t.quatMin, t.quatMax, cfg.requireUnitQuat)) {
            return false;
        }

        // 2. Position: finite, in bounds, and NOT all zeroes
        for (int i = 0; i < 3; ++i) {
            if (!InFiniteRange(pos[i], t.posMin, t.posMax)) {
                return false;
            }
        }
        if (IsNearZero3(pos, cfg.zeroEpsilon)) {
            return false;
        }

        // 3. Scale: strictly > 0 (kills 0.0 and -0.0) and <= scaleMax
        for (int i = 0; i < 3; ++i) {
            const float s = scale[i];
            if (!std::isfinite(s) || s <= 0.0f || s > t.scaleMax) {
                return false;
            }
        }

        return true;
    } //\ IsValidTransform40

    std::vector<TransformBatchEntry> BuildTransformBatches(
        const std::vector<TransformSignatureMatch>& candidates,
        size_t batchSize) 
    {

        const size_t chunk = (batchSize == 0) ? 64 : batchSize;
        std::vector<TransformBatchEntry> table;
        table.reserve(candidates.size());

        for (size_t i = 0; i < candidates.size(); ++i) {
            const auto& c = candidates[i];
            TransformBatchEntry entry{};
            entry.address = c.address;
            entry.protect = c.protect;
            std::memcpy(entry.rot, c.rot, sizeof(entry.rot));
            std::memcpy(entry.pos, c.pos, sizeof(entry.pos));
            std::memcpy(entry.scale, c.scale, sizeof(entry.scale));
            entry.batchId = i / chunk;
            entry.active = true;
            table.push_back(entry);
        }
        return table;
    } //\ BuildTransformBatches

    HANDLE CreateNewPipeInstance(const std::wstring& pipeNameW) {
        return CreateNamedPipeW(
            pipeNameW.c_str(),
            PIPE_ACCESS_OUTBOUND,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
            PIPE_UNLIMITED_INSTANCES,
            65536,
            65536,
            0,
            nullptr
        );
    } //\ CreateNewPipeInstance

// Native Windows thread procedure for listening to pipe connections
    DWORD WINAPI PipeListenerThreadProc(LPVOID lpParam) {
        PipeContext* ctx = static_cast<PipeContext*>(lpParam);

        while (ctx->isRunning) {
            // 1. Always spin up a fresh, idle pipe instance ready for the next reader
            HANDLE hNextPipe = CreateNewPipeInstance(ctx->pipeNameW);
            if (hNextPipe == INVALID_HANDLE_VALUE) {
                std::cerr << "[-] Pipe '" << ctx->name << "' instance error: " << GetLastError() << "\n";
                Sleep(500);
                continue;
            }

            // 2. Wait for a reader (cat) to attach to this fresh instance
            BOOL connected = ConnectNamedPipe(hNextPipe, NULL) ? TRUE : (GetLastError() == ERROR_PIPE_CONNECTED);
            if (connected && ctx->isRunning) {
                std::cout << "\n[+] Reader connected to pipe '" << ctx->name << "'!\n" << std::flush;

                // 3. Swap the newly connected handle in as the active output target, closing any stale one
                std::lock_guard<std::mutex> lock(ctx->handleMutex);
                if (ctx->activeWritePipe != INVALID_HANDLE_VALUE) {
                    DisconnectNamedPipe(ctx->activeWritePipe);
                    CloseHandle(ctx->activeWritePipe);
                }
                ctx->activeWritePipe = hNextPipe;
                // Loop immediately repeats, creating a new waiting instance so the pipe is NEVER busy
            } else {
                CloseHandle(hNextPipe);
                break;
            }
        }
        return 0;
    } //\ PipeListenerThreadProc

    bool StartCustomPipe(const std::string& pipeName) {
        std::lock_guard<std::mutex> lock(g_pipeMutex);
        if (g_activePipes.find(pipeName) != g_activePipes.end()) {
            std::cout << "[-] Pipe '" << pipeName << "' already exists.\n";
            return false;
        }

        auto ctx = std::make_unique<PipeContext>();
        ctx->name = pipeName;
        ctx->pipeNameW = L"\\\\.\\pipe\\" + std::wstring(pipeName.begin(), pipeName.end());
        ctx->isRunning = true;

        // Pre-warm 3 concurrent pipe listener threads so the kernel ALWAYS has idle instances ready
        for (int i = 0; i < 3; ++i) {
            HANDLE hThread = CreateThread(nullptr, 0, PipeListenerThreadProc, ctx.get(), 0, nullptr);
            if (hThread) {
                CloseHandle(hThread);
            }
        }

        g_activePipes.emplace(pipeName, std::move(ctx));
        std::cout << "[+] Custom pipe '" << pipeName << "' registered (3x pool) on //./pipe/" << pipeName << "\n";
        return true;
    } //\ StartCustomPipe

    // Helper to locate the first active thread ID for a target process
    DWORD GetFirstThreadId(DWORD processId) {
        HANDLE hSnapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (hSnapshot == INVALID_HANDLE_VALUE) return 0;

        THREADENTRY32 te;
        te.dwSize = sizeof(THREADENTRY32);
        DWORD targetThreadId = 0;

        if (Thread32First(hSnapshot, &te)) {
            do {
                if (te.th32OwnerProcessID == processId) {
                    targetThreadId = te.th32ThreadID;
                    break;
                }
            } while (Thread32Next(hSnapshot, &te));
        }
        CloseHandle(hSnapshot);
        return targetThreadId;
    }

    // Generic Background Worker for Register/State Monitoring
    void GenericMonitorWorker(DWORD processId) {
        std::cout << "\n[*] Floating Registers Monitor active for PID " << processId 
                  << " -> Streaming to console. Type 'stop' to halt.\n" << std::flush;

        DWORD threadId = GetFirstThreadId(processId);
        if (!threadId) {
            std::cerr << "[-] Error: No active threads found for PID " << processId << "\n";
            g_isMonitoring = false;
            return;
        }

        while (g_isMonitoring) {
            HANDLE hThread = OpenThread(THREAD_GET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, threadId);
            if (hThread) {
                SuspendThread(hThread);

                CONTEXT ctx;
                std::memset(&ctx, 0, sizeof(CONTEXT));
                ctx.ContextFlags = CONTEXT_FLOATING_POINT; // Targets FPU & XMM registers
                
                if (GetThreadContext(hThread, &ctx)) {
                    // \r returns to start, \033[2K completely clears the current console line
                    std::cout << "\r\033[2K[PID:" << processId << "] ";
                    
                    for (int i = 0; i < 4; i++) {
                        std::cout << "XMM" << i << ":[0x" << std::hex << std::setfill('0') 
                                  << std::setw(16) << ctx.VectorRegister[i].High 
                                  << std::setw(16) << ctx.VectorRegister[i].Low << std::dec << "] ";
                    }
                    std::cout << std::flush;
                }

                ResumeThread(hThread);
                CloseHandle(hThread);
            }

            // ~4 FPS refresh rate to keep console responsive
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }

        std::cout << "\n[+] Floating register monitor stopped.\n" << std::flush;
        
    } // GenericMonitorWorker

    bool StartMonitor(HANDLE hProcess, DWORD processId) {
        // Suppress unused parameter warning since the thread worker only requires the PID
        (void)hProcess;
        
        if (g_isMonitoring) {
            std::cout << "[-] A monitor task is already active. Type 'stop' first.\n";
            return false;
        }

        g_isMonitoring = true;
        // Launch background worker printing directly to the local terminal
        g_monitorThread = std::thread(GenericMonitorWorker, processId);
        return true;
    } //\ StartMonitor

    void StopMonitor() {
        if (!g_isMonitoring) {
            std::cout << "[-] No active monitor running.\n";
            return;
        }

        g_isMonitoring = false;
        if (g_monitorThread.joinable()) {
            g_monitorThread.join(); // Safely join the background thread back to main
        }
        std::cout << "\n[+] Monitor successfully stopped.\n";
    } // StopMonitor

    // Helper to manually find functions in ntdll.dll export table without kernel32
    LPVOID FindExport(HMODULE hModule, const char* lpFunctionName) {
        PIMAGE_DOS_HEADER pDosHeader = (PIMAGE_DOS_HEADER)hModule;
        PIMAGE_NT_HEADERS pNtHeaders = (PIMAGE_NT_HEADERS)((BYTE*)hModule + pDosHeader->e_lfanew);
        
        PIMAGE_EXPORT_DIRECTORY pExportDir = (PIMAGE_EXPORT_DIRECTORY)((BYTE*)hModule + 
            pNtHeaders->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].VirtualAddress);

        DWORD* pAddressOfFunctions = (DWORD*)((BYTE*)hModule + pExportDir->AddressOfFunctions);
        DWORD* pAddressOfNames = (DWORD*)((BYTE*)hModule + pExportDir->AddressOfNames);
        WORD* pAddressOfNameOrdinals = (WORD*)((BYTE*)hModule + pExportDir->AddressOfNameOrdinals);

        for (DWORD i = 0; i < pExportDir->NumberOfNames; i++) {
            char* functionName = (char*)hModule + pAddressOfNames[i];
            if (strcmp(functionName, lpFunctionName) == 0) {
                WORD ordinal = pAddressOfNameOrdinals[i];
                return (LPVOID)((BYTE*)hModule + pAddressOfFunctions[ordinal]);
            }
        }
        return nullptr;
    }

    // Helper to get ntdll.dll handle directly from the Process Environment Block (PEB)
    HMODULE GetNtdllHandle() {
    #if defined(_WIN64)
        PPEB pPeb = (PPEB)__readgsqword(0x60);
    #else
        PPEB pPeb = (PPEB)__readfsdword(0x30);
    #endif
        
        PPEB_LDR_DATA pLdr = pPeb->Ldr;
        PLIST_ENTRY pListHead = &pLdr->InMemoryOrderModuleList;
        PLIST_ENTRY pListCurrent = pListHead->Flink;

        // Second entry in InMemoryOrder is typically ntdll.dll
        PLDR_DATA_TABLE_ENTRY pEntry = CONTAINING_RECORD(pListCurrent, LDR_DATA_TABLE_ENTRY, InMemoryOrderLinks);
        pEntry = CONTAINING_RECORD(pEntry->InMemoryOrderLinks.Flink, LDR_DATA_TABLE_ENTRY, InMemoryOrderLinks);

        return (HMODULE)pEntry->DllBase;
    }

    HANDLE OpenProcessRead(DWORD processId) {
        HMODULE hNtdll = GetNtdllHandle();
        if (!hNtdll) return NULL;

        pfnNtOpenProcess NtOpenProcess = (pfnNtOpenProcess)FindExport(hNtdll, "NtOpenProcess");
        if (!NtOpenProcess) return NULL;

        HANDLE hProcess = NULL;
        OBJECT_ATTRIBUTES objAttr;
        InitializeObjectAttributes(&objAttr, NULL, 0, NULL, NULL);

        CLIENT_ID clientId;
        clientId.UniqueProcess = (HANDLE)(ULONG_PTR)processId;
        clientId.UniqueThread = NULL;

        // Least-privilege access: read-only memory and query flags
        ACCESS_MASK desiredAccess = PROCESS_VM_READ | PROCESS_QUERY_INFORMATION;

        NTSTATUS status = NtOpenProcess(&hProcess, desiredAccess, &objAttr, &clientId);
        if (status >= 0) { // NT_SUCCESS check
            return hProcess;
        }

        return NULL;
    }

    void CloseHandleNative(HANDLE hHandle) {
        if (!hHandle || hHandle == INVALID_HANDLE_VALUE) return;
        HMODULE hNtdll = GetNtdllHandle();
        if (!hNtdll) return;

        pfnNtClose NtClose = (pfnNtClose)FindExport(hNtdll, "NtClose");
        if (NtClose) {
            NtClose(hHandle);
        }
    }

    uintptr_t GetProcessBaseAddress(HANDLE hProcess) {
        HMODULE hNtdll = GetNtdllHandle();
        if (!hNtdll) return 0;

        pfnNtQueryInformationProcess NtQueryInformationProcess = 
            (pfnNtQueryInformationProcess)FindExport(hNtdll, "NtQueryInformationProcess");
        pfnNtReadVirtualMemory NtReadVirtualMemory = 
            (pfnNtReadVirtualMemory)FindExport(hNtdll, "NtReadVirtualMemory");

        if (!NtQueryInformationProcess || !NtReadVirtualMemory) return 0;

        PROCESS_BASIC_INFORMATION pbi;
        ULONG returnLength = 0;

        NTSTATUS status = NtQueryInformationProcess(
            hProcess, 
            0, 
            &pbi, 
            sizeof(pbi), 
            &returnLength
        );

        if (status < 0 || !pbi.PebBaseAddress) {
            return 0;
        }

        uintptr_t imageBasePtrLocation = (uintptr_t)pbi.PebBaseAddress + 
    #if defined(_WIN64)
            0x10;
    #else
            0x8;
    #endif

        uintptr_t imageBaseAddress = 0;
        SIZE_T bytesRead = 0;
        status = NtReadVirtualMemory(hProcess, (PVOID)imageBasePtrLocation, &imageBaseAddress, sizeof(imageBaseAddress), &bytesRead);

        if (status >= 0 && bytesRead == sizeof(imageBaseAddress)) {
            return imageBaseAddress;
        }

        return 0;
    }

    bool ReadMemoryRange(HANDLE hProcess, uintptr_t startAddress, uintptr_t finishAddress, unsigned char* outBuffer, SIZE_T bufferSize, SIZE_T* totalBytesRead) {
        if (finishAddress <= startAddress || bufferSize == 0) return false;

        HMODULE hNtdll = GetNtdllHandle();
        if (!hNtdll) return false;

        pfnNtReadVirtualMemory NtReadVirtualMemory = (pfnNtReadVirtualMemory)FindExport(hNtdll, "NtReadVirtualMemory");
        if (!NtReadVirtualMemory) return false;

        uintptr_t currentAddress = startAddress;
        SIZE_T totalRead = 0;
        SIZE_T bytesRemaining = finishAddress - startAddress;

        while (currentAddress < finishAddress && totalRead < bufferSize) {
            SIZE_T bytesToRead = (bytesRemaining < (bufferSize - totalRead)) ? bytesRemaining : (bufferSize - totalRead);
            SIZE_T bytesReadThisChunk = 0;

            NTSTATUS status = NtReadVirtualMemory(
                hProcess, 
                (PVOID)currentAddress, 
                outBuffer + totalRead, 
                bytesToRead, 
                &bytesReadThisChunk
            );

            if (status >= 0 && bytesReadThisChunk > 0) {
                totalRead += bytesReadThisChunk;
                currentAddress += bytesReadThisChunk;
                bytesRemaining -= bytesReadThisChunk;
            } else {
                outBuffer[totalRead] = 0; 
                totalRead++;
                currentAddress++;
                bytesRemaining--;
            }
        }

        if (totalBytesRead) {
            *totalBytesRead = totalRead;
        }

        return (totalRead > 0);
    }

    bool DumpToFile(const unsigned char* buffer, SIZE_T size, uintptr_t baseAddress, const std::string& filename) {
        std::ofstream outFile(filename, std::ios::out | std::ios::binary);
        if (!outFile.is_open()) {
            std::cerr << "[-] Failed to open file '" << filename << "' for writing.\n";
            return false;
        }

        for (SIZE_T i = 0; i < size; i += 16) {
            outFile << "  0x" << std::hex << std::setw(8) << std::setfill('0') << (baseAddress + i) << ": ";
            
            for (SIZE_T j = 0; j < 16; j++) {
                if (i + j < size) {
                    outFile << std::hex << std::setw(2) << std::setfill('0') << (int)buffer[i + j] << " ";
                } else {
                    outFile << "   ";
                }
            }

            outFile << " | ";

            for (SIZE_T j = 0; j < 16 && i + j < size; j++) {
                unsigned char c = buffer[i + j];
                outFile << (char)(std::isprint(c) ? c : '.');
            }
            outFile << std::dec << "\n";
        }

        outFile.close();
        return true;
    }

    void PrintHexDump(const unsigned char* buffer, SIZE_T size, uintptr_t baseAddress) {
        for (SIZE_T i = 0; i < size; i += 16) {
            std::cout << "  0x" << std::hex << std::setw(8) << std::setfill('0') << (baseAddress + i) << ": ";
            
            for (SIZE_T j = 0; j < 16; j++) {
                if (i + j < size) {
                    std::cout << std::hex << std::setw(2) << std::setfill('0') << (int)buffer[i + j] << " ";
                } else {
                    std::cout << "   ";
                }
            }

            std::cout << " | ";

            for (SIZE_T j = 0; j < 16 && i + j < size; j++) {
                unsigned char c = buffer[i + j];
                std::cout << (char)(std::isprint(c) ? c : '.');
            }
            std::cout << std::dec << "\n";
        }
    }

    //\ print process modules
    bool PrintProcessModules(HANDLE hProcess) {
        HMODULE hNtdll = GetNtdllHandle();
        if (!hNtdll) return false;

        pfnNtQueryInformationProcess NtQueryInformationProcess = 
            (pfnNtQueryInformationProcess)FindExport(hNtdll, "NtQueryInformationProcess");
        pfnNtReadVirtualMemory NtReadVirtualMemory = 
            (pfnNtReadVirtualMemory)FindExport(hNtdll, "NtReadVirtualMemory");

        if (!NtQueryInformationProcess || !NtReadVirtualMemory) return false;

        PROCESS_BASIC_INFORMATION pbi;
        ULONG returnLength = 0;
        NTSTATUS status = NtQueryInformationProcess(hProcess, 0, &pbi, sizeof(pbi), &returnLength);
        if (status < 0 || !pbi.PebBaseAddress) return false;

        // Read PEB.Ldr pointer (Offset 0x18 on x64)
        uintptr_t pebLdrPtrLocation = (uintptr_t)pbi.PebBaseAddress + 
#if defined(_WIN64)
            0x18;
#else
            0x0C;
#endif

        PVOID pLdr = nullptr;
        SIZE_T bytesRead = 0;
        status = NtReadVirtualMemory(hProcess, (PVOID)pebLdrPtrLocation, &pLdr, sizeof(pLdr), &bytesRead);
        if (status < 0 || !pLdr) return false;

        // Read PEB_LDR_DATA.InMemoryOrderModuleList head (Offset 0x20 on x64, 0x14 on x86)
        uintptr_t listHeadPtrLocation = (uintptr_t)pLdr + 
#if defined(_WIN64)
            0x20;
#else
            0x14;
#endif

        LIST_ENTRY listHead;
        status = NtReadVirtualMemory(hProcess, (PVOID)listHeadPtrLocation, &listHead, sizeof(listHead), &bytesRead);
        if (status < 0) return false;

        PLIST_ENTRY pCurrentLink = listHead.Flink;
        std::cout << "\n[+] Loaded Modules for Target Process:\n";
        std::cout << "------------------------------------------------------------------------\n";
        std::cout << std::left << std::setw(20) << "Base Address" << " | " << "Module Name" << "\n";
        std::cout << "------------------------------------------------------------------------\n";

        int safetyCounter = 0;
        while (pCurrentLink != (PLIST_ENTRY)listHeadPtrLocation && safetyCounter < 500) {
            // InMemoryOrderLinks offset adjustment (0x10 on x64, 0x08 on x86)
            uintptr_t pEntry = (uintptr_t)pCurrentLink - 
#if defined(_WIN64)
                0x10;
#else
                0x08;
#endif

            // DllBase offset (0x30 on x64, 0x18 on x86)
            PVOID dllBase = nullptr;
            status = NtReadVirtualMemory(hProcess, (PVOID)(pEntry + 
#if defined(_WIN64)
                0x30
#else
                0x18
#endif
            ), &dllBase, sizeof(dllBase), &bytesRead);

            // BaseDllName UNICODE_STRING offset (0x58 on x64, 0x2C on x86)
            UNICODE_STRING baseDllName;
            status = NtReadVirtualMemory(hProcess, (PVOID)(pEntry + 
#if defined(_WIN64)
                0x58
#else
                0x2C
#endif
            ), &baseDllName, sizeof(baseDllName), &bytesRead);

            if (status >= 0 && baseDllName.Buffer && baseDllName.Length > 0) {
                wchar_t* wBuf = new wchar_t[baseDllName.Length / sizeof(wchar_t) + 1]();
                status = NtReadVirtualMemory(hProcess, baseDllName.Buffer, wBuf, baseDllName.Length, &bytesRead);
                if (status >= 0) {
                    // Use standard std::cout for the address hex output, and wprintf/wcout conversion for the wide string name
                    std::cout << "0x" << std::hex << std::setw(16) << std::setfill('0') << (uintptr_t)dllBase 
                              << std::dec << " | ";
                    std::wcout << wBuf << "\n";
                }
                delete[] wBuf;
            }

            // Read next link
            LIST_ENTRY currentLinkStruct;
            status = NtReadVirtualMemory(hProcess, pCurrentLink, &currentLinkStruct, sizeof(currentLinkStruct), &bytesRead);
            if (status < 0) break;
            pCurrentLink = currentLinkStruct.Flink;
            safetyCounter++;
        }
        std::cout << "------------------------------------------------------------------------\n\n";
        return true;
    }

bool PrintProcessHeaps(HANDLE hProcess) {
        HMODULE hNtdll = GetNtdllHandle();
        if (!hNtdll) {
            std::cerr << "[-] Failed to get handle for ntdll.dll\n";
            return false;
        }

        pfnNtQueryInformationProcess NtQueryInformationProcess = 
            (pfnNtQueryInformationProcess)FindExport(hNtdll, "NtQueryInformationProcess");
        pfnNtReadVirtualMemory NtReadVirtualMemory = 
            (pfnNtReadVirtualMemory)FindExport(hNtdll, "NtReadVirtualMemory");

        if (!NtQueryInformationProcess || !NtReadVirtualMemory) {
            std::cerr << "[-] Failed to resolve NT internal functions from ntdll.\n";
            return false;
        }

        PROCESS_BASIC_INFORMATION pbi;
        ULONG returnLength = 0;
        NTSTATUS status = NtQueryInformationProcess(hProcess, 0, &pbi, sizeof(pbi), &returnLength);
        if (status < 0 || !pbi.PebBaseAddress) {
            std::cerr << "[-] NtQueryInformationProcess failed or returned null PEB. Status: 0x" 
                      << std::hex << (unsigned long)status << std::dec << "\n";
            return false;
        }

        // PEB Offsets for x64 Windows (Standard Win10/Win11 layout)
#if defined(_WIN64)
        uintptr_t numHeapsOffset = 0x118;     
        uintptr_t processHeapsOffset = 0x120; 
#else
        uintptr_t numHeapsOffset = 0x88;
        uintptr_t processHeapsOffset = 0x90;
#endif

        ULONG numberOfHeaps = 0;
        SIZE_T bytesRead = 0;

        // Read NumberOfHeaps from PEB
        status = NtReadVirtualMemory(hProcess, (PVOID)((uintptr_t)pbi.PebBaseAddress + numHeapsOffset), &numberOfHeaps, sizeof(numberOfHeaps), &bytesRead);
        if (status < 0) {
            std::cerr << "[-] Failed to read NumberOfHeaps from PEB offset 0x" << std::hex << numHeapsOffset 
                      << std::dec << ". Status: 0x" << std::hex << (unsigned long)status << std::dec << "\n";
            return false;
        }

        if (numberOfHeaps == 0) {
            std::cout << "[!] NumberOfHeaps reported as 0 in remote PEB.\n";
            return false;
        }

        // Read ProcessHeaps pointer array address from PEB
        PVOID* processHeapsArray = nullptr;
        status = NtReadVirtualMemory(hProcess, (PVOID)((uintptr_t)pbi.PebBaseAddress + processHeapsOffset), &processHeapsArray, sizeof(processHeapsArray), &bytesRead);
        if (status < 0 || !processHeapsArray) {
            std::cerr << "[-] Failed to read ProcessHeaps array pointer from PEB offset 0x" << std::hex << processHeapsOffset 
                      << std::dec << ". Status: 0x" << std::hex << (unsigned long)status << std::dec << "\n";
            return false;
        }

        // SANity Check: Ensure the pointer is in valid user-space range (not garbage)
        if ((uintptr_t)processHeapsArray < 0x10000 || (uintptr_t)processHeapsArray > 0x00007FFFFFFFFFFF) {
            std::cerr << "[-] Invalid ProcessHeaps pointer address read from PEB: 0x" 
                      << std::hex << (uintptr_t)processHeapsArray << std::dec 
                      << " (Check your PEB offsets 0x" << std::hex << numHeapsOffset << "/" << processHeapsOffset << ")\n";
            return false;
        }

        // Allocate local buffer to hold the heap handles array
        PVOID* localHeaps = new PVOID[numberOfHeaps];
        status = NtReadVirtualMemory(hProcess, processHeapsArray, localHeaps, numberOfHeaps * sizeof(PVOID), &bytesRead);
        if (status < 0) {
            std::cerr << "[-] Failed to read remote process heap handles array content. Status: 0x" 
                      << std::hex << (unsigned long)status << std::dec << "\n";
            delete[] localHeaps;
            return false;
        }

        std::cout << "\n[+] Initialized Heaps for Target Process (Total: " << numberOfHeaps << "):\n";
        std::cout << "--------------------------------------------------------\n";
        std::cout << std::left << std::setw(20) << "Heap Handle" << " | " << "Index" << "\n";
        std::cout << "--------------------------------------------------------\n";

        for (ULONG i = 0; i < numberOfHeaps; i++) {
            std::cout << "0x" << std::hex << std::setw(16) << std::setfill('0') << (uintptr_t)localHeaps[i] 
                      << std::dec << " | Heap #" << i << "\n";
        }
        std::cout << "--------------------------------------------------------\n\n";

        delete[] localHeaps;
        return true;
    } // PrintProcessHeaps

bool ReadMemoryRangeFloats(HANDLE hProcess, uintptr_t address, int count, const std::string& outFilename) {
        SIZE_T stride = 32; // 32 bytes (0x20 hex) per chunk
        SIZE_T bytesToRead = count * stride;
        unsigned char* buffer = new unsigned char[bytesToRead]();
        SIZE_T bytesRead = 0;

        std::cout << "[*] Reading " << count << " float values (" << stride << " bytes apart) from 0x" << std::hex << address << std::dec << "...\n";
        
        if (!ReadMemoryRange(hProcess, address, address + bytesToRead, buffer, bytesToRead, &bytesRead)) {
            std::cerr << "[-] Failed to read memory for floating-point conversion.\n";
            delete[] buffer;
            return false;
        }

        std::ostringstream oss;
        oss << "[+] 32-bit Float Interpretations (Base Address: 0x" << std::hex << address << std::dec << "):\n";
        oss << "--------------------------------------------------\n";
        oss << std::left << std::setw(18) << "Address" 
            << " | " << std::setw(15) << "Float (32-bit)" << "\n";
        oss << "--------------------------------------------------\n";

        for (int i = 0; i < count; i++) {
            // Ensure strict additive stride without any shifting or scaling
            uintptr_t currentAddr = address + (i * stride);
            size_t offset = i * stride;

            if (offset + sizeof(float) <= bytesRead) {
                float fVal = *reinterpret_cast<float*>(buffer + offset);

                oss << "  0x" << std::hex << currentAddr << std::dec << " | " << std::setw(15) << std::fixed << std::setprecision(4) << fVal << "\n";
            }
        }
        oss << "--------------------------------------------------\n";

        //\ MUTING std::cout << oss.str() << "\n";

        std::string targetFile = outFilename;
        if (targetFile.empty()) {
            std::ostringstream nameBuilder;
            nameBuilder << "dump/floats_0x" << std::hex << address << ".txt";
            targetFile = nameBuilder.str();
        } else {
            targetFile = "dump/" + targetFile;
        }

        std::filesystem::create_directories("dump");

        std::ofstream outFile(targetFile, std::ios::out);
        if (outFile.is_open()) {
            outFile << oss.str();
            outFile.close();
            std::cout << "[+] Successfully saved float dump to " << targetFile << "\n\n";
        } else {
            std::cerr << "[-] Warning: Failed to write dump file to '" << targetFile << "'.\n\n";
        }

        delete[] buffer;
        return true;
    } //\ ReadMemoryRangeFloats

    bool PrintProcessMemoryMap(HANDLE hProcess, const std::string& outFilename) {
        if (!hProcess || hProcess == INVALID_HANDLE_VALUE) {
            std::cerr << "[-] Invalid process handle passed to PrintProcessMemoryMap.\n";
            return false;
        }

        // Resolve NtQueryVirtualMemory dynamically from ntdll.dll
        HMODULE hNtdll = GetNtdllHandle();
        auto NtQueryVirtualMemory = reinterpret_cast<pfnNtQueryVirtualMemory>(
            FindExport(hNtdll, "NtQueryVirtualMemory")
        );

        if (!NtQueryVirtualMemory) {
            std::cerr << "[-] Failed to resolve NtQueryVirtualMemory from ntdll.dll.\n";
            return false;
        }

        uintptr_t currentAddress = 0;
        MEMORY_BASIC_INFORMATION mbi;

        // Use string stream to capture the entire table output for both console and file writing
        std::ostringstream oss;
        oss << "\n[+] Generating Memory Map via NtQueryVirtualMemory...\n";
        oss << "------------------------------------------------------------------------------------\n";
        oss << std::left << std::setw(18) << "Base Address" 
                << " | " << std::setw(14) << "Region Size" 
                << " | " << std::setw(12) << "State" 
                << " | " << std::setw(12) << "Protection" 
                << " | " << std::setw(10) << "Type" << "\n";
        oss << "------------------------------------------------------------------------------------\n";

        // Traverse the 64-bit user-space address space
        while (true) {
            SIZE_T returnLength = 0;
            NTSTATUS status = NtQueryVirtualMemory(
                hProcess,
                reinterpret_cast<PVOID>(currentAddress),
                0, // MemoryBasicInformation
                &mbi,
                sizeof(mbi),
                &returnLength
            );

            if (status != STATUS_SUCCESS) {
                break; // Reached end of address space or failed query
            }

            // Filter for committed memory regions (active allocations)
            if (mbi.State == MEM_COMMIT) {
                std::string stateStr = "Commit";
                std::string protStr = "";
                std::string typeStr = "";

                // Decode protection flags (strip modifiers like PAGE_GUARD)
                DWORD prot = mbi.Protect & 0xFF; 
                if (prot == PAGE_READONLY) protStr = "READONLY";
                else if (prot == PAGE_READWRITE) protStr = "READWRITE";
                else if (prot == PAGE_EXECUTE_READ) protStr = "EXEC_READ";
                else if (prot == PAGE_EXECUTE_READWRITE) protStr = "EXEC_RW";
                else if (prot == PAGE_EXECUTE) protStr = "EXECUTE";
                else protStr = "PROTECT_0x" + std::to_string(prot);

                // Decode allocation type
                if (mbi.Type == MEM_PRIVATE) typeStr = "Private";
                else if (mbi.Type == MEM_IMAGE) typeStr = "Image";
                else if (mbi.Type == MEM_MAPPED) typeStr = "Mapped";
                else typeStr = "Unknown";

                oss << "  0x" << std::hex << std::setw(14) << std::setfill('0') << reinterpret_cast<uintptr_t>(mbi.BaseAddress) << std::dec
                    << " | " << std::setw(10) << (mbi.RegionSize / 1024) << " KB"
                    << " | " << std::setw(12) << stateStr
                    << " | " << std::setw(12) << protStr
                    << " | " << std::setw(10) << typeStr << "\n";
            }

            // Calculate next region address safely to prevent overflow
            uintptr_t nextAddress = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
            if (nextAddress <= currentAddress) {
                break; 
            }
            currentAddress = nextAddress;

            // Stop at user-space / kernel-space boundary on x64 Windows
            if (currentAddress >= 0x00007FFFFFFFFFFF) {
                break;
            }
        }

        oss << "------------------------------------------------------------------------------------\n";
        oss << "[+] Memory map generation completed.\n\n";

        // Print to console standard output
        //\ MUTING std::cout << oss.str();

        // Determine target file path (auto-generate name if empty)
        std::string targetFile = outFilename;
        if (targetFile.empty()) {
            targetFile = "dump/memory_map.txt";
        } else {
            targetFile = "dump/" + targetFile;
        }

        // Ensure dump directory exists and save to file
        std::filesystem::create_directories("dump");

        std::ofstream outFile(targetFile, std::ios::out);
        if (outFile.is_open()) {
            outFile << oss.str();
            outFile.close();
            std::cout << "[+] Successfully saved memory map to " << targetFile << "\n\n";
        } else {
            std::cerr << "[-] Warning: Failed to write memory map file to '" << targetFile << "'.\n\n";
        }

        return true;
    } //\ PrintProcessMemoryMap



    void FloatMonitorWorker(HANDLE hProcess, DWORD processId, std::string ptyTarget, uintptr_t startAddress, uintptr_t endAddress, int intervalMs, SIZE_T stride) {
        std::string ptyPath = ptyTarget;
        if (ptyPath.find("/dev/") != 0) {
            ptyPath = "/dev/pty" + ptyTarget;
        }

        std::string shellCmd = "sh -c \"cat > " + ptyPath + "\"";
        FILE* ptyOut = _popen(shellCmd.c_str(), "wb");
        if (!ptyOut) {
            std::cerr << "[-] Failed to open shell stream to '" << ptyPath << "'.\n";
            g_isFloatMonitoring = false;
            return;
        }

        SIZE_T totalBytes = endAddress - startAddress;
        int count = static_cast<int>(totalBytes / stride);
        if (count <= 0) count = 1;

        // Dynamically choose 1, 2, or 3 side-by-side columns based on item count
        int numCols = 1;
        if (count > 60) {
            numCols = 3;
        } else if (count > 25) {
            numCols = 2;
        }

        int numRows = (count + numCols - 1) / numCols;

        std::cout << "\n[+] Float Monitor streaming (" << numCols << "-col layout) to '" << ptyPath 
                  << "' (0x" << std::hex << startAddress << " -> 0x" << endAddress << std::dec << ").\n" << std::flush;

        while (g_isFloatMonitoring) {
            std::vector<unsigned char> buffer(totalBytes, 0);
            SIZE_T bytesRead = 0;

            MEMORY_BASIC_INFORMATION mbi;
            bool pageValid = false;
            if (VirtualQueryEx(hProcess, (LPCVOID)startAddress, &mbi, sizeof(mbi)) == sizeof(mbi)) {
                if (mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
                    pageValid = true;
                }
            }

            bool readOk = pageValid && ReadProcessMemory(hProcess, (LPCVOID)startAddress, buffer.data(), totalBytes, &bytesRead);

            // Helper lambda to format a single cell cleanly to a fixed width (29 chars)
            auto formatCell = [&](int idx) -> std::string {
                if (idx >= count) {
                    return std::string(29, ' ');
                }

                uintptr_t currentAddr = startAddress + (idx * stride);
                size_t offset = idx * stride;

                std::ostringstream cell;
                cell << "0x" << std::hex << std::setw(12) << std::setfill('0') << currentAddr
                     << std::dec << std::setfill(' ') << " | ";

                if (readOk && offset + sizeof(float) <= bytesRead) {
                    float fVal = *reinterpret_cast<float*>(buffer.data() + offset);
                    cell << std::setw(13) << std::fixed << std::setprecision(4) << fVal;
                } else {
                    cell << std::setw(13) << "--------";
                }
                return cell.str();
            };

            std::string divider(numCols * 33 - 4, '-');

            std::ostringstream oss;
            oss << "\033[2J\033[H";
            oss << "[+] Float Monitor -> " << ptyPath << " (PID: " << processId 
                << " | 0x" << std::hex << startAddress << " - 0x" << endAddress << std::dec 
                << " | Items: " << count << " | Cols: " << numCols << ")\n";
            oss << divider << "\n";

            // Header row
            for (int c = 0; c < numCols; ++c) {
                oss << std::left << std::setw(14) << "Address"
                    << " | " << std::setw(13) << "Float";
                if (c < numCols - 1) oss << " || ";
            }
            oss << "\n" << divider << "\n";

            // Render rows in column-major order
            for (int r = 0; r < numRows; ++r) {
                for (int c = 0; c < numCols; ++c) {
                    int idx = c * numRows + r;
                    oss << formatCell(idx);
                    if (c < numCols - 1) {
                        oss << " || ";
                    }
                }
                oss << "\n";
            }
            oss << divider << "\n";

            std::string outStr = oss.str();
            if (fwrite(outStr.data(), 1, outStr.size(), ptyOut) == 0 || fflush(ptyOut) != 0) {
                std::cerr << "\n[-] Lost connection to '" << ptyPath << "' (terminal closed).\n";
                break;
            }

            Sleep(intervalMs);
        }

        _pclose(ptyOut);
        g_isFloatMonitoring = false;
        std::cout << "\n[+] Float monitor on '" << ptyPath << "' stopped.\n" << std::flush;
    } //\ FloatMonitorWorker

    DWORD WINAPI FloatMonitorThreadProc(LPVOID lpParam) {
        std::unique_ptr<FloatMonitorParams> params(static_cast<FloatMonitorParams*>(lpParam));
        FloatMonitorWorker(
            params->hProcess,
            params->processId,
            params->ptyTarget,
            params->startAddress,
            params->endAddress,
            params->intervalMs,
            params->stride
        );
        return 0;
    } //\ FloatMonitorThreadProc

    bool StartFloatMonitor(HANDLE hProcess, DWORD processId, const std::string& ptyTarget, uintptr_t startAddress, uintptr_t endAddress, int intervalMs, SIZE_T stride) {
        if (g_isFloatMonitoring) {
            std::cout << "[-] Float monitor is already running. Type 'stopfloats' first.\n";
            return false;
        }

        if (stride == 0) {
            stride = sizeof(float);
        }

        // Clean up any finished handle from a previous run
        if (g_hFloatMonitorThread != NULL) {
            CloseHandle(g_hFloatMonitorThread);
            g_hFloatMonitorThread = NULL;
        }

        auto params = std::make_unique<FloatMonitorParams>(FloatMonitorParams{
            hProcess,
            processId,
            ptyTarget,
            startAddress,
            endAddress,
            intervalMs,
            stride
        });

        g_isFloatMonitoring = true;
        g_hFloatMonitorThread = CreateThread(nullptr, 0, FloatMonitorThreadProc, params.get(), 0, nullptr);

        if (g_hFloatMonitorThread == NULL) {
            g_isFloatMonitoring = false;
            std::cerr << "[-] Failed to start float monitor thread. Error: " << GetLastError() << "\n";
            return false;
        }

        // Thread now owns the params pointer
        params.release();
        return true;
    } //\ StartFloatMonitor

    void StopFloatMonitor() {
        if (!g_isFloatMonitoring) {
            std::cout << "[-] No active float monitor running.\n";
            return;
        }

        g_isFloatMonitoring = false;

        if (g_hFloatMonitorThread != NULL) {
            WaitForSingleObject(g_hFloatMonitorThread, 2000);
            CloseHandle(g_hFloatMonitorThread);
            g_hFloatMonitorThread = NULL;
        }

        std::cout << "\n[+] Float monitor successfully stopped.\n";
    } //\ StopFloatMonitor

    struct FloatWorkerParams {
        HANDLE hProcess;
        DWORD processId;
        std::string ptyTarget;
        uintptr_t startAddress;
        uintptr_t endAddress;
        int intervalMs;
        SIZE_T stride;
    }; //\ FloatWorkerParams

    void FloatFilterWorker(HANDLE hProcess, DWORD processId, std::string ptyTarget, uintptr_t startAddress, uintptr_t endAddress, int intervalMs, SIZE_T stride) {
        std::string ptyPath = ptyTarget;
        if (ptyPath.find("/dev/") != 0) {
            ptyPath = "/dev/pty" + ptyTarget;
        }

        std::string shellCmd = "sh -c \"cat > " + ptyPath + "\"";
        FILE* ptyOut = _popen(shellCmd.c_str(), "wb");
        if (!ptyOut) {
            std::cerr << "[-] Failed to open shell stream to '" << ptyPath << "'.\n";
            g_isFloatFiltering = false;
            return;
        }

        ResolverConfig cfg;
        cfg.minStepDelta      = 0.001f;
        cfg.maxStepDelta      = 250.0f;
        cfg.maxRadius         = 5000.0f;
        cfg.maxStaticTicks    = 20;
        cfg.maxHistorySamples = 0;

        Resolver resolver;
        resolver.Start(startAddress, endAddress, stride, cfg);

        SIZE_T totalBytes = endAddress - startAddress;
        int zeroCount = 0; // Tracks consecutive ticks with 0 surviving candidates

        std::cout << "\n[+] Float Filter streaming directly to '" << ptyPath 
                  << "' (0x" << std::hex << startAddress << " -> 0x" << endAddress << std::dec << ").\n" << std::flush;

        while (g_isFloatFiltering) {
            std::vector<unsigned char> buffer(totalBytes, 0);
            SIZE_T bytesRead = 0;

            MEMORY_BASIC_INFORMATION mbi;
            bool pageValid = false;
            if (VirtualQueryEx(hProcess, (LPCVOID)startAddress, &mbi, sizeof(mbi)) == sizeof(mbi)) {
                if (mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
                    pageValid = true;
                }
            }

            if (pageValid && ReadProcessMemory(hProcess, (LPCVOID)startAddress, buffer.data(), totalBytes, &bytesRead)) {
                resolver.PushSample(startAddress, buffer, bytesRead);
            }

            auto survivors = resolver.GetSurvivingCandidates();
            int count = static_cast<int>(survivors.size());

            // Auto-rescan / reset resolver if 0 entries persist for 30 ticks (~10-50 range)
            if (count == 0) {
                zeroCount++;
                if (zeroCount >= 10) {
                    resolver.Stop();
                    resolver.Start(startAddress, endAddress, stride, cfg);
                    zeroCount = 0;
                }
            } else {
                zeroCount = 0; // Reset counter whenever survivors are active
            }

            // Dynamically adjust columns (1, 2, or 3) as candidates get pruned over time
            int numCols = 1;
            if (count > 60) {
                numCols = 3;
            } else if (count > 25) {
                numCols = 2;
            }

            int numRows = (count > 0) ? ((count + numCols - 1) / numCols) : 0;

            // Each cell is exactly 56 chars wide:
            // "0x01ff3002a6d0 |      104.2500 |     12.5000 |   45.0000"
            const int kCellWidth = 56;
            auto formatCell = [&](int idx) -> std::string {
                if (idx >= count) {
                    return std::string(kCellWidth, ' ');
                }

                const auto& item = survivors[idx];
                float deltaOrigin = std::fabs(item.lastValue - item.initialValue);

                std::ostringstream cell;
                cell << "0x" << std::hex << std::setw(12) << std::setfill('0') << item.address
                     << std::dec << std::setfill(' ') << " | "
                     << std::setw(11) << std::fixed << std::setprecision(4) << item.lastValue << " | "
                     << std::setw(11) << std::fixed << std::setprecision(4) << deltaOrigin << " | "
                     << std::setw(11) << std::fixed << std::setprecision(4) << item.totalDistance;
                return cell.str();
            };

            std::string divider(numCols * (kCellWidth + 4) - 4, '-');

            std::ostringstream oss;
            oss << "\033[2J\033[H";
            oss << "[+] Float Filter -> " << ptyPath << " (PID: " << processId 
                << " | Surviving: " << count 
                << " | Ticks: " << resolver.GetTotalProcessedSamples()
                << " | Cols: " << numCols << ")\n";
            oss << divider << "\n";

            // Header row
            for (int c = 0; c < numCols; ++c) {
                oss << std::left << std::setw(14) << "Address"
                    << " | " << std::setw(11) << "Current"
                    << " | " << std::setw(11) << "DeltaOrigin"
                    << " | " << std::setw(11) << "PathDist";
                if (c < numCols - 1) oss << " || ";
            }
            oss << "\n" << divider << "\n";

            if (count == 0) {
                oss << "  (No active candidates remaining - auto-rescan pending [" << zeroCount << "/30])\n";
            } else {
                // Render rows in column-major order
                for (int r = 0; r < numRows; ++r) {
                    for (int c = 0; c < numCols; ++c) {
                        int idx = c * numRows + r;
                        oss << formatCell(idx);
                        if (c < numCols - 1) {
                            oss << " || ";
                        }
                    }
                    oss << "\n";
                }
            }
            oss << divider << "\n";

            std::string outStr = oss.str();
            if (fwrite(outStr.data(), 1, outStr.size(), ptyOut) == 0 || fflush(ptyOut) != 0) {
                std::cerr << "\n[-] Lost connection to '" << ptyPath << "' (terminal closed).\n";
                break;
            }

            Sleep(intervalMs);
        }

        resolver.Stop();
        _pclose(ptyOut);
        g_isFloatFiltering = false;
        std::cout << "\n[+] Float filter on '" << ptyPath << "' stopped.\n" << std::flush;
    } //\ FloatFilterWorker

    DWORD WINAPI FloatFilterThreadProc(LPVOID lpParam) {
        FloatWorkerParams* params = static_cast<FloatWorkerParams*>(lpParam);
        if (params) {
            FloatFilterWorker(
                params->hProcess,
                params->processId,
                params->ptyTarget,
                params->startAddress,
                params->endAddress,
                params->intervalMs,
                params->stride
            );
            delete params;
        }
        return 0;
    } //\ FloatFilterThreadProc

    bool StartFloatFilter(HANDLE hProcess, DWORD processId, const std::string& ptyTarget, uintptr_t startAddress, uintptr_t endAddress, int intervalMs, SIZE_T stride) {
        if (g_isFloatFiltering) {
            std::cout << "[-] Float filter is already running. Type 'stopfilter' first.\n";
            return false;
        }

        if (stride == 0) stride = sizeof(float);
        auto* params = new FloatWorkerParams{hProcess, processId, ptyTarget, startAddress, endAddress, intervalMs, stride};

        g_isFloatFiltering = true;
        g_hFloatFilterThread = CreateThread(nullptr, 0, FloatFilterThreadProc, params, 0, nullptr);
        if (!g_hFloatFilterThread) {
            g_isFloatFiltering = false;
            delete params;
            std::cerr << "[-] Failed to spawn FloatFilter thread. Error: " << GetLastError() << "\n";
            return false;
        }
        return true;
    } //\ StartFloatFilter

    void StopFloatFilter() {
        if (!g_isFloatFiltering) {
            std::cout << "[-] No active float filter running.\n";
            return;
        }

        g_isFloatFiltering = false;
        if (g_hFloatFilterThread) {
            WaitForSingleObject(g_hFloatFilterThread, 2000);
            CloseHandle(g_hFloatFilterThread);
            g_hFloatFilterThread = NULL;
        }
    } //\ StopFloatFilter
    
    struct FloatScanMatch {
        uintptr_t address;
        float value;
    }; //\ FloatScanMatch

    struct FloatScanParams {
        HANDLE hProcess;
        DWORD processId;
        float minVal;
        float maxVal;
        std::string outFile;
        SIZE_T stride;
    };

    std::atomic<bool> g_isFloatScanning{false};
    HANDLE g_hFloatScanThread = NULL;

    void JoinRefilterThreadIfNeeded() {
        if (g_refilterThread.joinable()) {
            g_refilterThread.join();
        }
    }

    void FloatScanWorker(HANDLE hProcess, DWORD processId, float minVal, float maxVal, std::string outFile, SIZE_T stride) {
        const uintptr_t kMinUserAddr = 0x000000000000ULL;
        const uintptr_t kMaxUserAddr = 0x7FFFFFFFFFFFULL;

        if (stride == 0) stride = sizeof(float);
        if (minVal > maxVal) std::swap(minVal, maxVal);

        std::cout << "\n[*] Starting 3-Pass Float Scan on PID " << processId
                  << " for range [" << minVal << ", " << maxVal << "] (1-second delay between passes)...\n" << std::flush;

        struct ScanCandidate {
            uintptr_t address;
            float firstVal;
            float lastVal;
            bool changed;
        };

        std::vector<ScanCandidate> candidates;
        candidates.reserve(8192);

        // =====================================================================
        // PASS 1: Full user-space memory scan
        // =====================================================================
        std::cout << "[*] Pass 1/3: Scanning full virtual address space [0x0 -> 0x7FFFFFFFFFFF]...\n" << std::flush;

        uintptr_t currentAddr = kMinUserAddr;
        MEMORY_BASIC_INFORMATION mbi{};
        SIZE_T regionsScanned = 0;
        SIZE_T bytesScanned = 0;

        const SIZE_T kMaxChunkSize = 4 * 1024 * 1024; // 4 MB chunks
        std::vector<unsigned char> buffer(kMaxChunkSize);

        while (g_isFloatScanning && currentAddr < kMaxUserAddr) {
            if (VirtualQueryEx(hProcess, reinterpret_cast<LPCVOID>(currentAddr), &mbi, sizeof(mbi)) != sizeof(mbi)) {
                break;
            }

            uintptr_t regionBase = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
            SIZE_T regionSize = mbi.RegionSize;
            uintptr_t regionEnd = regionBase + regionSize;

            if (regionEnd <= regionBase || regionEnd > kMaxUserAddr) {
                regionEnd = kMaxUserAddr;
            }

            bool isReadable = (mbi.State == MEM_COMMIT) &&
                              !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) &&
                              (mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                                              PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY));

            if (isReadable && regionEnd > regionBase) {
                regionsScanned++;
                uintptr_t chunkAddr = regionBase;

                while (g_isFloatScanning && chunkAddr < regionEnd) {
                    SIZE_T toRead = static_cast<SIZE_T>(regionEnd - chunkAddr);
                    if (toRead > kMaxChunkSize) toRead = kMaxChunkSize;

                    SIZE_T bytesRead = 0;
                    if (ReadProcessMemory(hProcess, reinterpret_cast<LPCVOID>(chunkAddr), buffer.data(), toRead, &bytesRead) && bytesRead >= sizeof(float)) {
                        bytesScanned += bytesRead;

                        for (SIZE_T offset = 0; offset + sizeof(float) <= bytesRead; offset += stride) {
                            float val = *reinterpret_cast<const float*>(buffer.data() + offset);
                            if (std::isfinite(val) && val >= minVal && val <= maxVal) {
                                candidates.push_back(ScanCandidate{ chunkAddr + offset, val, val, false });
                            }
                        }
                    }
                    chunkAddr += toRead;
                }
            }

            if (regionEnd >= kMaxUserAddr) break;
            currentAddr = regionEnd;
        }

        if (!g_isFloatScanning) {
            std::cout << "[-] Scan aborted during Pass 1.\n";
            return;
        }

        std::cout << "[+] Pass 1 complete: Found " << candidates.size() << " initial candidates.\n" << std::flush;

        // =====================================================================
        // PASS 2: First targeted re-read (1 second delay)
        // =====================================================================
        if (!candidates.empty() && g_isFloatScanning) {
            std::cout << "[*] Pass 2/3: Waiting 1 second before re-evaluating candidates...\n" << std::flush;
            Sleep(1000); // 1 full second

            for (auto& c : candidates) {
                if (!g_isFloatScanning) break;
                float val = 0.0f;
                SIZE_T bytesRead = 0;
                if (ReadProcessMemory(hProcess, reinterpret_cast<LPCVOID>(c.address), &val, sizeof(float), &bytesRead) && bytesRead == sizeof(float)) {
                    if (std::isfinite(val)) {
                        if (val != c.lastVal) {
                            c.changed = true;
                        }
                        c.lastVal = val;
                    } else {
                        c.lastVal = NAN;
                    }
                } else {
                    c.lastVal = NAN;
                }
            }
        }

        // =====================================================================
        // PASS 3: Final validation re-read (1 second delay)
        // =====================================================================
        if (!candidates.empty() && g_isFloatScanning) {
            std::cout << "[*] Pass 3/3: Waiting 1 second for final validation pass...\n" << std::flush;
            Sleep(1000); // 1 full second

            for (auto& c : candidates) {
                if (!g_isFloatScanning) break;
                float val = 0.0f;
                SIZE_T bytesRead = 0;
                if (ReadProcessMemory(hProcess, reinterpret_cast<LPCVOID>(c.address), &val, sizeof(float), &bytesRead) && bytesRead == sizeof(float)) {
                    if (std::isfinite(val)) {
                        if (val != c.lastVal) {
                            c.changed = true;
                        }
                        c.lastVal = val;
                    } else {
                        c.lastVal = NAN;
                    }
                } else {
                    c.lastVal = NAN;
                }
            }
        }

        if (!g_isFloatScanning) {
            std::cout << "[-] Scan aborted.\n";
            return;
        }

        // Filter out everything that didn't mutate across the 3 passes
        std::vector<FloatScanMatch> finalMatches;
        finalMatches.reserve(candidates.size());

        for (const auto& c : candidates) {
            if (!std::isfinite(c.lastVal)) continue;

            if (c.changed || c.lastVal != c.firstVal) {
                finalMatches.push_back(FloatScanMatch{ c.address, c.lastVal });
            }
        }

        std::cout << "\n[+] 3-Pass Scan complete! Scanned " << regionsScanned << " regions ("
                  << (bytesScanned / (1024 * 1024)) << " MB). Dynamic matches retained: " 
                  << finalMatches.size() << " (discarded " << (candidates.size() - finalMatches.size()) << " static values).\n";

        // =====================================================================
        // Export Results to dump/ (Dynamic 1 to 4 Column Layout)
        // =====================================================================
        CreateDirectoryA("dump", nullptr);

        std::string targetFile = outFile.empty()
            ? ("scan_" + std::to_string(processId) + ".txt")
            : outFile;

        if (targetFile.find("dump/") != 0 && targetFile.find("dump\\") != 0) {
            targetFile = "dump/" + targetFile;
        }

        std::ofstream ofs(targetFile, std::ios::out | std::ios::trunc);
        if (ofs.is_open()) {
            int count = static_cast<int>(finalMatches.size());

            // Dynamically choose 1 to 4 columns based on match count
            int numCols = 1;
            if (count > 120) {
                numCols = 4;
            } else if (count > 60) {
                numCols = 3;
            } else if (count > 30) {
                numCols = 2;
            }

            int numRows = (count > 0) ? ((count + numCols - 1) / numCols) : 0;

            // Cell width: "0x01ff3002a6d0 |   104.250000" -> 14 + 3 + 13 = 30 chars
            const int kCellWidth = 30;
            auto formatCell = [&](int idx) -> std::string {
                if (idx >= count) {
                    return std::string(kCellWidth, ' ');
                }
                const auto& m = finalMatches[idx];
                std::ostringstream cell;
                cell << "0x" << std::hex << std::setw(12) << std::setfill('0') << m.address
                     << std::dec << std::setfill(' ') << " | "
                     << std::setw(13) << std::fixed << std::setprecision(6) << m.value;
                return cell.str();
            };

            std::string divider(numCols * (kCellWidth + 4) - 4, '-');

            ofs << "[+] 3-Pass Float Scan Results (PID: " << processId 
                << " | Range: [" << minVal << ", " << maxVal << "]"
                << " | Dynamic Matches: " << count
                << " | Cols: " << numCols << ")\n";
            ofs << divider << "\n";

            if (count == 0) {
                ofs << "  (No dynamic matches found)\n";
            } else {
                // Header row
                for (int c = 0; c < numCols; ++c) {
                    ofs << std::left << std::setw(14) << "Address"
                        << " | " << std::setw(13) << "Float";
                    if (c < numCols - 1) ofs << " || ";
                }
                ofs << "\n" << divider << "\n";

                // Column-major layout (top-to-bottom per column)
                for (int r = 0; r < numRows; ++r) {
                    for (int c = 0; c < numCols; ++c) {
                        int idx = c * numRows + r;
                        ofs << formatCell(idx);
                        if (c < numCols - 1) {
                            ofs << " || ";
                        }
                    }
                    ofs << "\n";
                }
            }
            ofs << divider << "\n";
            ofs.close();

            std::cout << "[+] Saved all " << finalMatches.size() << " dynamic results (" << numCols << "-col layout) to '" << targetFile << "'.\n";
        } else {
            std::cerr << "[-] Failed to open output file '" << targetFile << "'.\n";
        }

        std::cout << std::flush;
        g_isFloatScanning = false;
    } //\ FloatScanWorker

    DWORD WINAPI FloatScanThreadProc(LPVOID lpParam) {
        FloatScanParams* params = static_cast<FloatScanParams*>(lpParam);
        if (params) {
            FloatScanWorker(
                params->hProcess,
                params->processId,
                params->minVal,
                params->maxVal,
                params->outFile,
                params->stride
            );
            delete params;
        }
        return 0;
    } //\ FloatScanThreadProc

    bool StartFloatScan(HANDLE hProcess, DWORD processId, float minVal, float maxVal, const std::string& outFile, SIZE_T stride) {
        if (g_isFloatScanning) {
            std::cout << "[-] A float scan is already running. Type 'stopscan' to abort it.\n";
            return false;
        }

        if (stride == 0) stride = sizeof(float);
        auto* params = new FloatScanParams{hProcess, processId, minVal, maxVal, outFile, stride};

        g_isFloatScanning = true;
        g_hFloatScanThread = CreateThread(nullptr, 0, FloatScanThreadProc, params, 0, nullptr);
        if (!g_hFloatScanThread) {
            g_isFloatScanning = false;
            delete params;
            std::cerr << "[-] Failed to spawn FloatScan thread. Error: " << GetLastError() << "\n";
            return false;
        }

        // Detach handle lifecycle since scan self-terminates upon completion
        CloseHandle(g_hFloatScanThread);
        g_hFloatScanThread = NULL;
        return true;
    } //\ StartFloatScan

    void StopFloatScan() {
        if (!g_isFloatScanning) {
            std::cout << "[-] No active float scan running.\n";
            return;
        }
        g_isFloatScanning = false;
        std::cout << "[*] Aborting active float scan...\n";
    } //\ StopFloatScan

    bool IsReadableFloatPage(const MEMORY_BASIC_INFORMATION& mbi) {
        if (mbi.State != MEM_COMMIT) return false;
        if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
        DWORD prot = mbi.Protect & 0xFF;
        return (prot == PAGE_READONLY ||
                prot == PAGE_READWRITE ||
                prot == PAGE_WRITECOPY ||
                prot == PAGE_EXECUTE_READ ||
                prot == PAGE_EXECUTE_READWRITE ||
                prot == PAGE_EXECUTE_WRITECOPY);
    }

    bool IsValidPlausibleFloat(float v) {
        if (!std::isfinite(v)) return false;
        float av = std::fabs(v);
        // Filter out tiny denormals/noise and extreme garbage floats; adjust bounds as needed
        if (v != 0.0f && (av < 1e-6f || av > 1e7f)) return false;
        return true;
    } //\ IsValidPlausibleFloat

    std::unordered_map<uintptr_t, float> SnapshotProcessFloats(HANDLE hProcess, SIZE_T stride) {
        std::unordered_map<uintptr_t, float> snap;
        if (stride < sizeof(float)) stride = sizeof(float);

        SYSTEM_INFO sysInfo{};
        GetSystemInfo(&sysInfo);

        uintptr_t addr = reinterpret_cast<uintptr_t>(sysInfo.lpMinimumApplicationAddress);
        uintptr_t maxAddr = reinterpret_cast<uintptr_t>(sysInfo.lpMaximumApplicationAddress);

        std::vector<unsigned char> buf;

        while (addr < maxAddr) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (VirtualQueryEx(hProcess, reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi)) != sizeof(mbi)) {
                addr += sysInfo.dwPageSize ? sysInfo.dwPageSize : 0x1000;
                continue;
            }

            uintptr_t regionStart = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
            uintptr_t regionSize = mbi.RegionSize;
            uintptr_t regionEnd = (regionSize > maxAddr - regionStart) ? maxAddr : (regionStart + regionSize);

            if (IsReadableFloatPage(mbi) && regionEnd > regionStart + sizeof(float)) {
                SIZE_T toRead = static_cast<SIZE_T>(regionEnd - regionStart);
                if (buf.size() < toRead) {
                    buf.resize(toRead);
                }

                SIZE_T bytesRead = 0;
                if (ReadProcessMemory(hProcess, reinterpret_cast<LPCVOID>(regionStart), buf.data(), toRead, &bytesRead) &&
                    bytesRead >= sizeof(float)) {

                    for (SIZE_T off = 0; off + sizeof(float) <= bytesRead; off += stride) {
                        float val = 0.0f;
                        std::memcpy(&val, buf.data() + off, sizeof(float));
                        if (IsValidPlausibleFloat(val)) {
                            snap[regionStart + off] = val;
                        }
                    }
                }
            }

            if (regionEnd <= addr) break;
            addr = regionEnd;
        }

        return snap;
    } //\ SnapshotProcessFloats

    bool IsFilterAllRunning() {
        return g_isFilterAllRunning.load();
    } //\ FilterAllRunning

    void StopFilterAll() {
        g_isFilterAllRunning.store(false);
        JoinFilterAllThreadIfNeeded();
    } //\ StopFilterAll

    void SetFloatFiltering(bool active) {
        g_isFloatFiltering = active;
    } //\ SetFloatFiltering

    bool IsFloatFiltering() {
        return g_isFloatFiltering;
    } //\ IsFloatFiltering

    bool StartFilterAll(HANDLE hProcess, DWORD processId, const std::string& ptyTarget, int intervalMs, SIZE_T stride) {
        if (!hProcess || hProcess == INVALID_HANDLE_VALUE) {
            return false;
        }

        if (g_isFilterAllRunning.load()) {
            return false;
        }

        // Reclaim any finished prior thread before launching a new one
        JoinFilterAllThreadIfNeeded();

        g_isFilterAllRunning.store(true);
        try {
            g_filterAllThread = std::thread(FilterAllWorker, hProcess, processId, ptyTarget, intervalMs, stride);
        } catch (...) {
            g_isFilterAllRunning.store(false);
            return false;
        }

        return true;
    }//\ StartFilterAll

    void FilterAllWorker(HANDLE hProcess, DWORD processId, std::string ptyTarget, int intervalMs, SIZE_T stride) {
        if (intervalMs <= 0) intervalMs = 200;
        if (stride < sizeof(float)) stride = sizeof(float);

        std::string ptyPath = ptyTarget;
        if (ptyPath.find("/dev/") != 0) {
            ptyPath = "/dev/pty" + ptyTarget;
        }

        std::string shellCmd = "sh -c \"cat > " + ptyPath + "\"";
        FILE* ptyOut = _popen(shellCmd.c_str(), "wb");
        if (!ptyOut) {
            std::cerr << "[-] Failed to open shell stream to '" << ptyPath << "'.\n";
            g_isFilterAllRunning.store(false);
            return;
        }

        using Clock = std::chrono::steady_clock;
        const FloatHeuristicParams heuristic{};
        const float activeMaxRange = GetFilterAllMaxFloatRange();
        const size_t kBatchSize = 50;
        const auto kBatchDuration = std::chrono::seconds(60);
        const int kSeedDelayMs = 100;
        const float kMaxHumanSpeedMps = 12.0f;

        struct LinearMotionState {
            float prevSignedDelta = 0.0f;
            float prevAbsDelta = 0.0f;
            int linearStreak = 0;
            int reversals = 0;
        };
        std::unordered_map<uintptr_t, LinearMotionState> motionState;

        std::vector<std::vector<LiveFloatEntry>> batches;
        size_t totalCandidates = 0;
        int tickCount = 0;

        std::cout << "\n[+] Two-pass full-memory scan -> '" << ptyPath
                  << "' (batchSize=" << kBatchSize
                  << ", activeWindow=60s"
                  << ", maxDist=" << heuristic.maxDistance << "m"
                  << ", maxHumanSpeed=" << kMaxHumanSpeedMps << "m/s"
                  << ", interval=" << intervalMs << "ms"
                  << ", stride=" << stride << ")...\n" << std::flush;

        if (g_isFilterAllRunning.load()) {
            auto t1 = Clock::now();
            auto snap1 = SnapshotProcessFloats(hProcess, stride);

            int slept = 0;
            while (g_isFilterAllRunning.load() && slept < kSeedDelayMs) {
                int chunk = (kSeedDelayMs - slept < 25) ? (kSeedDelayMs - slept) : 25;
                Sleep(chunk);
                slept += chunk;
            }

            auto t2 = Clock::now();
            auto snap2 = g_isFilterAllRunning.load() ? SnapshotProcessFloats(hProcess, stride) : std::unordered_map<uintptr_t, float>{};

            float dt = std::chrono::duration<float>(t2 - t1).count();
            if (dt <= 0.001f) {
                dt = static_cast<float>(kSeedDelayMs) / 1000.0f;
            }

            std::vector<LiveFloatEntry> currentBatch;
            currentBatch.reserve(kBatchSize);

            for (const auto& kv2 : snap2) {
                if (!g_isFilterAllRunning.load()) break;

                uintptr_t addr = kv2.first;
                float v2 = kv2.second;
                if (v2 == 0.0f || !IsValidPlausibleFloat(v2) || std::fabs(v2) > activeMaxRange) {
                    continue;
                }

                auto it1 = snap1.find(addr);
                if (it1 == snap1.end() || !IsValidPlausibleFloat(it1->second)) {
                    continue;
                }

                float v1 = it1->second;
                float signedDelta = v2 - v1;
                float absDelta = std::fabs(signedDelta);
                if (absDelta < heuristic.minChangeThreshold || absDelta > activeMaxRange) {
                    continue;
                }

                float speed = absDelta / dt;
                if (speed > heuristic.maxSpeedMetersPerSec) {
                    continue;
                }

                currentBatch.push_back(LiveFloatEntry{
                    addr,
                    v1,
                    v2,
                    v2,
                    absDelta,
                    1,
                    t2
                });
                motionState[addr] = LinearMotionState{signedDelta, absDelta, 1, 0};
                ++totalCandidates;

                if (currentBatch.size() == kBatchSize) {
                    batches.push_back(std::move(currentBatch));
                    currentBatch.clear();
                    currentBatch.reserve(kBatchSize);
                }
            }

            if (!currentBatch.empty()) {
                batches.push_back(std::move(currentBatch));
            }

            {
                std::lock_guard<std::mutex> lock(g_filterAllBatchMutex);
                g_lastFilterAllSnapshot.clear();
                for (const auto& batch : batches) {
                    for (const auto& entry : batch) {
                        g_lastFilterAllSnapshot[entry.address] = entry.currentValue;
                    }
                }
                g_lastFilterAllStride = stride;
                g_publishedFilterAllBatches = batches;
                g_activeFilterAllBatches = &g_publishedFilterAllBatches;
            }
        }

        std::cout << "[+] Locked onto " << totalCandidates
                  << " active changing float address(es) across " << batches.size()
                  << " batch(es) of up to " << kBatchSize << ".\n" << std::flush;

        if (batches.empty()) {
            {
                std::lock_guard<std::mutex> lock(g_filterAllBatchMutex);
                g_activeFilterAllBatches = nullptr;
                g_publishedFilterAllBatches.clear();
            }
            std::cout << "[-] No changing floats caught during seed scan. Move in target and run 'filterall' or 'refilter'.\n" << std::flush;
            JoinRefilterThreadIfNeeded();
            _pclose(ptyOut);
            g_isFilterAllRunning.store(false);
            return;
        }

        size_t batchIndex = 0;
        auto activeBatchStart = Clock::now();
        bool activeBatchHasData = false;
        bool shouldExit = false;

        while (g_isFilterAllRunning.load() && !shouldExit) {
            auto now = Clock::now();
            std::vector<LiveFloatEntry> activeChanging;
            std::vector<LiveFloatEntry> humanLinearBatch;
            size_t currentBatchSize = 0;
            size_t totalBatchCount = 0;
            size_t remainingTotal = 0;

            {
                std::lock_guard<std::mutex> lock(g_filterAllBatchMutex);

                while (!batches.empty() && batches[batchIndex % batches.size()].empty()) {
                    batches.erase(batches.begin() + static_cast<std::ptrdiff_t>(batchIndex % batches.size()));
                    if (batches.empty()) break;
                    batchIndex %= batches.size();
                    activeBatchHasData = false;
                }

                if (batches.empty()) {
                    std::cout << "\n[-] All tracked float addresses were filtered out. Run 'filterall' or 'refilter'.\n" << std::flush;
                    shouldExit = true;
                } else {
                    batchIndex %= batches.size();

                    if (activeBatchHasData && (now - activeBatchStart >= kBatchDuration)) {
                        batchIndex = (batchIndex + 1) % batches.size();
                        activeBatchHasData = false;

                        while (!batches.empty() && batches[batchIndex].empty()) {
                            batches.erase(batches.begin() + static_cast<std::ptrdiff_t>(batchIndex));
                            if (batches.empty()) break;
                            batchIndex %= batches.size();
                        }

                        if (batches.empty()) {
                            std::cout << "\n[-] All tracked float addresses were filtered out. Run 'filterall' or 'refilter'.\n" << std::flush;
                            shouldExit = true;
                        }
                    }
                }

                if (!shouldExit && g_isFilterAllRunning.load()) {
                    auto& activeBatch = batches[batchIndex];
                    activeChanging.reserve(activeBatch.size());
                    humanLinearBatch.reserve(activeBatch.size());

                    std::vector<LiveFloatEntry> survivingBatch;
                    survivingBatch.reserve(activeBatch.size());

                    for (auto& entry : activeBatch) {
                        if (!g_isFilterAllRunning.load()) break;

                        float curVal = 0.0f;
                        SIZE_T bytesRead = 0;

                        if (!ReadProcessMemory(hProcess, reinterpret_cast<LPCVOID>(entry.address), &curVal, sizeof(float), &bytesRead) ||
                            bytesRead != sizeof(float) ||
                            curVal == 0.0f ||
                            !IsValidPlausibleFloat(curVal)) {
                            continue;
                        }

                        float signedDelta = curVal - entry.prevValue;
                        float absDelta = std::fabs(signedDelta);
                        entry.currentValue = curVal;

                        // Exclude any address with 0 delta from batches
                        if (absDelta == 0.0f) {
                            continue;
                        }

                        float dt = std::chrono::duration<float>(now - entry.lastSampleTime).count();
                        if (dt <= 0.0001f) {
                            dt = static_cast<float>(intervalMs) / 1000.0f;
                        }

                        float speed = absDelta / dt;
                        float projectedDistance = entry.totalDistance + absDelta;

                        if (speed > heuristic.maxSpeedMetersPerSec ||
                            std::fabs(curVal) > activeMaxRange ||
                            projectedDistance > activeMaxRange) {
                            continue;
                        }

                        entry.lastSampleTime = now;
                        if (absDelta >= heuristic.minChangeThreshold) {
                            entry.totalDistance = projectedDistance;
                            entry.changeCount += 1;
                            entry.prevValue = curVal;
                            activeChanging.push_back(entry);

                            LinearMotionState& mState = motionState[entry.address];
                            bool sameDirection = (mState.prevSignedDelta == 0.0f) ||
                                                 ((signedDelta > 0.0f && mState.prevSignedDelta > 0.0f) ||
                                                  (signedDelta < 0.0f && mState.prevSignedDelta < 0.0f));
                            bool smoothStep = (mState.prevAbsDelta == 0.0f) ||
                                              (absDelta <= (mState.prevAbsDelta * 4.0f + 0.25f));

                            if (sameDirection) {
                                mState.linearStreak += 1;
                            } else {
                                mState.reversals += 1;
                                mState.linearStreak = 1;
                            }

                            mState.prevSignedDelta = signedDelta;
                            mState.prevAbsDelta = absDelta;

                            if (speed <= kMaxHumanSpeedMps && smoothStep && mState.reversals <= 1 && mState.linearStreak >= 1) {
                                humanLinearBatch.push_back(entry);
                            }
                        }

                        survivingBatch.push_back(entry);
                    }

                    activeBatch.swap(survivingBatch);
                    currentBatchSize = activeBatch.size();
                    totalBatchCount = batches.size();
                    for (const auto& b : batches) {
                        remainingTotal += b.size();
                    }
                }
            }

            if (shouldExit || !g_isFilterAllRunning.load()) break;

            ++tickCount;

            bool hasActiveMotion = !activeChanging.empty();
            if (hasActiveMotion) {
                if (!activeBatchHasData) {
                    activeBatchHasData = true;
                    activeBatchStart = now;
                }

            } else {
                activeBatchHasData = false;
            }

            std::ostringstream oss;
            oss << "\033[2J\033[H";
            oss << "[+] Batched Float Monitor -> " << ptyPath
                << " | PID: " << processId
                << " | Batch: " << (batchIndex + 1) << "/" << (totalBatchCount ? totalBatchCount : 1);

            if (hasActiveMotion) {
                auto watchSec = static_cast<long long>(kBatchDuration.count());
                auto elapsedBatchSec = std::chrono::duration_cast<std::chrono::seconds>(now - activeBatchStart).count();
                long long remainingBatchSec = (watchSec - elapsedBatchSec > 0) ? (watchSec - elapsedBatchSec) : 0;
                oss << " (" << remainingBatchSec << "s left)";
            } else {
                oss << " (SCANNING)";
            }

            oss << " | InBatch: " << currentBatchSize
                << " | LinearSent: " << humanLinearBatch.size()
                << " | Changing: " << activeChanging.size()
                << " | Pool: " << remainingTotal
                << " | Tick: " << tickCount << "\n";
            oss << "----------------------------------------------------------------------------\n";
            oss << "Key        | Address            | Current     | DeltaOrigin | PathDist    | Hits\n";
            oss << "----------------------------------------------------------------------------\n";

            auto formatHexKey = [](uintptr_t addr) -> std::string {
                uint32_t folded = static_cast<uint32_t>((addr >> 16) ^ (addr & 0xFFFFULL));
                if (folded == 0) folded = 0x1A2B;
                uint16_t shortKey = static_cast<uint16_t>(folded & 0xFFFFU);
                std::ostringstream kss;
                kss << "[ 0x" << std::hex << std::nouppercase << std::setw(4) << std::setfill('0') << shortKey << "]";
                return kss.str();
            };

            if (activeChanging.empty()) {
                oss << "(Scanning batches for linear movement within maxDist="
                    << activeMaxRange << "m...)\n";
            } else {
                for (const auto& item : activeChanging) {
                    float deltaOrigin = std::fabs(item.currentValue - item.initialValue);
                    oss << formatHexKey(item.address) << " | "
                        << "0x" << std::hex << std::setw(14) << std::setfill('0') << item.address
                        << std::dec << std::setfill(' ') << " | "
                        << std::setw(11) << std::fixed << std::setprecision(4) << item.currentValue << " | "
                        << std::setw(11) << std::fixed << std::setprecision(4) << deltaOrigin << " | "
                        << std::setw(11) << std::fixed << std::setprecision(4) << item.totalDistance << " | "
                        << std::setw(4) << item.changeCount << "\n";
                }
            }
            oss << "----------------------------------------------------------------------------\n";

            std::string outStr = oss.str();
            if (fwrite(outStr.data(), 1, outStr.size(), ptyOut) == 0 || fflush(ptyOut) != 0) {
                std::cerr << "\n[-] Lost connection to '" << ptyPath << "' (terminal closed).\n";
                break;
            }

            if (!hasActiveMotion && totalBatchCount > 0) {
                batchIndex = (batchIndex + 1) % totalBatchCount;
            }

            int waitMs = hasActiveMotion ? intervalMs : 5;
            int slept = 0;
            while (g_isFilterAllRunning.load() && slept < waitMs) {
                int chunk = (waitMs - slept < 50) ? (waitMs - slept) : 50;
                Sleep(chunk);
                slept += chunk;
            }
        }

        {
            std::lock_guard<std::mutex> lock(g_filterAllBatchMutex);
            g_activeFilterAllBatches = nullptr;
        }
        JoinRefilterThreadIfNeeded();
        _pclose(ptyOut);
        g_isFilterAllRunning.store(false);
        std::cout << "\n[+] Batched float monitor on '" << ptyPath << "' stopped.\n" << std::flush;
    } //\ FilterAllWorker

    void RefilterWorker(HANDLE hProcess, SIZE_T stride) {
        using Clock = std::chrono::steady_clock;
        const FloatHeuristicParams heuristic{};

        if (stride < sizeof(float)) {
            stride = sizeof(float);
        }

        std::cout << "\n[~] Refilter scan started on background thread (stride=" << stride
                  << ", maxDist=" << heuristic.maxDistance << "m)...\n" << std::flush;

        auto scanStart = Clock::now();
        auto freshSnap = SnapshotProcessFloats(hProcess, stride);

        if (!g_isFilterAllRunning.load()) {
            std::cout << "[-] Refilter aborted: filterall is not running.\n" << std::flush;
            g_isRefilterRunning.store(false);
            return;
        }

        size_t addedCount = 0;
        size_t skippedUnchanged = 0;
        size_t skippedDuplicate = 0;

        {
            std::lock_guard<std::mutex> lock(g_filterAllBatchMutex);
            if (!g_isFilterAllRunning.load() || g_activeFilterAllBatches == nullptr) {
                std::cout << "[-] Refilter finished scan, but no active filterall batch pool is available.\n" << std::flush;
                g_lastFilterAllSnapshot = std::move(freshSnap);
                g_lastFilterAllStride = stride;
                g_isRefilterRunning.store(false);
                return;
            }

            std::unordered_set<uintptr_t> existingAddrs;
            for (const auto& batch : *g_activeFilterAllBatches) {
                for (const auto& entry : batch) {
                    existingAddrs.insert(entry.address);
                }
            }

            for (const auto& kv : freshSnap) {
                uintptr_t addr = kv.first;
                float curVal = kv.second;

                if (!IsValidPlausibleFloat(curVal) || std::fabs(curVal) > heuristic.maxDistance) {
                    continue;
                }

                if (existingAddrs.find(addr) != existingAddrs.end()) {
                    ++skippedDuplicate;
                    continue;
                }

                auto prevIt = g_lastFilterAllSnapshot.find(addr);
                if (prevIt == g_lastFilterAllSnapshot.end()) {
                    ++skippedUnchanged;
                    continue;
                }

                float prevVal = prevIt->second;
                float delta = std::fabs(curVal - prevVal);
                if (delta == 0.0f) {
                    ++skippedUnchanged;
                    continue;
                }

                float dt = std::chrono::duration<float>(scanStart - std::chrono::steady_clock::now()).count();
                dt = (dt <= 0.001f) ? 0.1f : dt;
                float speed = delta / dt;
                if (speed > heuristic.maxSpeedMetersPerSec || delta > heuristic.maxDistance) {
                    continue;
                }

                LiveFloatEntry newEntry{
                    addr,
                    prevVal,
                    prevVal,
                    curVal,
                    delta,
                    1,
                    scanStart
                };

                if (g_activeFilterAllBatches->empty() || g_activeFilterAllBatches->back().size() >= kFilterAllBatchSize) {
                    std::vector<LiveFloatEntry> newBatch;
                    newBatch.reserve(kFilterAllBatchSize);
                    newBatch.push_back(newEntry);
                    g_activeFilterAllBatches->push_back(std::move(newBatch));
                } else {
                    g_activeFilterAllBatches->back().push_back(newEntry);
                }

                existingAddrs.insert(addr);
                ++addedCount;
            }

            g_lastFilterAllSnapshot = std::move(freshSnap);
            g_lastFilterAllStride = stride;
        }

        std::cout << "\n[+] Refilter complete: +" << addedCount
                  << " changed address(es) re-included into batches"
                  << " (" << skippedUnchanged << " unchanged/new skipped, "
                  << skippedDuplicate << " already tracked).\n" << std::flush;

        g_isRefilterRunning.store(false);
    } //\ RefilterWorker

    bool IsRefilterRunning() {
        return g_isRefilterRunning.load();
    } //\ IsRefilterRunning

    bool RefilterFilterAll(HANDLE hProcess, SIZE_T stride) {
        if (!hProcess || hProcess == INVALID_HANDLE_VALUE) {
            return false;
        }
        if (!g_isFilterAllRunning.load()) {
            return false;
        }
        if (g_isRefilterRunning.load()) {
            return false;
        }

        JoinRefilterThreadIfNeeded();

        SIZE_T effectiveStride = (stride >= sizeof(float)) ? stride : g_lastFilterAllStride;
        g_isRefilterRunning.store(true);
        try {
            g_refilterThread = std::thread(RefilterWorker, hProcess, effectiveStride);
        } catch (...) {
            g_isRefilterRunning.store(false);
            return false;
        }

        return true;
    } //\ RefilterFilterAll

void BatchWorker(HANDLE hProcess, DWORD processId, std::string ptyTarget, int intervalMs) {
        if (intervalMs <= 0) intervalMs = 200;

        std::string ptyPath = ptyTarget;
        if (ptyPath.find("/dev/") != 0) {
            ptyPath = "/dev/pty" + ptyTarget;
        }

        std::string shellCmd = "sh -c \"cat > " + ptyPath + "\"";
        FILE* ptyOut = _popen(shellCmd.c_str(), "wb");
        if (!ptyOut) {
            std::cerr << "[-] Failed to open shell stream to '" << ptyPath << "'.\n";
            g_isBatchRunning.store(false);
            return;
        }

        using Clock = std::chrono::steady_clock;
        size_t batchIndex = 0;
        int tickCount = 0;

        while (g_isBatchRunning.load()) {
            auto now = Clock::now();
            std::vector<LiveFloatEntry> currentBatchSnapshot;
            size_t totalBatches = 0;
            size_t totalEntries = 0;

            {
                std::lock_guard<std::mutex> lock(g_userBatchMutex);

                while (!g_userBatches.empty() && g_userBatches[batchIndex % g_userBatches.size()].empty()) {
                    g_userBatches.erase(g_userBatches.begin() + static_cast<std::ptrdiff_t>(batchIndex % g_userBatches.size()));
                    if (g_userBatches.empty()) break;
                    batchIndex %= g_userBatches.size();
                }

                if (!g_userBatches.empty()) {
                    batchIndex %= g_userBatches.size();
                    currentBatchSnapshot = g_userBatches[batchIndex];
                    totalBatches = g_userBatches.size();
                    for (const auto& b : g_userBatches) {
                        totalEntries += b.size();
                    }
                }
            }

            if (totalBatches == 0) {
                int slept = 0;
                while (g_isBatchRunning.load() && slept < intervalMs) {
                    int chunk = (intervalMs - slept < 50) ? (intervalMs - slept) : 50;
                    Sleep(chunk);
                    slept += chunk;
                }
                continue;
            }

            std::vector<LiveFloatEntry> updatedEntries;
            updatedEntries.reserve(currentBatchSnapshot.size());
            std::vector<LiveFloatEntry> changedEntries;
            changedEntries.reserve(currentBatchSnapshot.size());

            for (auto entry : currentBatchSnapshot) {
                if (!g_isBatchRunning.load()) break;

                float curVal = 0.0f;
                SIZE_T bytesRead = 0;
                if (!ReadProcessMemory(hProcess, reinterpret_cast<LPCVOID>(entry.address), &curVal, sizeof(float), &bytesRead) ||
                    bytesRead != sizeof(float) ||
                    !IsValidPlausibleFloat(curVal)) {
                    continue;
                }

                float delta = std::fabs(curVal - entry.prevValue);
                entry.currentValue = curVal;
                entry.lastSampleTime = now;

                if (delta > 0.0f) {
                    entry.totalDistance += delta;
                    entry.changeCount += 1;
                    entry.prevValue = curVal;
                    changedEntries.push_back(entry);
                }

                updatedEntries.push_back(entry);
            }

            {
                std::lock_guard<std::mutex> lock(g_userBatchMutex);
                if (!g_userBatches.empty() && batchIndex < g_userBatches.size()) {
                    g_userBatches[batchIndex] = std::move(updatedEntries);
                }
            }

            if (!g_isBatchRunning.load()) break;

            ++tickCount;

            if (IsServerConnected() && !changedEntries.empty()) {
                std::ostringstream netStream;
                for (const auto& item : changedEntries) {
                    netStream << "<0x" << std::hex << item.address << std::dec
                              << "," << std::fixed << std::setprecision(6) << item.currentValue << ">\n";
                }
                if (!SendToServer(netStream.str())) {
                    std::cerr << "\n[-] Lost connection to host server during batch stream.\n" << std::flush;
                }
            }

            std::ostringstream oss;
            oss << "\033[2J\033[H";
            oss << "[+] User Batch Monitor -> " << ptyPath
                << " | PID: " << processId
                << " | Batch: " << (batchIndex + 1) << "/" << totalBatches
                << " | InBatch: " << currentBatchSnapshot.size()
                << " | Changed: " << changedEntries.size()
                << " | TotalAddrs: " << totalEntries
                << " | Tick: " << tickCount << "\n";
            oss << "----------------------------------------------------------------------------\n";
            oss << "Address            | Current     | DeltaOrigin | PathDist    | Hits\n";
            oss << "----------------------------------------------------------------------------\n";

            for (const auto& item : updatedEntries) {
                float deltaOrigin = std::fabs(item.currentValue - item.initialValue);
                oss << "0x" << std::hex << std::setw(14) << std::setfill('0') << item.address
                    << std::dec << std::setfill(' ') << " | "
                    << std::setw(11) << std::fixed << std::setprecision(4) << item.currentValue << " | "
                    << std::setw(11) << std::fixed << std::setprecision(4) << deltaOrigin << " | "
                    << std::setw(11) << std::fixed << std::setprecision(4) << item.totalDistance << " | "
                    << std::setw(4) << item.changeCount << "\n";
            }
            oss << "----------------------------------------------------------------------------\n";

            std::string outStr = oss.str();
            if (fwrite(outStr.data(), 1, outStr.size(), ptyOut) == 0 || fflush(ptyOut) != 0) {
                std::cerr << "\n[-] Lost connection to '" << ptyPath << "' (terminal closed).\n";
                break;
            }

            if (totalBatches > 0) {
                batchIndex = (batchIndex + 1) % totalBatches;
            }

            int slept = 0;
            while (g_isBatchRunning.load() && slept < intervalMs) {
                int chunk = (intervalMs - slept < 50) ? (intervalMs - slept) : 50;
                Sleep(chunk);
                slept += chunk;
            }
        }

        _pclose(ptyOut);
        g_isBatchRunning.store(false);
        std::cout << "\n[+] User batch monitor on '" << ptyPath << "' stopped.\n" << std::flush;
    } //\ BatchWorker

bool StartBatchMonitor(HANDLE hProcess, DWORD processId, const std::string& ptyTarget, int intervalMs, const std::vector<uintptr_t>& addresses) {
    if (!hProcess || hProcess == INVALID_HANDLE_VALUE || addresses.empty()) {
        return false;
    }

    auto now = std::chrono::steady_clock::now();
    std::vector<LiveFloatEntry> newBatch;
    newBatch.reserve(addresses.size());

    for (uintptr_t addr : addresses) {
        float val = 0.0f;
        SIZE_T bytesRead = 0;
        if (!ReadProcessMemory(hProcess, reinterpret_cast<LPCVOID>(addr), &val, sizeof(float), &bytesRead) ||
            bytesRead != sizeof(float)) {
            continue;
        }
        newBatch.push_back(LiveFloatEntry{
            addr,
            val,
            val,
            val,
            0.0f,
            0,
            now
        });
    }

    if (newBatch.empty()) {
        return false;
    }

    size_t batchNumber = 0;
    {
        std::lock_guard<std::mutex> lock(g_userBatchMutex);
        g_userBatches.push_back(std::move(newBatch));
        batchNumber = g_userBatches.size();
    }

    std::cout << "[+] Added user batch #" << batchNumber << " (" << addresses.size() << " address(es)).\n";

    std::lock_guard<std::mutex> lifeLock(g_batchLifecycleMutex);
    if (g_isBatchRunning.load()) {
        return true;
    }

    JoinBatchThreadIfNeeded();
    g_isBatchRunning.store(true);
    try {
        g_batchThread = std::thread(BatchWorker, hProcess, processId, ptyTarget, intervalMs);
    } catch (...) {
        g_isBatchRunning.store(false);
        return false;
    }

    return true;
} //\ StartBatchMonitor

    void StopBatchMonitor() {
        g_isBatchRunning.store(false);
        JoinBatchThreadIfNeeded();
    }

    bool IsBatchRunning() {
        return g_isBatchRunning.load();
    } //\ IsBatchRunning

    void ClearUserBatches() {
        StopBatchMonitor();
        {
            std::lock_guard<std::mutex> lock(g_userBatchMutex);
            g_userBatches.clear();
        }
        std::cout << "[+] Cleared all user-added batches and stopped BatchWorker.\n";
    } //\ ClearUserBatches

    size_t GetFilterAllBatchCount() {
        std::lock_guard<std::mutex> lock(g_filterAllBatchMutex);
        return g_publishedFilterAllBatches.size();
    } //\ GetFilterAllBatchCount

    void SetActiveBatchTarget(const std::string& ptyTarget, int intervalMs) {
            std::string ptyPath = ptyTarget;
            if (ptyPath.find("/dev/") != 0) {
                ptyPath = "/dev/pty" + ptyPath;
            }
            {
                std::lock_guard<std::mutex> lock(g_batchPtyMutex);
                g_activeBatchPtyTarget = ptyPath;
            }
            g_batchIntervalMs.store(intervalMs > 0 ? intervalMs : 200);
    } //\ SetActiveBatchTarget

    std::string GetActiveBatchTarget() {
            std::lock_guard<std::mutex> lock(g_batchPtyMutex);
            return g_activeBatchPtyTarget;
    } //\ GetActiveBatchTarget

    void BatchSenderWorker(HANDLE hProcess, DWORD processId) {
        auto formatHexKey = [](uintptr_t addr) -> std::string {
            uint16_t keyVal = static_cast<uint16_t>(addr & 0xFFFFULL);
            if (keyVal == 0) {
                keyVal = static_cast<uint16_t>(((addr >> 16) ^ 0x1A2BU) & 0xFFFFU);
            }
            std::ostringstream kss;
            kss << "[ 0x" << std::hex << std::nouppercase << std::setw(4) << std::setfill('0') << keyVal << "]";
            return kss.str();
        };

        std::string currentPtyPath = GetActiveBatchTarget();
        std::string shellCmd = "sh -c \"cat > " + currentPtyPath + "\"";
        FILE* ptyOut = _popen(shellCmd.c_str(), "wb");
        if (!ptyOut) {
            std::cerr << "[-] Failed to open PTY stream '" << currentPtyPath << "' for batch sender.\n" << std::flush;
            g_isBatchSenderRunning.store(false);
            return;
        }

        using Clock = std::chrono::steady_clock;
        size_t activeIdx = 0;
        int tickCount = 0;

        while (g_isBatchSenderRunning.load()) {
            std::string desiredPty = GetActiveBatchTarget();
            if (!desiredPty.empty() && desiredPty != currentPtyPath) {
                _pclose(ptyOut);
                currentPtyPath = desiredPty;
                std::string reopenCmd = "sh -c \"cat > " + currentPtyPath + "\"";
                ptyOut = _popen(reopenCmd.c_str(), "wb");
                if (!ptyOut) {
                    std::cerr << "[-] Failed to switch PTY stream to '" << currentPtyPath << "'.\n" << std::flush;
                    break;
                }
            }

            auto now = Clock::now();
            std::vector<LiveFloatEntry> workingBatch;
            size_t batchCount = 0;
            bool hasSelectedSlot = false;

            {
                std::lock_guard<std::mutex> lock(g_batchSenderMutex);
                while (!g_allocatedServerBatches.empty() &&
                       g_allocatedServerBatches.back().empty()) {
                    g_allocatedServerBatches.pop_back();
                }

                batchCount = g_allocatedServerBatches.size();
                if (batchCount > 0) {
                    int pinnedSlot = g_selectedServerSlotOneBased.load();
                    if (pinnedSlot >= 1 && static_cast<size_t>(pinnedSlot) <= batchCount) {
                        activeIdx = static_cast<size_t>(pinnedSlot) - 1;
                        hasSelectedSlot = true;
                    } else {
                        activeIdx = batchCount - 1;
                        hasSelectedSlot = false;
                    }

                    if (g_allocatedServerBatches[activeIdx].empty()) {
                        activeIdx = batchCount - 1;
                        hasSelectedSlot = false;
                    }
                    workingBatch = g_allocatedServerBatches[activeIdx];
                }
            }

            if (batchCount == 0) {
                break;
            }

            std::vector<LiveFloatEntry> nextBatch;
            nextBatch.reserve(workingBatch.size());

            std::ostringstream netStream;
            size_t changedCount = 0;

            for (auto& entry : workingBatch) {
                if (!g_isBatchSenderRunning.load()) break;

                float curVal = 0.0f;
                SIZE_T bytesRead = 0;
                BOOL ok = ReadProcessMemory(hProcess, reinterpret_cast<LPCVOID>(entry.address), &curVal, sizeof(float), &bytesRead) &&
                          bytesRead == sizeof(float) &&
                          IsValidPlausibleFloat(curVal);

                if (ok) {
                    float delta = std::fabs(curVal - entry.prevValue);
                    entry.currentValue = curVal;
                    entry.lastSampleTime = now;

                    if (delta > 0.0f) {
                        entry.totalDistance += delta;
                        entry.changeCount += 1;
                        entry.prevValue = curVal;
                        ++changedCount;

                        netStream << "<0x" << std::hex << entry.address << std::dec
                                  << "," << std::fixed << std::setprecision(6) << entry.currentValue << ">\n";
                    }
                }

                nextBatch.push_back(entry);
            }

            {
                std::lock_guard<std::mutex> lock(g_batchSenderMutex);
                if (!g_allocatedServerBatches.empty() && activeIdx < g_allocatedServerBatches.size()) {
                    g_allocatedServerBatches[activeIdx] = std::move(nextBatch);
                }
            }

            if (!g_isBatchSenderRunning.load()) break;

            ++tickCount;

            if (hasSelectedSlot && IsServerConnected() && changedCount > 0) {
                if (!SendToServer(netStream.str())) {
                    std::cerr << "\n[-] Failed sending batch data to server.\n" << std::flush;
                }
            }

            std::ostringstream oss;
            oss << "\033[2J\033[H";
            oss << "[+] Server Batch Sender -> " << currentPtyPath
                << " | PID: " << processId
                << " | Slot: " << (activeIdx + 1) << "/" << batchCount
                << " | Mode: " << (hasSelectedSlot ? "LOCKED" : "UNSELECTED")
                << " | Addrs: " << workingBatch.size()
                << " | Changed: " << changedCount
                << " | Tick: " << tickCount << "\n";
            oss << "---------------------------------------------------------------------------------------\n";
            oss << "Key       | Address            | FloatValue  | DeltaOrigin | PathDist    | Hits\n";
            oss << "---------------------------------------------------------------------------------------\n";

            for (const auto& item : workingBatch) {
                float deltaOrigin = std::fabs(item.currentValue - item.initialValue);
                oss << formatHexKey(item.address) << " | "
                    << "0x" << std::hex << std::setw(14) << std::setfill('0') << item.address
                    << std::dec << std::setfill(' ') << " | "
                    << std::setw(11) << std::fixed << std::setprecision(4) << item.currentValue << " | "
                    << std::setw(11) << std::fixed << std::setprecision(4) << deltaOrigin << " | "
                    << std::setw(11) << std::fixed << std::setprecision(4) << item.totalDistance << " | "
                    << std::setw(4) << item.changeCount << "\n";
            }
            oss << "---------------------------------------------------------------------------------------\n";

            std::string outStr = oss.str();
            if (fwrite(outStr.data(), 1, outStr.size(), ptyOut) == 0 || fflush(ptyOut) != 0) {
                std::cerr << "\n[-] Lost PTY '" << currentPtyPath << "' in batch sender.\n" << std::flush;
                break;
            }

            int intervalMs = g_batchIntervalMs.load();
            if (intervalMs <= 0) intervalMs = 200;
            int slept = 0;
            while (g_isBatchSenderRunning.load() && slept < intervalMs) {
                int chunk = (intervalMs - slept < 50) ? (intervalMs - slept) : 50;
                Sleep(chunk);
                slept += chunk;
            }
        }

        if (ptyOut) {
            _pclose(ptyOut);
        }
        g_isBatchSenderRunning.store(false);
        std::cout << "\n[+] Batch sender on '" << currentPtyPath << "' stopped.\n" << std::flush;
    } //\ BatchSenderWorker

    bool StartBatchSender(HANDLE hProcess, DWORD processId, size_t batchNumberOneBased, const std::string& ptyTarget, int intervalMs) {
        if (!hProcess || hProcess == INVALID_HANDLE_VALUE || batchNumberOneBased == 0) {
            return false;
        }

        std::vector<LiveFloatEntry> selectedCopy;
        {
            std::lock_guard<std::mutex> lock(g_filterAllBatchMutex);
            if (batchNumberOneBased > g_publishedFilterAllBatches.size()) {
                return false;
            }
            selectedCopy = g_publishedFilterAllBatches[batchNumberOneBased - 1];
        }

        if (selectedCopy.empty()) {
            return false;
        }

        auto now = std::chrono::steady_clock::now();
        for (auto& entry : selectedCopy) {
            entry.initialValue = entry.currentValue;
            entry.prevValue = entry.currentValue;
            entry.totalDistance = 0.0f;
            entry.changeCount = 0;
            entry.lastSampleTime = now;
        }

        size_t slotCount = 0;
        {
            std::lock_guard<std::mutex> lock(g_batchSenderMutex);
            g_allocatedServerBatches.push_back(std::move(selectedCopy));
            slotCount = g_allocatedServerBatches.size();
        }

        g_selectedServerSlotOneBased.store(0);
        SetActiveBatchTarget(ptyTarget, intervalMs);

        std::cout << "[+] Allocated filterall batch #" << batchNumberOneBased
                  << " into server batch slot #" << slotCount << " -> PTY '" << ptyTarget << "'.\n";

        std::lock_guard<std::mutex> lifeLock(g_batchLifecycleMutex);
        if (g_isBatchSenderRunning.load()) {
            return true;
        }

        JoinBatchSenderIfNeeded();

        g_isBatchSenderRunning.store(true);
        try {
            g_batchSenderThread = std::thread(BatchSenderWorker, hProcess, processId);
        } catch (...) {
            g_isBatchSenderRunning.store(false);
            return false;
        }

        return true;
    } //\ StartBatchSender

    void StopBatchSender() {
        std::lock_guard<std::mutex> lifeLock(g_batchLifecycleMutex);
        g_isBatchSenderRunning.store(false);
        JoinBatchSenderIfNeeded();
    } //\ StopBatchSender

    void ClearBatchSenderData() {
        StopBatchSender();
        {
            std::lock_guard<std::mutex> lock(g_batchSenderMutex);
            g_allocatedServerBatches.clear();
        }
        std::cout << "[+] Cleared all allocated server batches and stopped batch sender thread.\n";
    } //\ ClearBatchSenderData

    bool IsBatchSenderRunning() {
        return g_isBatchSenderRunning.load();
    } //\  IsBatchSenderRunning

    bool SetBatchSenderSlot(size_t slotOneBased, size_t* outTotalSlots) {
        std::lock_guard<std::mutex> lock(g_batchSenderMutex);
        size_t total = g_allocatedServerBatches.size();
        if (outTotalSlots) {
            *outTotalSlots = total;
        }
        if (total == 0) {
            return false;
        }
        if (slotOneBased > total) {
            return false;
        }
        g_selectedServerSlotOneBased.store(static_cast<int>(slotOneBased));
        return true;
    } //\ SetBatchSenderSlot

    std::string NormalizeShortHexKey(const std::string& raw) {
        std::string s = raw;
        if (s.size() >= 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
            s = s.substr(2);
        }
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        while (s.size() > 4 && s.front() == '0') {
            s.erase(s.begin());
        }
        while (s.size() < 4) {
            s.insert(s.begin(), '0');
        }
        return s;
    } //\ NormalizeShortHexKey

    std::string MakeShortHexKey(uintptr_t addr) {
        uint32_t folded = static_cast<uint32_t>((addr >> 16) ^ (addr & 0xFFFFULL));
        if (folded == 0) folded = 0x1A2B;
        uint16_t shortKey = static_cast<uint16_t>(folded & 0xFFFFU);
        std::ostringstream oss;
        oss << std::hex << std::nouppercase << std::setw(4) << std::setfill('0') << shortKey;
        return oss.str();
    } //\ MakeShortHexKey

    bool FindCandidateByHexKey(const std::string& hexKey, uintptr_t& outAddress, float& outCurrentValue) {
        std::string target = NormalizeShortHexKey(hexKey);
        if (target.empty()) {
            return false;
        }

        std::lock_guard<std::mutex> lock(g_filterAllBatchMutex);
        const std::vector<std::vector<LiveFloatEntry>>* pool = nullptr;
        if (g_activeFilterAllBatches != nullptr && !g_activeFilterAllBatches->empty()) {
            pool = g_activeFilterAllBatches;
        } else if (!g_publishedFilterAllBatches.empty()) {
            pool = &g_publishedFilterAllBatches;
        }

        if (!pool) {
            return false;
        }

        for (const auto& batch : *pool) {
            for (const auto& entry : batch) {
                if (MakeShortHexKey(entry.address) == target) {
                    outAddress = entry.address;
                    outCurrentValue = entry.currentValue;
                    return true;
                }
            }
        }

        return false;
    } //\ FindCandidateByHexKey

    std::string NormalizeRecallPtyPath(const std::string& rawPty) {
        if (rawPty.rfind("/dev/", 0) == 0) {
            return rawPty;
        }
        if (rawPty.rfind("pty", 0) == 0) {
            return "/dev/" + rawPty;
        }
        return "/dev/pty" + rawPty;
    } //\ NormalizeRecallPtyPath

    bool StartRecallFloatMonitor(HANDLE hProcess, DWORD /*targetPid*/, uintptr_t targetAddress,
                                const std::string& ptyTarget, int intervalMs) {
        if (!hProcess || hProcess == INVALID_HANDLE_VALUE || targetAddress == 0) {
            return false;
        }

        StopRecallFloatMonitor();

        if (intervalMs < 10) {
            intervalMs = 10;
        }

        std::string resolvedPty = NormalizeRecallPtyPath(ptyTarget);

        std::lock_guard<std::mutex> lock(g_recallFloatMonitorMutex);
        g_isRecallFloatMonitorRunning.store(true);
        g_recallFloatMonitorThread = std::thread(
            RecallFloatMonitorWorker,
            hProcess,
            targetAddress,
            resolvedPty,
            intervalMs
        );
        return true;
    } //\ StartRecallFloatMonitor

    void RecallFloatMonitorWorker(HANDLE hProcess, uintptr_t targetAddress,
                                 std::string ptyPath, int intervalMs) {
        while (g_isRecallFloatMonitorRunning.load()) {
            if (!hProcess || hProcess == INVALID_HANDLE_VALUE || targetAddress == 0) {
                break;
            }

            float value = 0.0f;
            SIZE_T bytesRead = 0;
            BOOL ok = ReadProcessMemory(
                hProcess,
                reinterpret_cast<LPCVOID>(targetAddress),
                &value,
                sizeof(float),
                &bytesRead
            );

            if (ok && bytesRead == sizeof(float)) {
                std::ostringstream line;
                line << "[recall] 0x" << std::hex << std::nouppercase << targetAddress
                     << std::dec << " | " << std::fixed << std::setprecision(4) << value << "\n";

                // Write to PTY target if openable
                HANDLE hPty = CreateFileA(
                    ptyPath.c_str(),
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

                // Stream <0xADDR,FLOAT> to connected server if active
                if (IsServerConnected()) {
                    std::ostringstream pkt;
                    pkt << "<0x" << std::hex << std::nouppercase << targetAddress
                        << "," << std::dec << std::fixed << std::setprecision(6) << value << ">\n";
                    std::string payload = pkt.str();
                    SendToServer(payload);
                }
            }

            std::this_thread::sleep_for(std::chrono::milliseconds(intervalMs));
        }

        g_isRecallFloatMonitorRunning.store(false);
    } //\ RecallFloatMonitorWorker

    void StopRecallFloatMonitor() {
        g_isRecallFloatMonitorRunning.store(false);
        std::lock_guard<std::mutex> lock(g_recallFloatMonitorMutex);
        if (g_recallFloatMonitorThread.joinable()) {
            g_recallFloatMonitorThread.join();
        }
    } //\ StopRecallFloatMonitor

    bool IsRecallFloatMonitorRunning() {
        return g_isRecallFloatMonitorRunning.load();
    } //\ IsRecallFloatMonitorRunning

    std::string FormatBatchHexKey(uintptr_t addr) {
        uint16_t keyVal = static_cast<uint16_t>(addr & 0xFFFFULL);
        if (keyVal == 0) {
            keyVal = static_cast<uint16_t>(((addr >> 16) ^ 0x1A2BU) & 0xFFFFU);
        }
        std::ostringstream oss;
        oss << "[ 0x" << std::hex << std::nouppercase << std::setw(4) << std::setfill('0') << keyVal << "]";
        return oss.str();
    } //\ FormatBatchHexKey

    void SetFilterAllMaxFloatRange(float maxRange) {
        if (maxRange > 0.0f && std::isfinite(maxRange)) {
            g_filterAllMaxFloatRange.store(maxRange, std::memory_order_relaxed);
        }
    } //\ SetFilterAllMaxFloatRange

    float GetFilterAllMaxFloatRange() {
        return g_filterAllMaxFloatRange.load(std::memory_order_relaxed);
    } //\ GetFilterAllMaxFloatRange

    void SetTransformThresholds(const TransformSignatureThresholds& thresholds) {
        std::lock_guard<std::mutex> lock(g_thresholdMutex);
        g_thresholds = thresholds;
    } //\ SetTransformThresholds

    TransformSignatureThresholds GetTransformThresholds() {
        std::lock_guard<std::mutex> lock(g_thresholdMutex);
        return g_thresholds;
    } //\ GetTransformThresholds

    void SetTransformPosBounds(float minVal, float maxVal) {
        std::lock_guard<std::mutex> lock(g_thresholdMutex);
        g_thresholds.posMin = minVal;
        g_thresholds.posMax = maxVal;
    } //\ SetTransformPosBounds

    void SetTransformScaleMax(float maxVal) {
        std::lock_guard<std::mutex> lock(g_thresholdMutex);
        g_thresholds.scaleMax = maxVal;
    } //\ SetTransformScaleMax

    std::vector<TransformSignatureMatch> ScanTransformSignaturesNative(
        HANDLE hProcess, const TransformSignatureThresholds& thresholds,
        TransformScanStatus* status) {
        std::vector<TransformSignatureMatch> matches;
        if (!hProcess || hProcess == INVALID_HANDLE_VALUE) {
            return matches;
        }

        HMODULE hNtdll = GetModuleHandleA("ntdll.dll");
        if (!hNtdll) {
            return matches;
        }

        auto ntQueryVM = reinterpret_cast<pfnNtQueryVirtualMemoryLocal>(
            GetProcAddress(hNtdll, "NtQueryVirtualMemory"));
        auto ntReadVM = reinterpret_cast<pfnNtReadVirtualMemoryLocal>(
            GetProcAddress(hNtdll, "NtReadVirtualMemory"));
        if (!ntQueryVM || !ntReadVM) {
            return matches;
        }

        const size_t step = (thresholds.stride == 0) ? sizeof(float) : thresholds.stride;
        uintptr_t addr = 0x10000ULL;
    #if defined(_WIN64)
        constexpr uintptr_t kMaxAddr = 0x7FFFFFFFFFFFULL;
    #else
        constexpr uintptr_t kMaxAddr = 0x7FFE0000ULL;
    #endif

        constexpr SIZE_T kMaxChunk = 16 * 1024 * 1024;
        std::vector<uint8_t> buffer(1024 * 1024);

        while (addr < kMaxAddr) {
            if (status && status->cancelRequested.load(std::memory_order_relaxed)) {
                break;
            }

            NativeMemBasicInfo mbi{};
            SIZE_T retLen = 0;
            if (!NT_SUCCESS(ntQueryVM(hProcess, reinterpret_cast<PVOID>(addr),
                                    kMemBasicInfoClass, &mbi, sizeof(mbi), &retLen))) {
                break;
            }

            const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
            const uintptr_t size = static_cast<uintptr_t>(mbi.RegionSize);
            if (size == 0) {
                addr += 0x1000ULL;
                continue;
            }

            if (mbi.State == MEM_COMMIT &&
                IsReadableRegion(mbi.Protect, thresholds.includeExecutable) &&
                size >= sizeof(RawTransform40)) {
                uintptr_t cursor = base;
                const uintptr_t regionEnd = base + size;

                while (cursor < regionEnd) {
                    if (status && status->cancelRequested.load(std::memory_order_relaxed)) {
                        return matches;
                    }

                    const uintptr_t remaining = regionEnd - cursor;
                    if (remaining < sizeof(RawTransform40)) {
                        break;
                    }

                    const SIZE_T cap = static_cast<SIZE_T>(
                        (std::min)(remaining, static_cast<uintptr_t>(kMaxChunk)));
                    if (buffer.size() < cap) {
                        buffer.resize(cap);
                    }

                    SIZE_T bytesRead = 0;
                    if (!NT_SUCCESS(ntReadVM(hProcess, reinterpret_cast<PVOID>(cursor),
                                            buffer.data(), cap, &bytesRead)) ||
                        bytesRead < sizeof(RawTransform40)) {
                        break;
                    }

                    if (status) {
                        status->regionsScanned.fetch_add(1, std::memory_order_relaxed);
                        status->bytesScanned.fetch_add(bytesRead, std::memory_order_relaxed);
                    }

                    const size_t lastOffset = static_cast<size_t>(bytesRead) - sizeof(RawTransform40);
                    for (size_t off = 0; off <= lastOffset; off += step) {
                        if (status && status->cancelRequested.load(std::memory_order_relaxed)) {
                            return matches;
                        }

                        RawTransform40 candidate{};
                        std::memcpy(&candidate, buffer.data() + off, sizeof(RawTransform40));

                        if (MatchesTransform40(candidate, thresholds)) {
                            TransformSignatureMatch m{};
                            m.address = cursor + static_cast<uintptr_t>(off);
                            std::memcpy(m.rot, candidate.rot, sizeof(m.rot));
                            std::memcpy(m.pos, candidate.pos, sizeof(m.pos));
                            std::memcpy(m.scale, candidate.scale, sizeof(m.scale));
                            m.protect = mbi.Protect;
                            matches.push_back(m);

                            if (status) {
                                status->matchesFound.store(matches.size(), std::memory_order_relaxed);
                            }
                            if (thresholds.maxMatches > 0 && matches.size() >= thresholds.maxMatches) {
                                return matches;
                            }
                        }

                        if (lastOffset - off < step) {
                            break;
                        }
                    }

                    // Overlap by (sizeof(RawTransform40) - step) so structs straddling a chunk boundary aren't missed.
                    const size_t overlap = (bytesRead >= sizeof(RawTransform40))
                        ? (std::min)(static_cast<size_t>(bytesRead), sizeof(RawTransform40) - 1)
                        : 0;
                    const size_t advance = (bytesRead > overlap) ? (bytesRead - overlap) : bytesRead;
                    cursor += static_cast<uintptr_t>(advance);
                }
            }

            const uintptr_t next = base + size;
            if (next <= addr) {
                break;
            }
            addr = next;
        }

        return matches;
    } //\ ScanTransformSignaturesNative

    bool StartTransformSignatureWorker(HANDLE hProcess, TransformScanStatus& status,
                                    std::vector<TransformSignatureMatch>& outMatches) {
        StopTransformSignatureWorker(status);

        status.cancelRequested.store(false, std::memory_order_relaxed);
        status.regionsScanned.store(0, std::memory_order_relaxed);
        status.bytesScanned.store(0, std::memory_order_relaxed);
        status.matchesFound.store(0, std::memory_order_relaxed);
        status.running.store(true, std::memory_order_release);

        const TransformSignatureThresholds snapshot = GetTransformThresholds();

        std::lock_guard<std::mutex> lock(g_workerMutex);
        g_workerThread = std::thread([hProcess, snapshot, &status, &outMatches]() {
            auto found = ScanTransformSignaturesNative(hProcess, snapshot, &status);
            outMatches = std::move(found);
            status.running.store(false, std::memory_order_release);
        });
        return true;
    } //\ StartTransformSignatureWorker

    void StopTransformSignatureWorker(TransformScanStatus& status) {
        status.cancelRequested.store(true, std::memory_order_release);
        std::lock_guard<std::mutex> lock(g_workerMutex);
        if (g_workerThread.joinable()) {
            g_workerThread.join();
        }
        status.running.store(false, std::memory_order_release);
    } //\ StopTransformSignatureWorker

    void MonitorTransformSignatureWorker(HANDLE hProcess,
                                        std::vector<TransformSignatureMatch> candidates,
                                        TransformScanStatus& status,
                                        const std::string& ttyChannel,
                                        DWORD intervalMs) {
        HMODULE hNtdll = GetModuleHandleA("ntdll.dll");
        auto ntReadVM = hNtdll
            ? reinterpret_cast<pfnNtReadVirtualMemoryLocal>(GetProcAddress(hNtdll, "NtReadVirtualMemory"))
            : nullptr;
        if (!ntReadVM || candidates.empty()) {
            status.running.store(false, std::memory_order_release);
            return;
        }

        const TransformSignatureThresholds thresholds = ProcessHelper::GetTransformThresholds();
        TransformBatchConfig batchCfg{};
        TransformMonitorConfig cfg{};
        if (intervalMs > 0) {
            cfg.intervalMs = intervalMs;
        }

        std::vector<TransformBatchEntry> batchTable =
            ProcessHelper::BuildTransformBatches(candidates, batchCfg.batchSize);

        status.matchesFound.store(batchTable.size(), std::memory_order_relaxed);

        auto fmtFloat = [](float v) {
            std::ostringstream fs;
            fs << std::setw(8) << std::fixed << std::setprecision(3) << v;
            return fs.str();
        };

        constexpr float kScaleEpsilon = 1e-4f;
        constexpr int kMaxScaleChanges = 1; // 1 = reject immediately on first scale change
        constexpr uint64_t kMaxIdleTicks = 60;

        std::unordered_map<uintptr_t, int> scaleViolations;
        std::unordered_set<uintptr_t> rejectedAddresses;

        auto lastRescan = std::chrono::steady_clock::now();
        auto prevTickTime = lastRescan;
        bool hasPrevSample = false;

        uint64_t tick = 0;
        uint64_t ticksWithoutMotion = 0;

        while (!status.cancelRequested.load(std::memory_order_relaxed)) {
            const auto now = std::chrono::steady_clock::now();
            bool rescanningNow = false;
            size_t newlyAdded = 0;

            if (cfg.rescanPeriod.count() > 0 && (now - lastRescan) >= cfg.rescanPeriod) {
                rescanningNow = true;

                if (!ttyChannel.empty()) {
                    Printer::TableSpec scanSpec{
                        "Transform Watch | Tick: " + std::to_string(tick + 1) +
                            " | Tracked: " + std::to_string(batchTable.size()) +
                            " | [RESCANNING FULL MEMORY]",
                        "Scanning committed regions...",
                        {
                            {"Address", 16, Printer::Align::Left},
                            {"PosX",     8, Printer::Align::Right},
                            {"PosY",     8, Printer::Align::Right},
                            {"PosZ",     8, Printer::Align::Right},
                            {"ScaleX",   8, Printer::Align::Right},
                            {"ScaleY",   8, Printer::Align::Right},
                            {"ScaleZ",   8, Printer::Align::Right},
                            {"RotX",     8, Printer::Align::Right},
                            {"RotY",     8, Printer::Align::Right},
                            {"RotZ",     8, Printer::Align::Right},
                            {"RotW",     8, Printer::Align::Right},
                        },
                        0
                    };
                    Printer::WriteTableToTty(ttyChannel, scanSpec, {});
                }

                TransformSignatureThresholds scanThresholds = ProcessHelper::GetTransformThresholds();
                scanThresholds.maxMatches = 0; // full-space rescan

                auto freshMatches = ProcessHelper::ScanTransformSignaturesNative(
                    hProcess, scanThresholds, &status);
                auto freshBatches = ProcessHelper::BuildTransformBatches(
                    freshMatches, batchCfg.batchSize);

                for (auto& cand : freshBatches) {
                    if (batchTable.size() >= cfg.maxTrackedCandidates) {
                        break;
                    }
                    if (rejectedAddresses.find(cand.address) != rejectedAddresses.end()) {
                        continue;
                    }
                    const bool exists = std::any_of(
                        batchTable.begin(), batchTable.end(),
                        [&](const TransformBatchEntry& existing) {
                            return existing.address == cand.address;
                        });
                    if (!exists) {
                        cand.hits = 0;
                        cand.badTicks = 0;
                        cand.active = true;
                        batchTable.push_back(std::move(cand));
                        ++newlyAdded;
                    }
                }

                ticksWithoutMotion = 0;
                lastRescan = std::chrono::steady_clock::now();
            }

            const double dtSec = hasPrevSample
                ? std::chrono::duration<double>(now - prevTickTime).count()
                : 0.0;
            prevTickTime = now;

            ++tick;
            std::vector<std::vector<std::string>> rows;
            rows.reserve(batchTable.size());

            const uint32_t maxBad = (cfg.maxUnreadableStrikes > 0)
                ? static_cast<uint32_t>(cfg.maxUnreadableStrikes)
                : batchCfg.maxBadTicks;

            std::unordered_set<size_t> poisonedBatches;

            for (auto& entry : batchTable) {
                RawTransform40 cur{};
                SIZE_T bytesRead = 0;
                NTSTATUS st = ntReadVM(hProcess, reinterpret_cast<PVOID>(entry.address),
                                    &cur, sizeof(cur), &bytesRead);

                const bool valid = NT_SUCCESS(st) &&
                                bytesRead == sizeof(cur) &&
                                ProcessHelper::IsValidTransform40(cur.rot, cur.pos, cur.scale, thresholds, batchCfg);
                if (!valid) {
                    ++entry.badTicks;
                    entry.active = false;
                    continue;
                }

                bool scaleChanged = false;
                if (entry.hits > 0) {
                    const float dsx = std::fabs(cur.scale[0] - entry.scale[0]);
                    const float dsy = std::fabs(cur.scale[1] - entry.scale[1]);
                    const float dsz = std::fabs(cur.scale[2] - entry.scale[2]);
                    scaleChanged = (dsx > kScaleEpsilon) ||
                                (dsy > kScaleEpsilon) ||
                                (dsz > kScaleEpsilon);
                }

                if (scaleChanged) {
                    int& violations = scaleViolations[entry.address];
                    ++violations;
                    if (violations >= kMaxScaleChanges) {
                        entry.active = false;
                        entry.badTicks = maxBad;
                        rejectedAddresses.insert(entry.address);
                        poisonedBatches.insert(entry.batchId);
                    }
                    continue;
                }

                bool movedOrRotated = false;
                if (entry.hits > 0 && dtSec > 1e-6) {
                    const double dx = static_cast<double>(cur.pos[0]) - static_cast<double>(entry.pos[0]);
                    const double dy = static_cast<double>(cur.pos[1]) - static_cast<double>(entry.pos[1]);
                    const double dz = static_cast<double>(cur.pos[2]) - static_cast<double>(entry.pos[2]);
                    const double vel = std::sqrt(dx * dx + dy * dy + dz * dz) / dtSec;

                    movedOrRotated = (vel >= thresholds.minPositionVelocity);
                }

                entry.badTicks = 0;
                entry.active = true;
                ++entry.hits;
                std::memcpy(entry.rot, cur.rot, sizeof(cur.rot));
                std::memcpy(entry.pos, cur.pos, sizeof(cur.pos));
                std::memcpy(entry.scale, cur.scale, sizeof(cur.scale));

                if (!movedOrRotated) {
                    continue;
                }

                std::ostringstream addrOss;
                addrOss << "0x" << std::hex << std::nouppercase << std::setw(14) << std::setfill('0') << entry.address;

                rows.push_back({
                    addrOss.str(),
                    fmtFloat(entry.pos[0]),
                    fmtFloat(entry.pos[1]),
                    fmtFloat(entry.pos[2]),
                    fmtFloat(entry.scale[0]),
                    fmtFloat(entry.scale[1]),
                    fmtFloat(entry.scale[2]),
                    fmtFloat(entry.rot[0]),
                    fmtFloat(entry.rot[1]),
                    fmtFloat(entry.rot[2]),
                    fmtFloat(entry.rot[3]),
                });
            }

            if (!poisonedBatches.empty()) {
                for (auto& entry : batchTable) {
                    if (poisonedBatches.find(entry.batchId) != poisonedBatches.end()) {
                        entry.active = false;
                        entry.badTicks = maxBad;
                        rejectedAddresses.insert(entry.address);
                    }
                }
            }

            hasPrevSample = true;

            batchTable.erase(
                std::remove_if(batchTable.begin(), batchTable.end(),
                    [&](const TransformBatchEntry& e) {
                        const bool drop = e.badTicks >= maxBad;
                        if (drop) {
                            scaleViolations.erase(e.address);
                        }
                        return drop;
                    }),
                batchTable.end());

            bool clearedIdle = false;
            if (!rows.empty()) {
                ticksWithoutMotion = 0;
            } else if (!batchTable.empty()) {
                ++ticksWithoutMotion;
                if (ticksWithoutMotion >= kMaxIdleTicks) {
                    batchTable.clear();
                    scaleViolations.clear();
                    ticksWithoutMotion = 0;
                    clearedIdle = true;
                }
            }

            status.matchesFound.store(batchTable.size(), std::memory_order_relaxed);

            if (!ttyChannel.empty()) {
                std::string title = "Transform Watch | Tick: " + std::to_string(tick) +
                                    " | Tracked: " + std::to_string(batchTable.size());
                if (rescanningNow) {
                    title += " | Rescan Done (+" + std::to_string(newlyAdded) + ")";
                }
                if (clearedIdle) {
                    title += " | Idle 60 ticks: cleared";
                }

                Printer::TableSpec spec{
                    title,
                    "(No moving/rotating transform candidates)",
                    {
                        {"Address", 16, Printer::Align::Left},
                        {"PosX",     8, Printer::Align::Right},
                        {"PosY",     8, Printer::Align::Right},
                        {"PosZ",     8, Printer::Align::Right},
                        {"ScaleX",   8, Printer::Align::Right},
                        {"ScaleY",   8, Printer::Align::Right},
                        {"ScaleZ",   8, Printer::Align::Right},
                        {"RotX",     8, Printer::Align::Right},
                        {"RotY",     8, Printer::Align::Right},
                        {"RotZ",     8, Printer::Align::Right},
                        {"RotW",     8, Printer::Align::Right},
                    },
                    0
                };
                Printer::WriteTableToTty(ttyChannel, spec, rows);
            }

            Sleep(cfg.intervalMs);
        }

        status.running.store(false, std::memory_order_release);
    } //\ MonitorTransformSignatureWorker
        
    bool StartTransformSignatureMonitor(
        HANDLE hProcess,
        std::vector<TransformSignatureMatch> candidates,
        TransformScanStatus& status,
        const std::string& ttyChannel,
        DWORD intervalMs) {
        if (!hProcess || hProcess == INVALID_HANDLE_VALUE || candidates.empty()) {
            return false;
        }

        StopTransformSignatureMonitor(status);

        status.cancelRequested.store(false, std::memory_order_relaxed);
        status.regionsScanned.store(0, std::memory_order_relaxed);
        status.bytesScanned.store(0, std::memory_order_relaxed);
        status.matchesFound.store(candidates.size(), std::memory_order_relaxed);
        status.running.store(true, std::memory_order_release);

        try {
            std::lock_guard<std::mutex> lock(g_stxMTX);
            g_stxTHRD = std::thread([hProcess,
                                    movedCandidates = std::move(candidates),
                                    &status,
                                    ttyChannel,
                                    intervalMs]() mutable {
                MonitorTransformSignatureWorker(
                    hProcess, std::move(movedCandidates), status, ttyChannel, intervalMs);
            });
        } catch (...) {
            status.running.store(false, std::memory_order_release);
            return false;
        }
        return true;
    } //\ StartTransformSignatureMonitor

    void StopTransformSignatureMonitor(TransformScanStatus& status) {
        status.cancelRequested.store(true, std::memory_order_release);

        std::thread workerToJoin;
        {
            std::lock_guard<std::mutex> lock(g_stxMTX);
            if (g_stxTHRD.joinable()) {
                workerToJoin = std::move(g_stxTHRD);
            }
        }

        if (workerToJoin.joinable()) {
            workerToJoin.join();
        }

        status.running.store(false, std::memory_order_release);
    } //\ StopTransformSignatureMonitor

} //\ ProcessHelper