#pragma once
#include <windows.h>
#include <string>
#include <string>
#include <vector>
#include <chrono>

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
    
}