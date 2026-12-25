// inject.cpp - x64.  cl /std:c++17 /O2 inject.cpp
// Hijacks a waiting thread instead of CreateRemoteThread; no RWX page is ever created.
#include <windows.h>
#include <tlhelp32.h>
#include <winternl.h>
#include <iostream>
#include <vector>
#include <cstdint>
#include <cstring>

typedef LONG NTSTATUS;

using fnAlloc   = NTSTATUS(NTAPI*)(HANDLE, PVOID*, ULONG_PTR, PSIZE_T, ULONG, ULONG);
using fnProtect = NTSTATUS(NTAPI*)(HANDLE, PVOID*, PSIZE_T, ULONG, PULONG);
using fnFree    = NTSTATUS(NTAPI*)(HANDLE, PVOID*, PSIZE_T, ULONG);
using fnQSI     = NTSTATUS(NTAPI*)(ULONG, PVOID, ULONG, PULONG);

struct STI {
    LARGE_INTEGER KernelTime, UserTime, CreateTime;
    ULONG WaitTime; PVOID StartAddress; CLIENT_ID Cid;
    LONG Priority, BasePriority; ULONG ContextSwitches, ThreadState, WaitReason;
};
struct SPI {
    ULONG NextEntryOffset, NumberOfThreads;
    LARGE_INTEGER WorkingSetPrivateSize;
    ULONG HardFaultCount, NumberOfThreadsHighWatermark;
    ULONGLONG CycleTime;
    LARGE_INTEGER CreateTime, UserTime, KernelTime;
    UNICODE_STRING ImageName; LONG BasePriority;
    HANDLE UniqueProcessId, InheritedFromUniqueProcessId;
    ULONG HandleCount, SessionId; ULONG_PTR UniqueProcessKey;
    SIZE_T PeakVirtualSize, VirtualSize; ULONG PageFaultCount;
    SIZE_T a,b,c,d,e,f,g,h,i,j,k;
    LARGE_INTEGER ReadOperationCount, WriteOperationCount, OtherOperationCount;
    LARGE_INTEGER ReadTransferCount, WriteTransferCount, OtherTransferCount;
    STI Threads[1];
};

static void put64(std::vector<BYTE>& v, uintptr_t x) {
    for (int i = 0; i < 8; ++i) v.push_back((BYTE)(x >> (i * 8)));
}

static std::vector<BYTE> build_stub(uintptr_t path, uintptr_t loadLib,
                                    uintptr_t hmodSlot, uintptr_t flagSlot,
                                    uintptr_t origRip)
{
    std::vector<BYTE> s;
    const BYTE pre[] = { 0x9C, 0x50,0x51,0x52,0x53, 0x41,0x50, 0x41,0x51, 0x41,0x52, 0x41,0x53,
                         0x48,0x89,0xE3, 0x48,0x83,0xE4,0xF0, 0x48,0x83,0xEC,0x20,
                         0x48,0xB9 };
    s.insert(s.end(), pre, pre + sizeof pre);
    put64(s, path);
    s.push_back(0x48); s.push_back(0xB8);          // mov rax, LoadLibraryW
    put64(s, loadLib);
    const BYTE call[] = { 0xFF,0xD0, 0x48,0x89,0xDC, 0x48,0xA3 };
    s.insert(s.end(), call, call + sizeof call);
    put64(s, hmodSlot);
    s.push_back(0x48); s.push_back(0xB8);          // mov rax, flagSlot
    put64(s, flagSlot);
    const BYTE setf[] = { 0xC7,0x00,0x01,0x00,0x00,0x00,
                          0x41,0x5B, 0x41,0x5A, 0x41,0x59, 0x41,0x58,
                          0x5B, 0x5A, 0x59, 0x58, 0x9D };
    s.insert(s.end(), setf, setf + sizeof setf);
    size_t pushOff = s.size();
    const BYTE push[] = { 0xFF, 0x35, 0, 0, 0, 0 }; // push qword [rip+disp32]
    s.insert(s.end(), push, push + sizeof push);
    s.push_back(0xC3);                              // ret
    size_t slot = s.size();
    put64(s, origRip);
    int32_t disp = (int32_t)(slot - (pushOff + 6));
    memcpy(&s[pushOff + 2], &disp, 4);
    return s;
}

static DWORD find_pid(const wchar_t* name) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W e{ sizeof(e) };
    DWORD pid = 0;
    for (BOOL ok = Process32FirstW(snap, &e); ok; ok = Process32NextW(snap, &e))
        if (!_wcsicmp(e.szExeFile, name)) { pid = e.th32ProcessID; break; }
    CloseHandle(snap);
    return pid;
}

// Prefer a thread parked in a wait state so the render/JIT threads keep running.
static DWORD pick_thread(DWORD pid) {
    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    auto qsi = (fnQSI)GetProcAddress(nt, "NtQuerySystemInformation");
    if (qsi) {
        std::vector<BYTE> buf(1 << 22);
        ULONG need = 0;
        if (qsi(5, buf.data(), (ULONG)buf.size(), &need) >= 0) {
            auto p = (SPI*)buf.data();
            for (;;) {
                if ((DWORD)(ULONG_PTR)p->UniqueProcessId == pid)
                    for (ULONG i = 0; i < p->NumberOfThreads; ++i)
                        if (p->Threads[i].ThreadState == 5)
                            return (DWORD)(ULONG_PTR)p->Threads[i].Cid.UniqueThread;
                if (!p->NextEntryOffset) break;
                p = (SPI*)((BYTE*)p + p->NextEntryOffset);
            }
        }
    }
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 te{ sizeof(te) };
    DWORD tid = 0;
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te))
        if (te.th32OwnerProcessID == pid) { tid = te.th32ThreadID; break; }
    CloseHandle(snap);
    return tid;
}

int main(int argc, char** argv) {
    wchar_t dllPath[MAX_PATH] = L"C:\\Dev\\OpenSlinky\\build\\slinky.dll";
    if (argc > 1) MultiByteToWideChar(CP_ACP, 0, argv[1], -1, dllPath, MAX_PATH);
    wchar_t full[MAX_PATH];
    GetFullPathNameW(dllPath, MAX_PATH, full, nullptr);
    size_t pathBytes = (wcslen(full) + 1) * sizeof(wchar_t);

    DWORD pid = find_pid(L"javaw.exe");
    if (!pid) pid = find_pid(L"java.exe");
    if (!pid) { std::cout << "Minecraft (javaw.exe) not found.\n"; return 1; }

    HANDLE proc = OpenProcess(PROCESS_ALL_ACCESS, FALSE, pid);
    if (!proc) { std::cout << "Failed to open process. Run as Administrator.\n"; return 1; }

    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    auto ntAlloc   = (fnAlloc)  GetProcAddress(nt, "NtAllocateVirtualMemory");
    auto ntProtect = (fnProtect)GetProcAddress(nt, "NtProtectVirtualMemory");
    auto ntFree    = (fnFree)   GetProcAddress(nt, "NtFreeVirtualMemory");
    uintptr_t loadLib = (uintptr_t)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW");

    PVOID remote = nullptr; SIZE_T size = 0x1000;
    if (ntAlloc(proc, &remote, 0, &size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE) < 0) {
        std::cout << "NtAllocateVirtualMemory failed.\n"; return 1;
    }

    uintptr_t base     = (uintptr_t)remote;
    uintptr_t pathAddr = base + 0x200;
    uintptr_t hmodAddr = base + 0x800;
    uintptr_t flagAddr = base + 0x808;

    DWORD tid = pick_thread(pid);
    if (!tid) { std::cout << "No thread to hijack.\n"; return 1; }
    HANDLE th = OpenThread(THREAD_ALL_ACCESS, FALSE, tid);
    if (!th) { std::cout << "OpenThread failed.\n"; return 1; }

    SuspendThread(th);
    CONTEXT ctx{}; ctx.ContextFlags = CONTEXT_FULL;
    if (!GetThreadContext(th, &ctx)) { std::cout << "GetThreadContext failed.\n"; return 1; }

    std::vector<BYTE> stub = build_stub(pathAddr, loadLib, hmodAddr, flagAddr, (uintptr_t)ctx.Rip);
    DWORD zero = 0;
    WriteProcessMemory(proc, remote, stub.data(), stub.size(), nullptr);
    WriteProcessMemory(proc, (PVOID)pathAddr, full, pathBytes, nullptr);
    WriteProcessMemory(proc, (PVOID)hmodAddr, &zero, 4, nullptr);
    WriteProcessMemory(proc, (PVOID)flagAddr, &zero, 4, nullptr);

    ULONG old = 0; PVOID pv = remote; SIZE_T ps = size;
    ntProtect(proc, &pv, &ps, PAGE_EXECUTE_READ, &old);

    ctx.Rip = (DWORD64)base;
    SetThreadContext(th, &ctx);
    ResumeThread(th);

    DWORD flag = 0;
    for (int i = 0; i < 500; ++i) {
        ReadProcessMemory(proc, (PVOID)flagAddr, &flag, 4, nullptr);
        if (flag) break;
        Sleep(10);
    }

    ULONGLONG hmod = 0;
    ReadProcessMemory(proc, (PVOID)hmodAddr, &hmod, 8, nullptr);
    if (hmod) std::cout << "Injected. Module base " << (void*)hmod << "\n";
    else      std::cout << "LoadLibraryW returned NULL in the target.\n";

    std::vector<BYTE> wipe(size, 0);
    WriteProcessMemory(proc, remote, wipe.data(), size, nullptr);
    pv = remote; ps = size;
    ntFree(proc, &pv, &ps, MEM_RELEASE);

    CloseHandle(th);
    CloseHandle(proc);
    return hmod ? 0 : 2;
}