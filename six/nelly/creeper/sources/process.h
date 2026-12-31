#pragma once
#include <winsock2.h>
#include <windows.h>
#include <string>
#include <vector>
#include <chrono>
#include <atomic>

struct TransformBatchConfig {
    size_t batchSize = 64;        // Matches filterall-style batching
    uint32_t maxBadTicks = 3;     // Prune after N consecutive invalid/unreadable ticks
    float zeroEpsilon = 1e-5f;    // Rejects all-zero pos / -0.0f artifacts
    bool requireUnitQuat = true;  // Rejects (0,0,0,0) and unnormalized noise
};

struct TransformBatchEntry {
    uintptr_t address = 0;
    ULONG protect = 0;
    float rot[4]{};       // x, y, z, w
    float pos[3]{};       // x, y, z
    float scale[3]{};     // x, y, z
    size_t batchId = 0;
    uint32_t hits = 0;
    uint32_t badTicks = 0;
    bool active = true;
};

struct TransformSignatureThresholds {
    float quatMin = -1.0f;
    float quatMax = 1.0f;
    float posMin  = -3000.0f;
    float posMax  = 3000.0f;
    float scaleMinExclusive = 0.0f;
    float scaleMax = 10.0f;
    size_t stride = 4;
    size_t maxMatches = 0;          // 0 = scan entire address space without early exit
    bool includeExecutable = false;
    float minPositionVelocity = 0.005f;
    float minRotDelta = 0.002f;    
    bool requireMovingOnly = true;
    bool requireRotChange = true;  
    bool requireBothPosAndRot = false;
};

struct TransformMonitorConfig {
    DWORD intervalMs = 300;
    std::chrono::milliseconds rescanPeriod{150000}; // RESCAN_PERIOD
    size_t maxTrackedCandidates = 2000;
    int maxUnreadableStrikes = 3;
};

struct TransformSignatureMatch {
    uintptr_t address = 0;
    float rot[4]{};   // x, y, z, w
    float pos[3]{};   // x, y, z
    float scale[3]{}; // x, y, z
    ULONG protect = 0;
}; //\ TransformSignatureMatch

struct TransformScanStatus {
    std::atomic<bool> running{false};
    std::atomic<bool> cancelRequested{false};
    std::atomic<size_t> regionsScanned{0};
    std::atomic<size_t> bytesScanned{0};
    std::atomic<size_t> matchesFound{0};
}; //\ TransformScanStatus

namespace ProcessHelper {

    HANDLE OpenProcessRead(DWORD processId);
    void CloseHandleNative(HANDLE hHandle);
    uintptr_t GetProcessBaseAddress(HANDLE hProcess);
    bool PrintProcessModules(HANDLE hProcess); 
    bool PrintProcessHeaps(HANDLE hProcess);
    bool ReadMemoryRange(HANDLE hProcess, uintptr_t startAddress, uintptr_t finishAddress, unsigned char* outBuffer, SIZE_T bufferSize, SIZE_T* totalBytesRead);
    bool ReadMemoryRangeFloats(HANDLE hProcess, uintptr_t address, int count, const std::string& outFilename = "");
    bool DumpToFile(const unsigned char* buffer, SIZE_T size, uintptr_t baseAddress, const std::string& filename);
    void PrintHexDump(const unsigned char* buffer, SIZE_T size, uintptr_t baseAddress);
    DWORD GetFirstThreadId(DWORD processId);
    bool StartMonitor(HANDLE hProcess, DWORD processId);
    bool StartFloatFilter(HANDLE hProcess, DWORD processId, const std::string& ptyTarget, uintptr_t startAddress, uintptr_t endAddress, int intervalMs, SIZE_T stride);
    bool StartFloatMonitor(HANDLE hProcess, DWORD processId, const std::string& ptyTarget, uintptr_t startAddress, uintptr_t endAddress, int intervalMs, SIZE_T stride);
    bool PrintProcessMemoryMap(HANDLE hProcess, const std::string& outFilename = "");
    void StopMonitor();
    void StopFloatFilter();
    void StopFloatMonitor();
    bool StartCustomPipe(const std::string& pipeName);
    bool StartFloatScan(HANDLE hProcess, DWORD processId, float minVal, float maxVal, const std::string& outFile = "", SIZE_T stride = sizeof(float));
    void StopFloatScan();
    bool StartFilterAll(HANDLE hProcess, DWORD processId, const std::string& ptyTarget, int intervalMs, SIZE_T stride);
    void StopFilterAll();
    bool IsFilterAllRunning();
    bool IsFloatFiltering();
    void SetFloatFiltering(bool active);
    void FilterAllWorker(HANDLE hProcess, DWORD processId, std::string ptyTarget, int intervalMs, SIZE_T stride);
    bool IsRefilterRunning();
    bool RefilterFilterAll(HANDLE hProcess, SIZE_T stride = sizeof(float));
    bool StartBatchMonitor(HANDLE hProcess, DWORD processId, const std::string& ptyTarget, int intervalMs, const std::vector<uintptr_t>& addresses);
    void StopBatchMonitor();
    bool IsBatchRunning();
    void ClearUserBatches();
    size_t GetFilterAllBatchCount();
    bool StartBatchSender(HANDLE hProcess, DWORD processId, size_t batchNumberOneBased, const std::string& ptyTarget, int intervalMs = 200);
    bool SetBatchSenderSlot(size_t slotOneBased, size_t* outTotalSlots = nullptr);
    void StopBatchSender();
    void ClearBatchSenderData();
    bool IsBatchSenderRunning();
    bool FindCandidateByHexKey(const std::string& hexKey, uintptr_t& outAddress, float& outCurrentValue);
    bool StartRecallFloatMonitor(HANDLE hProcess, DWORD targetPid, uintptr_t targetAddress, const std::string& ptyTarget, int intervalMs);
    void RecallFloatMonitorWorker(HANDLE hProcess, uintptr_t targetAddress, std::string ptyPath, int intervalMs);
    void StopRecallFloatMonitor();
    bool IsRecallFloatMonitorRunning();
    float GetFilterAllMaxFloatRange();
    void SetFilterAllMaxFloatRange(float maxRange);
    void SetTransformThresholds(const TransformSignatureThresholds& thresholds);
    TransformSignatureThresholds GetTransformThresholds();
    void SetTransformPosBounds(float minVal, float maxVal);
    void SetTransformScaleMax(float maxVal);
    bool StartTransformSignatureWorker(HANDLE hProcess, DWORD processId, const std::string& ptyTarget, int intervalMs);
    void StopTransformSignatureWorker(TransformScanStatus& status);
    std::vector<TransformSignatureMatch> ScanTransformSignaturesNative(HANDLE hProcess, const TransformSignatureThresholds& thresholds, TransformScanStatus* status);
    bool StartTransformSignatureMonitor( HANDLE hProcess, std::vector<TransformSignatureMatch> candidates, TransformScanStatus& status, const std::string& ttyChannel, DWORD intervalMs = 250);
    void StopTransformSignatureMonitor(TransformScanStatus& status);
    void MonitorTransformSignaturesWorker(HANDLE hProcess, DWORD processId, std::string ptyTarget, int intervalMs);
    bool IsValidTransform40(const float rot[4],
                        const float pos[3],
                        const float scale[3],
                        const TransformSignatureThresholds& t,
                        const TransformBatchConfig& cfg);
    std::vector<TransformBatchEntry> BuildTransformBatches( const std::vector<TransformSignatureMatch>& candidates, size_t batchSize = 64);
}