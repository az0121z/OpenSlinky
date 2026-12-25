#include <windows.h>
#include <tlhelp32.h>
#include <iostream>

DWORD GetPID(const wchar_t* procName) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W entry{ sizeof(entry) };
    if (Process32FirstW(snap, &entry)) {
        do {
            if (!_wcsicmp(entry.szExeFile, procName)) {
                CloseHandle(snap);
                return entry.th32ProcessID;
            }
        } while (Process32NextW(snap, &entry));
    }
    CloseHandle(snap);
    return 0;
}

int main() {
    const wchar_t* dllPath = L"C:\\Dev\\OpenSlinky\\build\\slinky.dll";
    DWORD pid = GetPID(L"javaw.exe");
    if (!pid) { std::cout << "Minecraft (javaw.exe) not found.\n"; return 1; }

    HANDLE proc = OpenProcess(PROCESS_ALL_ACCESS, FALSE, pid);
    if (!proc) { std::cout << "Failed to open process. Run as Administrator.\n"; return 1; }

    size_t size = (wcslen(dllPath) + 1) * sizeof(wchar_t);
    void* remoteMem = VirtualAllocEx(proc, nullptr, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    WriteProcessMemory(proc, remoteMem, dllPath, size, nullptr);

    auto loadLib = (LPTHREAD_START_ROUTINE)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW");
    HANDLE thread = CreateRemoteThread(proc, nullptr, 0, loadLib, remoteMem, 0, nullptr);
    if (thread) {
        WaitForSingleObject(thread, INFINITE);
        CloseHandle(thread);
        std::cout << "Injected slinky.dll successfully!\n";
    }
    VirtualFreeEx(proc, remoteMem, 0, MEM_RELEASE);
    CloseHandle(proc);
    return 0;
}
