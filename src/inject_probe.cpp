#include <windows.h>
#include <tlhelp32.h>

#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

namespace {

DWORD find_process_id(const wchar_t* exe_name) {
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);

    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return 0;
    }

    DWORD pid = 0;
    if (Process32FirstW(snapshot, &entry)) {
        do {
            if (_wcsicmp(entry.szExeFile, exe_name) == 0) {
                pid = entry.th32ProcessID;
                break;
            }
        } while (Process32NextW(snapshot, &entry));
    }

    CloseHandle(snapshot);
    return pid;
}

bool inject_dll(DWORD pid, const std::filesystem::path& dll_path) {
    const std::wstring dll = dll_path.wstring();
    const size_t bytes = (dll.size() + 1) * sizeof(wchar_t);

    HANDLE process = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION |
                                     PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_VM_READ,
                                 FALSE, pid);
    if (!process) {
        std::wcerr << L"OpenProcess failed: " << GetLastError() << L"\n";
        return false;
    }

    void* remote_path = VirtualAllocEx(process, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remote_path) {
        std::wcerr << L"VirtualAllocEx failed: " << GetLastError() << L"\n";
        CloseHandle(process);
        return false;
    }

    if (!WriteProcessMemory(process, remote_path, dll.c_str(), bytes, nullptr)) {
        std::wcerr << L"WriteProcessMemory failed: " << GetLastError() << L"\n";
        VirtualFreeEx(process, remote_path, 0, MEM_RELEASE);
        CloseHandle(process);
        return false;
    }

    auto* load_library = reinterpret_cast<LPTHREAD_START_ROUTINE>(
        GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW"));
    if (!load_library) {
        std::wcerr << L"Could not resolve LoadLibraryW\n";
        VirtualFreeEx(process, remote_path, 0, MEM_RELEASE);
        CloseHandle(process);
        return false;
    }

    HANDLE thread = CreateRemoteThread(process, nullptr, 0, load_library, remote_path, 0, nullptr);
    if (!thread) {
        std::wcerr << L"CreateRemoteThread failed: " << GetLastError() << L"\n";
        VirtualFreeEx(process, remote_path, 0, MEM_RELEASE);
        CloseHandle(process);
        return false;
    }

    WaitForSingleObject(thread, INFINITE);

    DWORD exit_code = 0;
    GetExitCodeThread(thread, &exit_code);

    CloseHandle(thread);
    VirtualFreeEx(process, remote_path, 0, MEM_RELEASE);
    CloseHandle(process);

    if (exit_code == 0) {
        std::wcerr << L"LoadLibraryW returned null in target process\n";
        return false;
    }

    return true;
}

uintptr_t local_export_offset(const std::filesystem::path& dll_path, const char* export_name) {
    HMODULE local = LoadLibraryExW(dll_path.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
    if (!local) {
        std::wcerr << L"LoadLibraryEx failed for export lookup: " << GetLastError() << L"\n";
        return 0;
    }

    auto* proc = reinterpret_cast<std::uint8_t*>(GetProcAddress(local, export_name));
    if (!proc) {
        std::wcerr << L"Export not found: " << export_name << L"\n";
        FreeLibrary(local);
        return 0;
    }

    auto offset = static_cast<uintptr_t>(proc - reinterpret_cast<std::uint8_t*>(local));
    FreeLibrary(local);
    return offset;
}

uintptr_t find_remote_module_base(DWORD pid, const std::wstring& module_filename) {
    MODULEENTRY32W entry{};
    entry.dwSize = sizeof(entry);

    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (snapshot == INVALID_HANDLE_VALUE) {
        std::wcerr << L"CreateToolhelp32Snapshot(module) failed: " << GetLastError() << L"\n";
        return 0;
    }

    uintptr_t base = 0;
    if (Module32FirstW(snapshot, &entry)) {
        do {
            if (_wcsicmp(entry.szModule, module_filename.c_str()) == 0) {
                base = reinterpret_cast<uintptr_t>(entry.modBaseAddr);
                break;
            }
        } while (Module32NextW(snapshot, &entry));
    }

    CloseHandle(snapshot);
    return base;
}

std::vector<std::filesystem::path> find_loaded_probe_modules(DWORD pid) {
    std::vector<std::filesystem::path> modules;
    MODULEENTRY32W entry{};
    entry.dwSize = sizeof(entry);

    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (snapshot == INVALID_HANDLE_VALUE) {
        std::wcerr << L"CreateToolhelp32Snapshot(module) failed: " << GetLastError() << L"\n";
        return modules;
    }

    if (Module32FirstW(snapshot, &entry)) {
        do {
            const std::wstring name = entry.szModule;
            const bool is_probe =
                name.rfind(L"ClodVrOverlayProbe", 0) == 0 &&
                name.size() >= 4 &&
                _wcsicmp(name.c_str() + name.size() - 4, L".dll") == 0;
            if (is_probe) {
                modules.emplace_back(entry.szExePath);
            }
        } while (Module32NextW(snapshot, &entry));
    }

    CloseHandle(snapshot);
    return modules;
}

bool unload_dll(DWORD pid, const std::filesystem::path& dll_path) {
    const std::wstring module_name = dll_path.filename().wstring();
    const uintptr_t offset = local_export_offset(dll_path, "ClodVrOverlayProbe_Unload");
    if (!offset) {
        return false;
    }

    const uintptr_t remote_base = find_remote_module_base(pid, module_name);
    if (!remote_base) {
        std::wcerr << L"Module is not loaded in target process: " << module_name << L"\n";
        return false;
    }

    HANDLE process = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION |
                                     PROCESS_VM_OPERATION | PROCESS_VM_READ,
                                 FALSE, pid);
    if (!process) {
        std::wcerr << L"OpenProcess failed: " << GetLastError() << L"\n";
        return false;
    }

    auto* remote_unload = reinterpret_cast<LPTHREAD_START_ROUTINE>(remote_base + offset);
    HANDLE thread = CreateRemoteThread(process, nullptr, 0, remote_unload, nullptr, 0, nullptr);
    if (!thread) {
        std::wcerr << L"CreateRemoteThread(unload) failed: " << GetLastError() << L"\n";
        CloseHandle(process);
        return false;
    }

    WaitForSingleObject(thread, 5000);
    DWORD exit_code = 0;
    GetExitCodeThread(thread, &exit_code);
    CloseHandle(thread);
    CloseHandle(process);

    if (exit_code != 0) {
        std::wcerr << L"Unload export returned: " << exit_code << L"\n";
        return false;
    }

    return true;
}

bool unload_all_probe_dlls(DWORD pid) {
    const auto modules = find_loaded_probe_modules(pid);
    if (modules.empty()) {
        std::wcout << L"No loaded ClodVrOverlayProbe*.dll modules found in PID " << pid << L".\n";
        return true;
    }

    bool ok = true;
    for (const auto& module_path : modules) {
        std::wcout << L"Unloading " << module_path.filename().wstring() << L" from PID " << pid << L"...\n";
        if (!std::filesystem::exists(module_path)) {
            std::wcerr << L"Cannot unload via export because DLL file is missing on disk: "
                       << module_path.wstring() << L"\n";
            ok = false;
            continue;
        }
        if (!unload_dll(pid, module_path)) {
            ok = false;
        } else {
            std::wcout << L"Unload requested.\n";
        }
    }

    return ok;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    std::filesystem::path dll_path;
    DWORD pid = 0;
    bool unload = false;

    std::vector<std::wstring> args;
    for (int i = 1; i < argc; ++i) {
        if (_wcsicmp(argv[i], L"--unload") == 0 || _wcsicmp(argv[i], L"/unload") == 0) {
            unload = true;
        } else {
            args.emplace_back(argv[i]);
        }
    }

    if (args.size() >= 2) {
        pid = wcstoul(args[1].c_str(), nullptr, 10);
    } else {
        pid = find_process_id(L"Launcher64.exe");
    }

    if (pid == 0) {
        std::wcerr << L"Could not find Launcher64.exe. Pass a PID as the second argument.\n";
        return 1;
    }

    if (unload && args.empty()) {
        return unload_all_probe_dlls(pid) ? 0 : 1;
    }

    if (!args.empty()) {
        dll_path = args[0];
    } else {
        dll_path = std::filesystem::current_path() / L"ClodVrOverlayProbe.dll";
    }

    dll_path = std::filesystem::absolute(dll_path);
    if (!std::filesystem::exists(dll_path)) {
        std::wcerr << L"DLL not found: " << dll_path.wstring() << L"\n";
        return 1;
    }

    if (unload) {
        std::wcout << L"Unloading " << dll_path.filename().wstring() << L" from PID " << pid << L"...\n";
        if (!unload_dll(pid, dll_path)) {
            return 1;
        }
        std::wcout << L"Unload requested.\n";
        return 0;
    }

    std::wcout << L"Injecting " << dll_path.wstring() << L" into PID " << pid << L"...\n";
    if (!inject_dll(pid, dll_path)) {
        return 1;
    }

    std::wcout << L"Injection complete.\n";
    return 0;
}
