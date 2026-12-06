#include <windows.h>

#include <string>

#include "instance_lock.h"
#include "launch_args.h"

static std::wstring folder_of(const std::wstring &path) {
    auto cut = path.find_last_of(L"\\/");
    return cut == std::wstring::npos ? L"." : path.substr(0, cut);
}

static bool exists(const std::wstring &path) { return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; }

static int fail(const wchar_t *text) {
    MessageBoxW(nullptr, text, L"spicefast", MB_ICONERROR);
    return 1;
}

static std::wstring quote(const std::wstring &arg) {
    if (!arg.empty() && arg.find_first_of(L" \t\"") == std::wstring::npos) return arg;
    std::wstring out = L"\"";
    size_t slashes = 0;
    for (wchar_t c : arg) {
        if (c == L'\\') {
            slashes++;
            continue;
        }
        out.append(c == L'"' ? slashes * 2 + 1 : slashes, L'\\');
        slashes = 0;
        out += c;
    }
    out.append(slashes * 2, L'\\');
    return out + L"\"";
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring here = folder_of(self);
    std::wstring dll = here + L"\\spicefast.dll";
    if (!exists(dll)) return fail(L"spicefast.dll must be in the same folder as this launcher.");

    int argc = 0;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::wstring spice = here + L"\\spice64.exe";
    int first = 1;
    if (argc > 1 && exists(argv[1]) && wcslen(argv[1]) >= 4 && _wcsicmp(argv[1] + wcslen(argv[1]) - 4, L".exe") == 0) {
        spice = argv[1];
        first = 2;
    }
    if (!exists(spice)) {
        LocalFree(argv);
        return fail(L"spice64.exe not found. Put this launcher next to spice64.exe, or pass the path to spice64.exe as the first argument.");
    }

    bool utility = is_utility_launch(argc, const_cast<const wchar_t *const *>(argv), first);
    std::wstring dir = folder_of(spice);
    if (utility) {
        std::wstring cmd = quote(spice);
        for (int i = first; i < argc; i++) cmd += L" " + quote(argv[i]);
        LocalFree(argv);
        STARTUPINFOW si{sizeof(si)};
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(spice.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, dir.c_str(), &si, &pi))
            return fail(L"spice64.exe could not be started.");
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return 0;
    }

    InstanceLock lock;
    if (lock.acquire(instance_lock_name(spice)) && lock.already_running()) {
        LocalFree(argv);
        DWORD pid = lock.existing_pid(2000);
        if (pid != 0) focus_process_window(pid);
        return 0;
    }

    std::wstring hook = hook_arg(dll, dir);
    if (hook.empty()) {
        lock.mark_failed();
        LocalFree(argv);
        return fail(L"Put spicefast next to spice64.exe, or in a folder whose path has no spaces.");
    }
    std::wstring cmd = quote(spice) + L" -k " + hook;
    for (int i = first; i < argc; i++) cmd += L" " + quote(argv[i]);
    LocalFree(argv);

    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(spice.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED | CREATE_NO_WINDOW, nullptr, dir.c_str(), &si, &pi)) {
        lock.mark_failed();
        return fail(L"spice64.exe could not be started.");
    }
    lock.publish_pid(pi.dwProcessId);
    lock.share_with(pi.hProcess);

    size_t bytes = (dll.size() + 1) * sizeof(wchar_t);
    void *remote = VirtualAllocEx(pi.hProcess, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    auto load = reinterpret_cast<LPTHREAD_START_ROUTINE>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW"));
    HANDLE thread = nullptr;
    if (remote && WriteProcessMemory(pi.hProcess, remote, dll.c_str(), bytes, nullptr))
        thread = CreateRemoteThread(pi.hProcess, nullptr, 0, load, remote, 0, nullptr);
    DWORD loaded = 0;
    if (thread) {
        WaitForSingleObject(thread, 15000);
        GetExitCodeThread(thread, &loaded);
        CloseHandle(thread);
    }
    if (remote) VirtualFreeEx(pi.hProcess, remote, 0, MEM_RELEASE);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (!loaded) return fail(L"spice started without the speedup: spicefast.dll could not be loaded into it.");
    return 0;
}
