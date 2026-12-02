#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <tlhelp32.h>
#include <psapi.h>

#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <string>

struct Args {
    enum Mode { kAttach, kLaunch } mode = kAttach;
    std::wstring exe;
    std::wstring exe_args;
    std::wstring dll;
};

static bool ParseArgs(int argc, wchar_t** argv, Args& a) {
    for (int i = 1; i < argc; ++i) {
        const std::wstring arg = argv[i];
        if (arg == L"--launch" && i + 1 < argc) {
            a.mode = Args::kLaunch;
            a.exe = argv[++i];
        } else if (arg == L"--args" && i + 1 < argc) {
            a.exe_args = argv[++i];
        } else if (arg == L"--pid" && i + 1 < argc) {
            a.mode = Args::kAttach;
            a.exe = argv[++i];
        } else {
            a.dll = arg;
        }
    }
    if (a.dll.empty()) return false;
    if (a.mode == Args::kLaunch && a.exe.empty()) return false;
    if (a.mode == Args::kAttach && a.exe.empty()) return false;
    return true;
}

static std::wstring AbsPathDll(const std::wstring& dll) {
    wchar_t full[MAX_PATH] = {};
    if (GetFullPathNameW(dll.c_str(), MAX_PATH, full, nullptr)) return full;
    return dll;
}

static bool RejectIf32Bit(HANDLE process) {
#if defined(_WIN64)
    BOOL wow64 = FALSE;
    if (!IsWow64Process(process, &wow64) || !wow64) return false;
    std::fwprintf(stderr,
                  L"target is a 32-bit process. The governor build here is 64-bit; "
                  L"it cannot load into it.\n");
    return true;
#else
    return false;
#endif
}

static void* RemoteModuleBase(HANDLE process, const std::wstring& dll_path) {
    HMODULE mods[1024];
    DWORD needed = 0;
    if (!EnumProcessModules(process, mods, sizeof(mods), &needed)) return nullptr;
    DWORD count = needed / sizeof(HMODULE);
    if (count > 1024) count = 1024;
    std::wstring want = dll_path;
    const size_t slash = want.find_last_of(L"\\/");
    if (slash != std::wstring::npos) want = want.substr(slash + 1);
    for (DWORD i = 0; i < count; ++i) {
        wchar_t name[MAX_PATH] = {};
        if (!GetModuleBaseNameW(process, mods[i], name, MAX_PATH)) continue;
        if (_wcsicmp(name, want.c_str()) == 0) return mods[i];
    }
    return nullptr;
}

static bool StartGovernorRuntime(HANDLE process, const std::wstring& dll_path) {
    void* base = RemoteModuleBase(process, dll_path);
    if (!base) {
        std::fwprintf(stderr, L"governor.dll module not found in target after load\n");
        return false;
    }
    HMODULE local = LoadLibraryExW(dll_path.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
    if (!local) {
        std::fwprintf(stderr, L"could not map governor.dll locally (err=%lu)\n", GetLastError());
        return false;
    }
    const FARPROC proc = GetProcAddress(local, "GovernorReload");
    const uintptr_t rva = proc ? reinterpret_cast<const uint8_t*>(proc) -
                                     reinterpret_cast<const uint8_t*>(local)
                               : 0;
    FreeLibrary(local);
    if (!proc) {
        std::fwprintf(stderr, L"governor.dll has no GovernorReload export\n");
        return false;
    }
    void* remote = reinterpret_cast<uint8_t*>(base) + rva;
    HANDLE t = CreateRemoteThread(process, nullptr, 0,
                                  reinterpret_cast<LPTHREAD_START_ROUTINE>(remote), nullptr, 0,
                                  nullptr);
    if (!t) {
        std::fwprintf(stderr, L"could not start governor runtime (err=%lu)\n", GetLastError());
        return false;
    }
    WaitForSingleObject(t, 10000);
    CloseHandle(t);
    std::wprintf(L"governor runtime started\n");
    return true;
}

static bool InjectInto(HANDLE process, const std::wstring& dll) {
    const size_t bytes = (dll.size() + 1) * sizeof(wchar_t);
    void* remote = VirtualAllocEx(process, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remote) {
        std::fwprintf(stderr, L"VirtualAllocEx failed (err=%lu)\n", GetLastError());
        return false;
    }
    if (!WriteProcessMemory(process, remote, dll.c_str(), bytes, nullptr)) {
        std::fwprintf(stderr, L"WriteProcessMemory failed (err=%lu)\n", GetLastError());
        return false;
    }
    HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
    const auto load_library = reinterpret_cast<LPTHREAD_START_ROUTINE>(
        reinterpret_cast<void*>(GetProcAddress(kernel32, "LoadLibraryW")));
    if (!load_library) {
        std::fwprintf(stderr, L"LoadLibraryW not found in kernel32\n");
        return false;
    }
    HANDLE thread = CreateRemoteThread(process, nullptr, 0, load_library, remote, 0, nullptr);
    if (!thread) {
        std::fwprintf(stderr, L"CreateRemoteThread failed (err=%lu)\n", GetLastError());
        return false;
    }
    if (WaitForSingleObject(thread, 10000) != WAIT_OBJECT_0) {
        std::fwprintf(stderr, L"remote LoadLibraryW did not complete in 10s\n");
        TerminateThread(thread, 1);
        CloseHandle(thread);
        return false;
    }
    DWORD exit_code = 0;
    GetExitCodeThread(thread, &exit_code);
    CloseHandle(thread);
    if (!exit_code) {
        std::fwprintf(stderr, L"LoadLibraryW returned NULL in the target\n");
        return false;
    }
    return true;
}

static DWORD PidFromName(const std::wstring& name) {
    if (std::wcsstr(name.c_str(), L".exe") && name.find(L'\\') == std::wstring::npos) {
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        PROCESSENTRY32W pe{};
        pe.dwSize = sizeof(pe);
        DWORD pid = 0;
        if (Process32FirstW(snap, &pe)) {
            do {
                if (_wcsicmp(pe.szExeFile, name.c_str()) == 0) {
                    pid = pe.th32ProcessID;
                    break;
                }
            } while (Process32NextW(snap, &pe));
        }
        CloseHandle(snap);
        return pid;
    }
    return 0;
}

int wmain(int argc, wchar_t** argv) {
    Args a;
    if (!ParseArgs(argc, argv, a)) {
        std::wprintf(
            L"Thermal Governor injector\n"
            L"  governor_injector.exe --launch <game.exe> [--args \"...\"] <governor.dll>\n"
            L"  governor_injector.exe --pid <process-id-or-name.exe> <governor.dll>\n");
        return 2;
    }

    const std::wstring dll = AbsPathDll(a.dll);
    DWORD file_attr = GetFileAttributesW(dll.c_str());
    if (file_attr == INVALID_FILE_ATTRIBUTES) {
        std::fwprintf(stderr, L"DLL not found: %s\n", dll.c_str());
        return 1;
    }
    if (a.mode == Args::kLaunch) {
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        wchar_t cmdline[4096] = {};

        std::wstring quoted = L"\"" + a.exe + L"\"";
        if (!a.exe_args.empty()) quoted += L" " + a.exe_args;
        std::wcsncpy(cmdline, quoted.c_str(), 4095);
        if (!CreateProcessW(nullptr, cmdline, nullptr, nullptr, FALSE, CREATE_SUSPENDED,
                            nullptr, nullptr, &si, &pi)) {
            std::fwprintf(stderr, L"CreateProcessW failed (err=%lu)\n", GetLastError());
            return 1;
        }
        std::wprintf(L"launched %s (pid=%lu)\n", a.exe.c_str(), pi.dwProcessId);
        if (RejectIf32Bit(pi.hProcess)) {
            TerminateProcess(pi.hProcess, 1);
            CloseHandle(pi.hProcess);
            CloseHandle(pi.hThread);
            return 3;
        }
        std::wprintf(L"injecting %s ... ", dll.c_str());
        if (!InjectInto(pi.hProcess, dll)) {
            TerminateProcess(pi.hProcess, 1);
            CloseHandle(pi.hProcess);
            CloseHandle(pi.hThread);
            return 1;
        }
        std::wprintf(L"ok\n");
        if (!StartGovernorRuntime(pi.hProcess, dll))
            std::fwprintf(stderr, L"the game is running WITHOUT the governor - check governor.log\n");
        std::wprintf(L"resuming\n");
        ResumeThread(pi.hThread);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return 0;
    }

    DWORD pid = _wtoi(a.exe.c_str());
    if (!pid) {
        std::wstring name = a.exe;
        const size_t slash = name.find_last_of(L"\\/");
        if (slash != std::wstring::npos) name = name.substr(slash + 1);
        pid = PidFromName(name);
    }
    if (!pid) {
        std::fwprintf(stderr, L"target process not found: %s\n", a.exe.c_str());
        return 1;
    }
    HANDLE process = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION |
                                     PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_VM_READ,
                                 FALSE, pid);
    if (!process) {
        std::fwprintf(stderr, L"OpenProcess(pid=%lu) failed (err=%lu)\n", pid, GetLastError());
        return 1;
    }
    if (RejectIf32Bit(process)) {
        CloseHandle(process);
        return 3;
    }
    std::wprintf(L"injecting %s into pid %lu ... ", dll.c_str(), pid);
    const bool ok = InjectInto(process, dll);
    std::wprintf(L"%s\n", ok ? L"ok" : L"FAILED");
    if (ok && !StartGovernorRuntime(process, dll))
        std::fwprintf(stderr, L"the game is running WITHOUT the governor - check governor.log\n");
    CloseHandle(process);
    return ok ? 0 : 1;
}
