#pragma once

#include <windows.h>
#include <cstdint>
#include <string>
#include <vector>

#ifndef NT_SUCCESS
#define NT_SUCCESS(Status) (((NTSTATUS)(Status)) >= 0)
#endif

namespace Scope {

    enum class FilterMode {
        Changed,
        Unchanged,
        Increased,
        Decreased
    }; //\ FilterMode

    struct NextMatchEntry {
        uintptr_t address = 0;
        uint64_t previousValue = 0;
        uint64_t currentValue = 0;
        ULONG protect = 0;
    }; //\ NextMatchEntry

    struct NextScanResult {
        bool success = false;
        size_t previousCount = 0;
        size_t unreadableCount = 0;
        std::vector<NextMatchEntry> entries;
    }; //\ NextScanResult

    NextScanResult NextScanNative(HANDLE hProcess, FilterMode mode = FilterMode::Changed, size_t maxResults = 50000);

    bool HasActiveScopeSession();
    size_t GetScopeSessionCount();
    void ClearScopeSession();

    using pfnNtReadVirtualMemory = NTSTATUS(NTAPI*)(
        HANDLE ProcessHandle,
        PVOID BaseAddress,
        PVOID Buffer,
        SIZE_T BufferSize,
        PSIZE_T NumberOfBytesRead
    );

    using pfnNtQueryInformationProcess = NTSTATUS(NTAPI*)(
        HANDLE ProcessHandle,
        ULONG ProcessInformationClass,
        PVOID ProcessInformation,
        ULONG ProcessInformationLength,
        PULONG ReturnLength
    );

    using pfnNtQueryVirtualMemory = NTSTATUS(NTAPI*)(
        HANDLE ProcessHandle,
        PVOID BaseAddress,
        ULONG MemoryInformationClass,
        PVOID MemoryInformation,
        SIZE_T MemoryInformationLength,
        PSIZE_T ReturnLength
    );

    enum class ByteWidth : size_t {
        Bytes2 = 2,
        Bytes4 = 4,
        Bytes8 = 8
    }; //\ ByteWidth

    struct ScanOptions {
        ByteWidth width = ByteWidth::Bytes4;
        size_t stride = 0;          // 0 defaults to static_cast<size_t>(width)
        size_t maxResults = 50000;  // Safety cap against huge result sets
        bool includeExecutable = true;
        std::string searchValueLabel; // Optional display text for [value searched]
    }; //\ ScanOptions

    struct MatchEntry {
        uintptr_t address = 0;
        uint64_t rawValue = 0;      // Zero-extended little-endian bytes of width
        ULONG protect = 0;
    }; //\ MatchEntry

    struct ScanReport {
        bool success = false;
        uintptr_t pebAddress = 0;
        size_t regionsScanned = 0;
        size_t bytesScanned = 0;
        bool truncated = false;
        std::vector<MatchEntry> matches;
    }; //\ ScanReport

    // Parses decimal, 0x-hex, or float/double strings into raw little-endian bits for the given width.
    bool ParseValueForWidth(const std::string& text, ByteWidth width, uint64_t& outRawValue);

    // Scans entire readable user-space memory of hProcess using NtQueryVirtualMemory and NtReadVirtualMemory.
    ScanReport SearchProcessMemoryNative(HANDLE hProcess, uint64_t rawValue, const ScanOptions& options = {});

    std::string FormatValueFormats(uint64_t rawValue, ByteWidth width);
    ByteWidth GetScopeSessionWidth(); // Optional: so `next` knows whether to print 16, 32, or 64 bits

} // namespace Scope