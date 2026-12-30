#include "command.h"
#include "process.h"
#include "network.h"
#include "conjure.h"
#include "scope.h"
#include "printer.h"

#include <iostream>
#include <sstream>
#include <vector>
#include <cstdlib>
#include <iomanip>
#include <cstring>
#include <cmath>

void CommandHandler::PrintUsage(const char* name) {
    if (strcmp(name, "nelly1") == 0) {
        std::cout << "[+] special commands:\n"
                  << " stx <tty_channel> [interval_ms] [max_matches] - Scan 40-byte transforms & start live monitor\n"
                  << " stx stop                                      - Stop the transform monitor\n"
                  << " stx status                                    - Show transform scan/monitor status\n";
    } else if (strcmp(name, "nelly2") == 0){    
        std::cout << "\n[+] Available Interactive Commands:\n"
                << " help1                                         - Show this help message\n"
                << " pipe <pipe_name>                              - Create a custom named pipe for data streaming\n"
                << " connect <IP> <Port>                           - Connect to a remote server for data streaming\n"
                << " disconnect                                    - Disconnect from the remote server\n"
                << " sendtest <num_samples>                        - Send test samples to the connected server\n"
                << " getbase                                       - Get remote process base address\n"
                << " modules                                       - List all loaded modules and base addresses\n" 
                << " readaddr <HexAddress> [Size]                  - Read specific memory address\n"
                << " readmem <StartHex> <FinishHex> [IP] [Port]    - Read memory range and dump\n"
                << " readfloat <HexAddress> [Count] [Filename]     - Read and parse memory as floats/doubles and dump\n"
                << " heaps                                         - List all heaps in the target process\n" 
                << " monitor pty<n>                                - Stream floating registers live to PTY target (e.g. monitor pty1)\n"
                << " stopmonitor                                   - Stop the floating register monitor\n"
                << " floats <pty target> <start_address> <end_address> [interval_ms] [stride] \n  - Monitor a memory range for float values and log to file\n"
                << " maxfloatrange <max_float>                     - Set the maximum float range for filterall and refilter operations\n"
                << " filter <pty target> <start_address> <end_address> [interval_ms] [stride] \n  - Filter a memory range for float values and log to file\n"
                << " filterall <pty target> [interval_ms] [stride] \n  - Continuously filter the entire process memory for float values and log to file\n"
                << " refilter <stride>                             - Refilter the entire process memory for float values and log to file\n"
                << " stopfloats                                    - Stop the float range monitor\n"
                << " stopfilter                                    - Stop the float filter\n"
                << " stopfilterall                                 - Stop the continuous float filter\n"
                << " scanfloat <min_float> <max_float> [output_file] [stride] \n  - Scan entire user-space memory for floats in range\n"
                << " pid <NewPID>                                  - Switch to a different target PID\n"
                << " memmap [Filename]                             - Print memory map of the target process and optionally save to file\n"
                << " save <key> <start_hex> <end_hex>              - Save an address range to the central registry by key\n"
                << " getrange <key>                                - Retrieve a saved address range by key\n"
                << " findreg <hex_address_or_key>                  - Find register offsets pointing to a specific address\n"
                << " ptr <hex_address_or_key>                      - Scan for static pointers pointing to a specific address\n"
                << " slot <slot_number> <pty_target> [interval_ms] - Start sending a saved slot of addresses to the PTY target\n"
                << " batch <batch_number> <pty_target> [interval_ms] \n   - Start sending a saved batch of addresses to the PTY target\n"
                << " stopbatch                                     - Stop the batch sender\n"
                << " batchclear                                    - Clear all saved batches from memory\n"
                << " rec <hex_key>                                 - Save a keyed address record to config/records/<key>.rec\n"
                << " recall                                        - Start the recall float monitor\n"
                << " stoprecall                                    - Stop the recall float monitor\n"
                << " sigsave <key> <hex_address>                   - Save a signature of bytes around a target address to config/records/<key>.sig\n"
                << " sigpull <key> <pty_target> [interval_ms]      - Pull a saved signature and start monitoring the live address\n"
                << " stopsig                                       - Stop the signature monitor\n"
                << " scope <2|4|8> <value> <stride> [max_results] [include_executable] \n  - Scan entire user-space memory for a specific value\n"
                << " exit                                          - Close handle and exit session\n\n";
        }
}

int CommandHandler::StartInteractiveShell(DWORD targetPid) {
    
    //\ INITIALIZATION 

    std::cout << "[*] Attaching to target PID " << targetPid << "...\n";
    HANDLE hProcess = ProcessHelper::OpenProcessRead(targetPid);
    
    if (!hProcess) {
        std::cerr << "[-] Failed to open process PID " << targetPid << ". Ensure it exists and you have permissions.\n";
        return 1;
    }

    std::cout << "[+] Successfully attached! Type 'help' for available commands.\n";

    std::string line;
    while (true) {
  
        //\ get command 
        std::cout << "nelly[PID:" << targetPid << "]> ";
        if (!std::getline(std::cin, line)) break;
        if (line.empty()) continue;

        // Parse line into arguments
        std::stringstream ss(line);
        std::string cmd;
        ss >> cmd;

        std::vector<std::string> args;
        std::string arg;
        while (ss >> arg) {
            args.push_back(arg);
        }

        if (cmd == "exit") {
            std::cout << "[*] Closing handle and exiting...\n";
            break;
        } 
        else if (cmd == "help" ) {
            PrintUsage("nelly1");
        }
        else if (cmd == "help1" || cmd == "?") {
            PrintUsage("nelly2");
        }
        else if (cmd == "pid") {
            if (args.empty()) {
                std::cout << "[!] Current PID: " << targetPid << "\n";
                continue;
            }
            DWORD newPid = static_cast<DWORD>(std::stoul(args[0]));
            std::cout << "[*] Switching to PID " << newPid << "...\n";
            
            ProcessHelper::CloseHandleNative(hProcess);
            hProcess = ProcessHelper::OpenProcessRead(newPid);
            
            if (hProcess) {
                targetPid = newPid;
                std::cout << "[+] Successfully attached to new PID.\n";
            } else {
                std::cerr << "[-] Failed to attach to PID " << newPid << ". Session closing.\n";
                break;
            }
        }
        else if (cmd == "getbase") {
            uintptr_t baseAddr = ProcessHelper::GetProcessBaseAddress(hProcess);
            if (baseAddr) {
                std::cout << "[+] Process Base Address: 0x" << std::hex << baseAddr << std::dec << "\n";
            } else {
                std::cerr << "[-] Could not resolve process base address via PEB.\n";
            }
        }
        else if (cmd == "readaddr") {
            if (args.empty()) {
                std::cout << "[!] Usage: readaddr <HexAddress> [Size]\n";
                continue;
            }

            uintptr_t address = std::strtoull(args[0].c_str(), nullptr, 0);
            SIZE_T size = (args.size() >= 2) ? static_cast<SIZE_T>(std::stoul(args[1])) : 16;

            unsigned char* buffer = new unsigned char[size]();
            SIZE_T bytesRead = 0;

            std::cout << "[*] Reading " << size << " bytes from 0x" << std::hex << address << std::dec << "...\n";
            if (ProcessHelper::ReadMemoryRange(hProcess, address, address + size, buffer, size, &bytesRead)) {
                std::cout << "[+] Successfully read " << bytesRead << " bytes:\n";
                ProcessHelper::PrintHexDump(buffer, bytesRead, address);
            } else {
                std::cerr << "[-] Read failed.\n";
            }
            delete[] buffer;
        }
        else if (cmd == "readmem") {
            if (args.size() < 2) {
                std::cout << "[!] Usage: readmem <StartHex> <FinishHex> [IP] [Port]\n";
                continue;
            }

            uintptr_t startAddress = std::strtoull(args[0].c_str(), nullptr, 0);
            uintptr_t finishAddress = std::strtoull(args[1].c_str(), nullptr, 0);

            if (finishAddress <= startAddress) {
                std::cerr << "[-] Error: Finish address must be greater than start address.\n";
                continue;
            }

            SIZE_T rangeSize = finishAddress - startAddress;
            unsigned char* memoryBuffer = new unsigned char[rangeSize]();
            SIZE_T bytesRead = 0;

            std::cout << "[*] Dumping memory range 0x" << std::hex << startAddress 
                      << " to 0x" << finishAddress << std::dec << "...\n";

            if (ProcessHelper::ReadMemoryRange(hProcess, startAddress, finishAddress, memoryBuffer, rangeSize, &bytesRead)) {
                std::cout << "[+] Read " << bytesRead << " bytes.\n";
                ProcessHelper::DumpToFile(memoryBuffer, bytesRead, startAddress, "dump");
                std::cout << "[+] Saved output to file 'dump'.\n";

                if (args.size() >= 4) {
                    std::string ip = args[2];
                    int port = std::stoi(args[3]);
                    std::cout << "[*] Connecting to " << ip << ":" << port << " to send dump...\n";

                    NetworkClient client;
                    if (client.Initialize() && client.ConnectToServer(ip, port)) {
                        client.SendData(memoryBuffer, bytesRead);
                        std::cout << "[+] Dump sent over network successfully.\n";
                        client.Close();
                    } else {
                        std::cerr << "[-] Network transmission failed.\n";
                    }
                }
            } else {
                std::cerr << "[-] Memory range read failed.\n";
            }
            delete[] memoryBuffer;
        }
        else if (cmd == "modules") {
            ProcessHelper::PrintProcessModules(hProcess);
        } else if (cmd == "stx") {
            if (!hProcess || hProcess == INVALID_HANDLE_VALUE) {
                std::cout << "[-] No target process attached.\n";
                continue;
            }

            static TransformScanStatus s_transformStatus;

            if (!args.empty() && args[0] == "stop") {
                ProcessHelper::StopTransformSignatureMonitor(s_transformStatus);
                std::cout << "[+] Transform monitor stopped.\n";
                continue;
            }

            if (!args.empty() && args[0] == "status") {
                std::cout << "[*] Transform monitor running: "
                          << (s_transformStatus.running.load(std::memory_order_acquire) ? "yes" : "no")
                          << " | regions: " << s_transformStatus.regionsScanned.load(std::memory_order_relaxed)
                          << " | bytes: " << s_transformStatus.bytesScanned.load(std::memory_order_relaxed)
                          << " | matches: " << s_transformStatus.matchesFound.load(std::memory_order_relaxed)
                          << "\n";
                continue;
            }

            if (args.empty()) {
                std::cout << "[-] Usage: stx <tty_channel> [interval_ms] [max_matches]\n"
                          << "           stx stop\n"
                          << "           stx status\n"
                          << "    Example: stx tty1 250 1000\n";
                continue;
            }

            const std::string ttyChannel = args[0];
            DWORD intervalMs = 250;
            size_t maxMatches = 1000;

            try {
                if (args.size() >= 2) {
                    intervalMs = static_cast<DWORD>(std::stoul(args[1]));
                    if (intervalMs < 10) intervalMs = 10;
                }
                if (args.size() >= 3) {
                    maxMatches = static_cast<size_t>(std::stoull(args[2]));
                }
            } catch (...) {
                std::cout << "[-] Invalid numeric argument for interval_ms or max_matches.\n";
                continue;
            }

            TransformSignatureThresholds thresholds = ProcessHelper::GetTransformThresholds();
            thresholds.maxMatches = maxMatches;

            std::cout << "[*] Scanning for 40-byte transform signatures (max=" << maxMatches << ")...\n" << std::flush;
            auto matches = ProcessHelper::ScanTransformSignaturesNative(hProcess, thresholds, &s_transformStatus);

            if (matches.empty()) {
                std::cout << "[-] No matching transform signatures found.\n";
                continue;
            }

            std::cout << "[+] Found " << matches.size() << " candidate(s). Starting live monitor on "
                      << ttyChannel << " (interval=" << intervalMs << "ms)...\n";

            if (!ProcessHelper::StartTransformSignatureMonitor(
                    hProcess, std::move(matches), s_transformStatus, ttyChannel, intervalMs)) {
                std::cout << "[-] Failed to start transform signature monitor.\n";
            }
        } //\ stx
        else if (cmd == "heaps") {
            ProcessHelper::PrintProcessHeaps(hProcess);
        }
        else if (cmd == "readfloat") {
            if (args.empty()) {
                std::cout << "[!] Usage: readfloat <HexAddress> [count] [filename]\n";
                continue;
            }

            uintptr_t address = std::strtoull(args[0].c_str(), nullptr, 0);
            int count = (args.size() >= 2) ? std::stoi(args[1]) : 4;
            std::string filename = (args.size() >= 3) ? args[2] : "";

            if (!ProcessHelper::ReadMemoryRangeFloats(hProcess, address, count, filename)) {
                std::cerr << "[-] Failed to read or parse floating-point memory.\n";
            }
        }
        else if (cmd == "monitor") {
            if (!hProcess || hProcess == INVALID_HANDLE_VALUE) {
                std::cout << "[!] No active process attached. Open a process first.\n";
                continue;
            }
            // Launch the background floating register monitor on the current process and PID
            ProcessHelper::StartMonitor(hProcess, targetPid);
        }
        else if (cmd == "memmap") {
            std::string filename = "";
            if (!args.empty()) {
                filename = args[0]; // Optional custom filename passed by user
            }
            ProcessHelper::PrintProcessMemoryMap(hProcess, filename);
        }
        else if (cmd == "stopmonitor") {
            ProcessHelper::StopMonitor();
        }
        else if (cmd == "floats" || cmd == "monitorfloats") {
            if (args.size() < 3) {
                std::cout << "[-] Usage: floats <pty_num|/dev/ptyN> <start_hex> <end_hex> [interval_ms] [stride]\n";
                std::cout << "    Example: floats /dev/pty3 0x22e3002a6d0 0x22e3002a900 100 4\n";
                std::cout << "    Example: floats 3 0x22e3002a6d0 0x22e3002a900 100 4\n";
                continue;
            }

            std::string ptyTarget = args[0];
            std::string startHex = args[1];
            std::string endHex = args[2];
            int intervalMs = 100;
            SIZE_T stride = sizeof(float);

            if (args.size() >= 4) {
                try {
                    intervalMs = std::stoi(args[3]);
                    if (intervalMs < 10) intervalMs = 10;
                } catch (const std::exception&) {
                    std::cout << "[-] Invalid interval_ms format.\n";
                    continue;
                }
            }

            if (args.size() >= 5) {
                try {
                    stride = static_cast<SIZE_T>(std::stoull(args[4]));
                    if (stride == 0) stride = sizeof(float);
                } catch (const std::exception&) {
                    std::cout << "[-] Invalid stride format.\n";
                    continue;
                }
            }

            if (ptyTarget.find("/dev/") != 0) {
                ptyTarget = "/dev/pty" + ptyTarget;
            }

            uintptr_t startAddr = 0;
            uintptr_t endAddr = 0;
            try {
                startAddr = std::stoull(startHex, nullptr, 16);
                endAddr = std::stoull(endHex, nullptr, 16);
            } catch (const std::exception&) {
                std::cout << "[-] Invalid hex address format.\n";
                continue;
            }

            if (endAddr <= startAddr) {
                std::cout << "[-] End address must be greater than start address.\n";
                continue;
            }

            ProcessHelper::StartFloatMonitor(hProcess, targetPid, ptyTarget, startAddr, endAddr, intervalMs, stride);
        }
        else if (cmd == "stopfloats") {
            ProcessHelper::StopFloatMonitor();
        }
        else if (cmd == "filter" || cmd == "filterfloats") {
            if (args.size() < 3) {
                std::cout << "[-] Usage: floatfilter <pty_num|/dev/ptyN> <start_hex> <end_hex> [interval_ms] [stride]\n";
                std::cout << "    Example: floatfilter 3 0x1FF3002A6D0 0x1FF3002A800 100 4\n";
                continue;
            }

            std::string ptyTarget = args[0];
            std::string startHex = args[1];
            std::string endHex = args[2];
            int intervalMs = 100;
            SIZE_T stride = sizeof(float);

            if (args.size() >= 4) {
                try {
                    intervalMs = std::stoi(args[3]);
                    if (intervalMs < 10) intervalMs = 10;
                } catch (const std::exception&) {
                    std::cout << "[-] Invalid interval_ms format.\n";
                    continue;
                }
            }

            if (args.size() >= 5) {
                try {
                    stride = static_cast<SIZE_T>(std::stoull(args[4]));
                    if (stride == 0) stride = sizeof(float);
                } catch (const std::exception&) {
                    std::cout << "[-] Invalid stride format.\n";
                    continue;
                }
            }

            if (ptyTarget.find("/dev/") != 0) {
                ptyTarget = "/dev/pty" + ptyTarget;
            }

            uintptr_t startAddr = 0;
            uintptr_t endAddr = 0;
            try {
                startAddr = std::stoull(startHex, nullptr, 16);
                endAddr = std::stoull(endHex, nullptr, 16);
            } catch (const std::exception&) {
                std::cout << "[-] Invalid hex address format.\n";
                continue;
            }

            if (endAddr <= startAddr) {
                std::cout << "[-] End address must be greater than start address.\n";
                continue;
            }

            ProcessHelper::StartFloatFilter(hProcess, targetPid, ptyTarget, startAddr, endAddr, intervalMs, stride);
        }
        else if (cmd == "stopfilter") {
            ProcessHelper::StopFloatFilter();
        }
        else if (cmd == "pipe") {
                if (args.empty()) {
                    std::cout << "[!] Usage: pipe <pipe_name>\n"
                              << "    Example: pipe floats_alpha\n";
                    continue;
                }
                std::string pipeName = args[0];
                ProcessHelper::StartCustomPipe(pipeName);
        }
        else if (cmd == "scanfloat") {
            if (args.size() < 2) {
                std::cout << "[-] Usage: scanfloat <min_float> <max_float> [output_file] [stride]\n";
                std::cout << "    Example: scanfloat 99.5 100.5\n";
                std::cout << "    Example: scanfloat -500.0 500.0 scan_results.csv 4\n";
                continue;
            }

            float minVal = 0.0f;
            float maxVal = 0.0f;
            std::string outFile = (args.size() >= 3) ? args[2] : "";
            SIZE_T stride = sizeof(float);

            try {
                minVal = std::stof(args[0]);
                maxVal = std::stof(args[1]);
                if (args.size() >= 4) {
                    stride = static_cast<SIZE_T>(std::stoull(args[3]));
                }
            } catch (const std::exception&) {
                std::cout << "[-] Invalid numeric argument format.\n";
                continue;
            }

            ProcessHelper::StartFloatScan(hProcess, targetPid, minVal, maxVal, outFile, stride);
        }
        else if (cmd == "stopscan") {
            ProcessHelper::StopFloatScan();
        }
        else if (cmd == "save") {
            if (args.size() < 3) {
                std::cout << "[-] Usage: save <key> <start_hex> <end_hex>\n";
                std::cout << "    Example: save player_pos 0x1FF3002A6D0 0x1FF3002A800\n";
                continue;
            }

            std::string key = args[0];
            uintptr_t startAddr = 0;
            uintptr_t endAddr = 0;

            try {
                startAddr = std::stoull(args[1], nullptr, 16);
                endAddr = std::stoull(args[2], nullptr, 16);
            } catch (const std::exception&) {
                std::cout << "[-] Invalid hex address format.\n";
                continue;
            }

            Conjure::SaveRange(hProcess, key, startAddr, endAddr);
        }
        else if (cmd == "getrange") {
            if (args.empty()) {
                std::cout << "[-] Usage: getrange <key>\n";
                std::cout << "    Example: getrange player_pos\n";
                continue;
            }

            std::string key = args[0];
            auto record = Conjure::GetRange(key);
            if (record.has_value()) {
                std::cout << "[+] Found Range for Key [" << key << "]:\n";
                std::cout << "    Start : 0x" << std::hex << std::setw(12) << std::setfill('0') << record->startAddress << "\n";
                std::cout << "    End   : 0x" << std::setw(12) << std::setfill('0') << record->endAddress << "\n";
                std::cout << "    Size  : " << std::dec << record->size << " bytes\n" << std::flush;
            } else {
                std::cout << "[-] Key '" << key << "' not found in central registry.\n";
            }
        }
        else if (cmd == "findreg") {
            if (args.empty()) {
                std::cout << "[-] Usage: findreg <hex_address_or_key>\n";
                std::cout << "    Example: findreg 0x1FF3002A6D0   (or findreg player_pos)\n";
                continue;
            }

            uintptr_t targetAddr = 0;
            std::string inputKey = args[0];

            if (inputKey.rfind("0x", 0) == 0 || inputKey.rfind("0X", 0) == 0) {
                try {
                    targetAddr = std::stoull(inputKey, nullptr, 16);
                } catch (...) {
                    std::cout << "[-] Invalid hex address format.\n";
                    continue;
                }
            } else {
                auto record = Conjure::GetRange(inputKey);
                if (record.has_value()) {
                    targetAddr = record->startAddress;
                    std::cout << "[*] Resolved key [" << inputKey << "] to base address 0x" << std::hex << targetAddr << std::dec << "\n";
                } else {
                    try {
                        targetAddr = std::stoull(inputKey, nullptr, 16);
                    } catch (...) {
                        std::cout << "[-] Key not found and invalid hex format.\n";
                        continue;
                    }
                }
            }

            std::cout << "[*] Scanning thread contexts (via NT) on PID " << targetPid << " for pointers to 0x" << std::hex << targetAddr << std::dec << "...\n";
            auto matches = Conjure::FindRegisterOffset(hProcess, targetPid, targetAddr);

            if (matches.empty()) {
                std::cout << "[-] No active thread registers point within range of this address right now.\n";
            } else {
                std::cout << "[+] Found matching register expressions:\n";
                for (const auto& m : matches) {
                    std::cout << "    -> " << std::left << std::setw(12) << m.expression 
                              << " | Reg Address (Val): 0x" << std::hex << std::setw(12) << std::setfill('0') << m.regValue 
                              << std::dec << std::setfill(' ') << "\n";
                }
                // Save records to config/records
                Conjure::SaveRegisterRecords(inputKey, matches);
            }
            std::cout << std::flush;
        }
        else if (cmd == "ptr") {
            if (args.empty()) {
                std::cout << "[-] Usage: ptr <hex_address_or_key> [fallback_radius]\n";
                std::cout << "    Example: ptr 0x0223a002afd0 4096\n";
                continue;
            }

            uintptr_t targetAddr = 0;
            std::string label = args[0];

            auto record = Conjure::GetRange(label);
            if (record.has_value()) {
                targetAddr = record->startAddress;
                std::cout << "[*] Resolved key [" << label << "] -> 0x" << std::hex << targetAddr << std::dec << "\n";
            } else {
                try {
                    targetAddr = std::stoull(label, nullptr, 16);
                } catch (const std::exception&) {
                    std::cout << "[-] Invalid hex address or unknown registry key.\n";
                    continue;
                }
            }

            ptrdiff_t fallbackRadius = 1000;
            bool customRadiusProvided = false;

            if (args.size() >= 2) {
                try {
                    int base = (args[1].rfind("0x", 0) == 0 || args[1].rfind("0X", 0) == 0) ? 16 : 10;
                    unsigned long long parsed = std::stoull(args[1], nullptr, base);
                    fallbackRadius = static_cast<ptrdiff_t>(parsed);
                    customRadiusProvided = true;
                } catch (const std::exception&) {
                    std::cout << "[-] Invalid fallback radius format (use decimal or 0x hex).\n";
                    continue;
                }
            }

            std::cout << "[*] Running static pointer scan for 0x" << std::hex << targetAddr
                      << std::dec << " (fallback +/-" << fallbackRadius << " bytes)...\n";

            auto matches = Conjure::PointerScan(hProcess, targetPid, targetAddr, fallbackRadius);

            // If no custom radius was given and 1000 bytes came up empty, let the user enter one
            if (matches.empty() && !customRadiusProvided) {
                std::cout << "[-] No matches within +/-" << fallbackRadius << " bytes.\n"
                          << "[?] Enter custom fallback radius (or 0 to cancel): " << std::flush;

                std::string radiusInput;
                if (std::getline(std::cin, radiusInput) && !radiusInput.empty()) {
                    try {
                        int base = (radiusInput.rfind("0x", 0) == 0 || radiusInput.rfind("0X", 0) == 0) ? 16 : 10;
                        unsigned long long retryVal = std::stoull(radiusInput, nullptr, base);
                        if (retryVal > 0) {
                            fallbackRadius = static_cast<ptrdiff_t>(retryVal);
                            std::cout << "[*] Retrying static pointer scan with fallback +/-"
                                      << fallbackRadius << " bytes...\n";
                            matches = Conjure::PointerScan(hProcess, targetPid, targetAddr, fallbackRadius);
                        }
                    } catch (const std::exception&) {
                        std::cout << "[-] Invalid radius input; skipping retry.\n";
                    }
                }
            }

            if (matches.empty()) {
                std::cout << "[-] No static module pointers found directly or within +/-"
                          << fallbackRadius << " bytes.\n";
            } else {
                std::cout << "[+] Found " << matches.size() << " static pointer match(es):\n";
                for (const auto& m : matches) {
                    std::cout << "    [" << m.mode << "] "
                              << m.moduleName << "+0x" << std::hex << m.moduleOffset
                              << " (0x" << m.pointerAddress << ") -> val 0x" << m.pointedValue
                              << " | delta: " << (m.deltaFromTarget >= 0 ? "+" : "-") << "0x"
                              << (m.deltaFromTarget >= 0 ? m.deltaFromTarget : -m.deltaFromTarget)
                              << std::dec << "\n";
                }
                Conjure::SavePointerRecords(label, targetAddr, matches);
            }
            std::cout << std::flush;
        } //\ ptr
        else if (cmd == "connect") {
            if (args.size() < 2) {
                std::cout << "[-] Usage: connect <ip> <port>\n";
                continue;
            }

            int port = 0;
            try {
                port = std::stoi(args[1]);
            } catch (...) {
                std::cout << "[-] Invalid port number.\n";
                continue;
            }

            std::cout << "[*] Starting connection thread to " << args[0] << ":" << port << "...\n" << std::flush;
            StartConnectAsync(args[0], port);
        }
        else if (cmd == "disconnect") {
            DisconnectServer();
            std::cout << "[+] Network connection closed.\n" << std::flush;
        }
        else if (cmd == "sendtest") {
            if (args.empty()) {
                std::cout << "[-] Usage: sendtest <num_samples>\n";
                std::cout << "    Example: test 20\n";
                continue;
            }

            int count = 0;
            try {
                size_t parsedIdx = 0;
                count = std::stoi(args[0], &parsedIdx);
                if (parsedIdx != args[0].size()) {
                    std::cout << "[-] Invalid sample count: '" << args[0] << "'.\n";
                    continue;
                }
            } catch (...) {
                std::cout << "[-] Invalid sample count: '" << args[0] << "'.\n";
                continue;
            }

            // SendTestSamples checks IsServerConnected() / g_netClient.IsConnected()
            // and prints a status or error line directly.
            SendTestSamples(count);
        } //\ test
        else if (cmd == "filterall") {
            if (args.empty()) {
                std::cout << "[-] Usage: filterall <pty target> [interval_ms] [stride]\n";
                std::cout << "    Example: filterall pty1 150 4\n";
                continue;
            }

            if (ProcessHelper::IsFilterAllRunning()) {
                std::cout << "[-] filterall is already running. Run 'stopfilter' first.\n";
                continue;
            }

            if (ProcessHelper::IsFloatFiltering()) {
                std::cout << "[-] Range float filter is already running. Run 'stopfilter' first.\n";
                continue;
            }

            std::string ptyTarget = args[0];
            int intervalMs = 200;
            SIZE_T stride = sizeof(float);

            try {
                if (args.size() >= 2) {
                    size_t idx = 0;
                    intervalMs = std::stoi(args[1], &idx);
                    if (idx != args[1].size() || intervalMs <= 0) {
                        std::cout << "[-] Invalid interval_ms: '" << args[1] << "'.\n";
                        continue;
                    }
                }
                if (args.size() >= 3) {
                    size_t idx = 0;
                    stride = static_cast<SIZE_T>(std::stoull(args[2], &idx, 0));
                    if (idx != args[2].size() || stride < sizeof(float)) {
                        std::cout << "[-] Invalid stride (must be at least 4 bytes): '" << args[2] << "'.\n";
                        continue;
                    }
                }
            } catch (...) {
                std::cout << "[-] Invalid interval_ms or stride value.\n";
                continue;
            }

            if (!ProcessHelper::StartFilterAll(hProcess, targetPid, ptyTarget, intervalMs, stride)) {
                std::cout << "[-] Failed to start filterall worker.\n";
            }
        }
        else if (cmd == "stopfilter" || cmd == "stopfilterall") {
            ProcessHelper::SetFloatFiltering(false);
            ProcessHelper::StopFilterAll();
            std::cout << "[+] Filter stop requested.\n" << std::flush;
        }
        else if (cmd == "refilter") {
            if (!ProcessHelper::IsFilterAllRunning()) {
                std::cout << "[-] filterall is not running. Start 'filterall' first.\n";
                continue;
            }

            if (ProcessHelper::IsRefilterRunning()) {
                std::cout << "[-] A refilter scan is already running on a background thread.\n";
                continue;
            }

            SIZE_T stride = 0;
            if (!args.empty()) {
                try {
                    size_t idx = 0;
                    stride = static_cast<SIZE_T>(std::stoull(args[0], &idx, 0));
                    if (idx != args[0].size() || stride < sizeof(float)) {
                        std::cout << "[-] Invalid stride (must be at least 4 bytes): '" << args[0] << "'.\n";
                        continue;
                    }
                } catch (...) {
                    std::cout << "[-] Invalid stride value.\n";
                    continue;
                }
            }

            if (!ProcessHelper::RefilterFilterAll(hProcess, stride)) {
                std::cout << "[-] Failed to launch background refilter thread.\n";
            }
        } else if (cmd == "batch") {
            if (args.size() < 2) {
                std::cout << "[-] Usage: batch <1..N> <pty target> [interval_ms]\n";
                continue;
            }

            size_t batchNum = 0;
            try {
                size_t idx = 0;
                batchNum = static_cast<size_t>(std::stoull(args[0], &idx, 10));
                if (idx != args[0].size() || batchNum == 0) {
                    std::cout << "[-] Invalid batch number (must be 1..N): '" << args[0] << "'.\n";
                    continue;
                }
            } catch (...) {
                std::cout << "[-] Invalid batch number: '" << args[0] << "'.\n";
                continue;
            }

            std::string ptyTarget = args[1];
            int intervalMs = 200;
            if (args.size() >= 3) {
                try {
                    intervalMs = std::stoi(args[2]);
                    if (intervalMs <= 0) intervalMs = 200;
                } catch (...) {
                    std::cout << "[-] Invalid interval_ms: '" << args[2] << "'.\n";
                    continue;
                }
            }

            size_t available = ProcessHelper::GetFilterAllBatchCount();
            if (available == 0) {
                std::cout << "[-] No batches available from filterall yet. Run 'filterall' first.\n";
                continue;
            }
            if (batchNum > available) {
                std::cout << "[-] Batch #" << batchNum << " out of range (1.." << available << ").\n";
                continue;
            }

            if (!ProcessHelper::StartBatchSender(hProcess, targetPid, batchNum, ptyTarget, intervalMs)) {
                std::cout << "[-] Failed to start batch sender for batch #" << batchNum << ".\n";
            }
        }
        else if (cmd == "batchstop") {
            ProcessHelper::StopBatchSender();
        }
        else if (cmd == "batchclear") {
            ProcessHelper::ClearBatchSenderData();
        } else if (cmd == "slot") {
                    std::istringstream slotStream(line);
                    std::string verb, arg;
                    if (!(slotStream >> verb >> arg)) {
                        std::cout << "Usage: slot <1..N | latest>\n";
                        continue;
                    }

                    size_t totalSlots = 0;
                    if (arg == "latest" || arg == "last" || arg == "0") {
                        if (!ProcessHelper::SetBatchSenderSlot(0, &totalSlots)) {
                            std::cout << "[-] No active server batch slots available.\n";
                        } else {
                            std::cout << "[+] Switched batch view to latest slot (#" << totalSlots << " of " << totalSlots << ").\n";
                        }
                    } else {
                        size_t targetSlot = 0;
                        try {
                            targetSlot = static_cast<size_t>(std::stoull(arg));
                        } catch (...) {
                            std::cout << "[-] Invalid slot number: " << arg << "\n";
                            continue;
                        }

                        if (targetSlot == 0) {
                            std::cout << "[-] Slot index is 1-based (use 1..N or 'latest').\n";
                            continue;
                        }

                        if (!ProcessHelper::SetBatchSenderSlot(targetSlot, &totalSlots)) {
                            if (totalSlots == 0) {
                                std::cout << "[-] No active server batch slots available.\n";
                            } else {
                                std::cout << "[-] Slot #" << targetSlot << " out of range (1.." << totalSlots << ").\n";
                            }
                        } 
                        
                        else {
                            std::cout << "[+] Switched batch view to slot #" << targetSlot << " of " << totalSlots << ".\n";
                        }
                    }
            } else if (cmd == "rec") {
                if (args.empty()) {
                    std::cout << "[-] Usage: rec <hex_key>\n";
                    continue;
                }

                uintptr_t addr = 0;
                float curVal = 0.0f;
                if (!ProcessHelper::FindCandidateByHexKey(args[0], addr, curVal) || addr == 0) {
                    std::cout << "[-] Key '" << args[0] << "' not found in active filterall batches.\n";
                    continue;
                }

                if (Conjure::Record(hProcess, targetPid, args[0], addr, curVal, true)) {
                    std::cout << "[+] Recorded [" << args[0] << "] -> 0x"
                            << std::hex << addr << std::dec << " (val=" << curVal << ")\n";
                } else {
                    std::cout << "[-] Failed to record key '" << args[0] << "'.\n";
                }
            } else if (cmd == "recall") {
                if (args.size() < 2) {
                    std::cout << "[-] Usage: recall <hex_key> <pty_target> [interval_ms]\n"
                              << "    Example: recall 0xa96c pty1 100\n";
                    continue;
                }

                if (!hProcess || hProcess == INVALID_HANDLE_VALUE) {
                    std::cout << "[-] No target process attached.\n";
                    continue;
                }

                std::string keyArg = args[0];
                std::string ptyTarget = args[1];
                if (ptyTarget.find("/dev/") != 0) {
                    ptyTarget = "/dev/pty" + ptyTarget;
                }

                int intervalMs = 100;
                if (args.size() >= 3) {
                    try {
                        size_t idx = 0;
                        intervalMs = std::stoi(args[2], &idx);
                        if (idx != args[2].size() || intervalMs < 10) {
                            std::cout << "[-] Invalid interval_ms (minimum 10 ms): '" << args[2] << "'.\n";
                            continue;
                        }
                    } catch (...) {
                        std::cout << "[-] Invalid interval_ms: '" << args[2] << "'.\n";
                        continue;
                    }
                }

                auto rec = Conjure::Recall(hProcess, keyArg);
                if (!rec.has_value() || rec->targetAddress == 0) {
                    std::cout << "[-] No valid recalled address found for key '" << keyArg << "'.\n";
                    continue;
                }

                std::cout << "[+] Recalled [" << rec->hexKey << "] -> Live Addr: 0x"
                          << std::hex << rec->targetAddress << std::dec;
                if (rec->hasStaticChain) {
                    std::cout << " (" << rec->moduleName << "+0x" << std::hex << rec->moduleOffset
                              << std::dec << ", delta=" << rec->ptrDelta << ")";
                }
                std::cout << "\n";

                if (!ProcessHelper::StartRecallFloatMonitor(hProcess, targetPid, rec->targetAddress, ptyTarget, intervalMs)) {
                    std::cout << "[-] Failed to start recall monitor thread for 0x"
                              << std::hex << rec->targetAddress << std::dec << ".\n";
                } else {
                    std::cout << "[+] Monitoring 0x" << std::hex << rec->targetAddress << std::dec
                              << " -> " << ptyTarget << " (" << intervalMs << " ms)";
                    if (IsServerConnected()) {
                        std::cout << " + remote server stream";
                    }
                    std::cout << "\n";
                }
            } else if (cmd == "stoprecallfloatmonitor" || cmd == "stoprecall") {
                if (!ProcessHelper::IsRecallFloatMonitorRunning()) {
                    std::cout << "[!] Recall float monitor is not currently running.\n";
                    continue;
                }
                ProcessHelper::StopRecallFloatMonitor();
                std::cout << "[+] Stopped recall float monitor thread.\n" << std::flush;
            } else if (cmd == "sig") {
                if (args.empty()) {
                    std::cout << "[-] Usage: sig <key> [hex_address_or_hexkey]\n"
                            << "    Example: sig health 0xa96c   (or sig health 0x00020b8004a96c)\n";
                    continue;
                }
                if (!hProcess || hProcess == INVALID_HANDLE_VALUE) {
                    std::cout << "[-] No target process attached.\n";
                    continue;
                }

                std::string key = args[0];
                uintptr_t targetAddr = 0;
                float dummyVal = 0.0f;

                if (args.size() >= 2) {
                    if (ProcessHelper::FindCandidateByHexKey(args[1], targetAddr, dummyVal)) {
                        // Resolved from active/published filterall batch key
                    } else {
                        try {
                            targetAddr = static_cast<uintptr_t>(std::stoull(args[1], nullptr, 0));
                        } catch (...) {
                            std::cout << "[-] Invalid address or unknown batch key: '" << args[1] << "'.\n";
                            continue;
                        }
                    }
                }

                if (targetAddr == 0) {
                    std::cout << "[-] Provide a valid hex address or batch key.\n";
                    continue;
                }

                if (Conjure::SaveSignature(hProcess, key, targetAddr, 500)) {
                    std::cout << "[+] Saved +/-500B signature for '" << key << "' at 0x"
                            << std::hex << targetAddr << std::dec << " in config/record/\n";
                } else {
                    std::cout << "[-] Failed to capture/save signature for '" << key << "'.\n";
                }
            }
            else if (cmd == "pullsig") {
                if (args.size() < 2) {
                    std::cout << "[-] Usage: pullsig <key> <pty_target> [interval_ms]\n"
                            << "    Example: pullsig health pty1 100\n";
                    continue;
                }
                if (!hProcess || hProcess == INVALID_HANDLE_VALUE) {
                    std::cout << "[-] No target process attached.\n";
                    continue;
                }

                std::string key = args[0];
                std::string ptyTarget = args[1];
                int intervalMs = 100;
                if (args.size() >= 3) {
                    try {
                        size_t idx = 0;
                        intervalMs = std::stoi(args[2], &idx);
                        if (idx != args[2].size() || intervalMs < 10) {
                            std::cout << "[-] Invalid interval_ms: '" << args[2] << "'.\n";
                            continue;
                        }
                    } catch (...) {
                        std::cout << "[-] Invalid interval_ms: '" << args[2] << "'.\n";
                        continue;
                    }
                }

                if (Conjure::PullSignature(hProcess, targetPid, key, ptyTarget, intervalMs)) {
                    std::cout << "[+] Matched signature '" << key << "' and started monitor -> "
                            << ptyTarget << " (" << intervalMs << " ms)";
                    if (IsServerConnected()) {
                        std::cout << " + server";
                    }
                    std::cout << "\n";
                } else {
                    std::cout << "[-] Signature '" << key << "' not found in config/record/ or pattern not matched in process.\n";
                }
            }
            else if (cmd == "stopsig") {
                Conjure::StopSignatureMonitor();
                std::cout << "[+] Stopped signature monitor thread.\n";
            } else if (cmd == "floatrange" || cmd == "maxfloat") {
                if (args.empty()) {
                    std::cout << "[-] Usage: floatrange <max_abs_float>\n"
                            << "    Current range: +/-" << ProcessHelper::GetFilterAllMaxFloatRange() << "\n"
                            << "    Example: floatrange 2000\n";
                    continue;
                }

                float newRange = 0.0f;
                try {
                    size_t idx = 0;
                    newRange = std::stof(args[0], &idx);
                    if (idx != args[0].size() || !std::isfinite(newRange) || newRange <= 0.0f) {
                        std::cout << "[-] Invalid float range: '" << args[0] << "' (must be > 0).\n";
                        continue;
                    }
                } catch (...) {
                    std::cout << "[-] Invalid float range: '" << args[0] << "'.\n";
                    continue;
                }

                ProcessHelper::SetFilterAllMaxFloatRange(newRange);
                std::cout << "[+] Updated filterall float range to +/-" << newRange << ".\n" << std::flush;
            } else if (cmd == "scope") {
                if (args.size() < 2) {
                    std::cout << "[-] Usage: scope <2|4|8> <value> [stride] [max_results]\n"
                            << "    Example: scope 4 100\n"
                            << "    Example: scope 4 12.5f 4 1000\n"
                            << "    Example: scope 8 0x7ff000000000\n";
                    continue;
                }

                if (!hProcess || hProcess == INVALID_HANDLE_VALUE) {
                    std::cout << "[-] No target process attached.\n";
                    continue;
                }

                Scope::ScanOptions opts{};
                if (args[0] == "2") {
                    opts.width = Scope::ByteWidth::Bytes2;
                } else if (args[0] == "4") {
                    opts.width = Scope::ByteWidth::Bytes4;
                } else if (args[0] == "8") {
                    opts.width = Scope::ByteWidth::Bytes8;
                } else {
                    std::cout << "[-] Invalid byte width '" << args[0] << "' (use 2, 4, or 8).\n";
                    continue;
                }

                uint64_t rawNeedle = 0;
                if (!Scope::ParseValueForWidth(args[1], opts.width, rawNeedle)) {
                    std::cout << "[-] Invalid target value '" << args[1] << "' for " << args[0] << "-byte width.\n";
                    continue;
                }
                opts.searchValueLabel = args[1];

                if (args.size() >= 3) {
                    try {
                        size_t idx = 0;
                        opts.stride = static_cast<size_t>(std::stoull(args[2], &idx, 0));
                        if (idx != args[2].size() || opts.stride == 0) {
                            std::cout << "[-] Invalid stride '" << args[2] << "'.\n";
                            continue;
                        }
                    } catch (...) {
                        std::cout << "[-] Invalid stride '" << args[2] << "'.\n";
                        continue;
                    }
                }

                if (args.size() >= 4) {
                    try {
                        size_t idx = 0;
                        opts.maxResults = static_cast<size_t>(std::stoull(args[3], &idx, 0));
                        if (idx != args[3].size()) {
                            std::cout << "[-] Invalid max_results '" << args[3] << "'.\n";
                            continue;
                        }
                    } catch (...) {
                        std::cout << "[-] Invalid max_results '" << args[3] << "'.\n";
                        continue;
                    }
                }

                std::cout << "[*] Scanning process memory (" << args[0] << "-byte, raw=0x"
                        << std::hex << rawNeedle << std::dec << ")...\n" << std::flush;

                Scope::ScanReport report = Scope::SearchProcessMemoryNative(hProcess, rawNeedle, opts);
                if (!report.success) {
                    std::cout << "[-] Memory scan failed.\n";
                    continue;
                }

                std::cout << "[+] Scanned " << report.regionsScanned << " region(s) ("
                        << report.bytesScanned << " bytes). Found "
                        << report.matches.size() << " match(es)"
                        << (report.truncated ? " [truncated]" : "") << ":\n";

                const size_t previewCount = (std::min)(report.matches.size(), static_cast<size_t>(25));
                for (size_t i = 0; i < previewCount; ++i) {
                    std::cout << "    0x" << std::hex << report.matches[i].address
                            << " (raw: 0x" << report.matches[i].rawValue << ")"
                            << std::dec << "\n";
                }
            } //\  scope

            else if (cmd == "next") {
                if (!hProcess || hProcess == INVALID_HANDLE_VALUE) {
                    std::cout << "[-] No target process attached.\n";
                    continue;
                }

                if (!Scope::HasActiveScopeSession()) {
                    std::cout << "[-] No active scope session. Run 'scope <2|4|8> <value>' first.\n";
                    continue;
                }

                Scope::FilterMode mode = Scope::FilterMode::Changed;
                if (!args.empty()) {
                    if (args[0] == "changed") {
                        mode = Scope::FilterMode::Changed;
                    } else if (args[0] == "unchanged") {
                        mode = Scope::FilterMode::Unchanged;
                    } else if (args[0] == "inc" || args[0] == "increased") {
                        mode = Scope::FilterMode::Increased;
                    } else if (args[0] == "dec" || args[0] == "decreased") {
                        mode = Scope::FilterMode::Decreased;
                    } else {
                        std::cout << "[-] Usage: next [changed|unchanged|increased|decreased]\n";
                        continue;
                    }
                }

                Scope::NextScanResult res = Scope::NextScanNative(hProcess, mode, 50000);
                if (!res.success) {
                    std::cout << "[-] Next scan failed.\n";
                    continue;
                }
                
                std::cout << "[+] Filtered " << res.previousCount << " -> " << res.entries.size()
                        << " candidate(s) (unreadable: " << res.unreadableCount << ")\n";

                const Scope::ByteWidth sessionWidth = Scope::GetScopeSessionWidth();
                const size_t previewCount = (std::min)(res.entries.size(), static_cast<size_t>(25));
                for (size_t i = 0; i < previewCount; ++i) {
                    const auto& e = res.entries[i];
                    std::cout << "    0x" << std::hex << std::nouppercase << e.address << std::dec << "\n"
                              << "      prev -> " << Scope::FormatValueFormats(e.previousValue, sessionWidth) << "\n"
                              << "      curr -> " << Scope::FormatValueFormats(e.currentValue, sessionWidth) << "\n";
                }
            } //\ next //\ next
    } // while true
    
    // Clean up process handle on exit
    ProcessHelper::CloseHandleNative(hProcess);
    return 0;
} //\ StartInteractiveShell
