#pragma once

#include <winsock2.h>
#include <windows.h>
#include <vector>
#include <string>
#include <optional>
#include <cstdint>

namespace Conjure {

    struct RangeRecord {
        uintptr_t startAddress;
        uintptr_t endAddress;
        SIZE_T size;
    }; //\ RangeRecord

    struct RegisterMatch {
        std::string regName;
        uintptr_t regValue;
        uintptr_t targetAddress;
        ptrdiff_t offset;
        std::string expression;
    }; //\ RegisterMatch

    struct PointerScanMatch {
        std::string mode;          // "DIRECT" or "NEAR_1000B"
        std::string moduleName;    // e.g., "game.exe" or "unityplayer.dll"
        uintptr_t pointerAddress;  // Address in static module memory holding the pointer
        uintptr_t moduleOffset;    // pointerAddress - moduleBase
        uintptr_t pointedValue;    // Value stored at pointerAddress (heap/target address)
        uintptr_t targetAddress;   // Float address passed to pointer_scan
        ptrdiff_t deltaFromTarget; // targetAddress - pointedValue
    }; //\ PointerScanMatch

    struct KeyedAddressRecord {
        std::string hexKey;          // Unique hex key, e.g. "1f8a9c02"
        uintptr_t targetAddress = 0; // Captured live float address
        std::string moduleName;      // Static module name if resolved (e.g. "game.exe")
        uintptr_t moduleOffset = 0;  // Static offset from module base (pointerAddress - moduleBase)
        ptrdiff_t ptrDelta = 0;      // targetAddress - pointedValue
        bool hasStaticChain = false; // True if static pointer + offset was found
        float lastKnownValue = 0.0f;
    }; //\ KeyedAddressRecord

    // Save or update an address range by key
    bool SaveRange(HANDLE hProcess, const std::string& key, uintptr_t startAddress, uintptr_t endAddress);

    // Retrieve a range record using only the key
    std::optional<RangeRecord> GetRange(const std::string& key);

    // Native NT thread scan returning detailed register match records
    std::vector<RegisterMatch> FindRegisterOffset(HANDLE hProcess, DWORD processId, uintptr_t targetAddress, int maxOffset = 0x1000);

    // searches for static pointers holding addresses within [targetAddress - 1000, targetAddress + 1000].
    std::vector<PointerScanMatch> PointerScan(HANDLE hProcess, DWORD processId, uintptr_t targetAddress, ptrdiff_t fallbackRadius = 1000);

    // Saves register match records to config/records
    bool SaveRegisterRecords(const std::string& key, const std::vector<RegisterMatch>& matches);
    bool SavePointerRecords(const std::string& label, uintptr_t targetAddress, const std::vector<PointerScanMatch>& matches);

    // Generate a unique 8-digit hex key for a target address
    std::string GenerateHexKey(uintptr_t address);

    // Save a keyed address record (with optional static pointer+offset resolution) to config/records/<key>.rec
    bool Record(HANDLE hProcess,
                DWORD processId,
                const std::string& hexKey,
                uintptr_t targetAddress,
                float currentValue = 0.0f,
                bool resolveStaticPointer = true);

    // Load a keyed address record from config/records/<key>.rec and resolve live address if possible
    std::optional<KeyedAddressRecord> Recall(HANDLE hProcess, const std::string& hexKey);

    struct SignatureRecord {
        std::string key;
        uintptr_t originalAddress = 0;
        ptrdiff_t targetOffsetInWindow = 0; // targetAddress - windowStart
        std::vector<uint8_t> bytes;         // Captured bytes around [originalAddress - 500, originalAddress + 500]
        std::vector<uint8_t> mask;          // 1 = match byte, 0 = wildcard/ignore
    }; //\ SignatureRecord

    // Captures +/-500 bytes around targetAddress, builds a signature, and saves to config/record/<key>.sig
    bool SaveSignature(HANDLE hProcess, const std::string& key, uintptr_t targetAddress, size_t radiusBytes = 500);

    // Searches process memory for the saved signature, resolves the live target address,
    // and starts a background thread streaming to ptyTarget and the connected server.
    bool PullSignature(HANDLE hProcess, DWORD processId, const std::string& key,
                     const std::string& ptyTarget, int intervalMs = 100);

    // Stops the active signature monitor thread if running
    void StopSignatureMonitor();
    bool IsSignatureMonitorRunning();
    
}