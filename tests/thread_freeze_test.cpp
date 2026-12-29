// thread_freeze.cpp: a stand-in for RTX Encore's hooking code (suspend every thread, allocating in between) next to
// threads that live in the heap. Without the guard it must hang (that is the bug), with it it must finish.
#include "../src/core/thread_freeze.cpp"

#include <tlhelp32.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>
namespace kc {
void logf(const char* f, ...) { va_list a; va_start(a, f); printf("  log: "); vprintf(f, a); printf("\n"); va_end(a); }
}  // namespace kc

static std::atomic<bool> g_stop;
static void churn() {
    std::vector<void*> v(64);
    for (unsigned i = 1; !g_stop; i = i * 1664525 + 1013904223) {
        void*& p = v[i >> 26];
        HeapFree(GetProcessHeap(), 0, p);
        p = HeapAlloc(GetProcessHeap(), 0, 20000 + (i >> 14 & 0xFFFF));  // past the low-fragmentation sizes
    }
}
static std::vector<DWORD> others() {  // listed once per freezer: a snapshot walks every thread of the system
    std::vector<DWORD> ids;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 e{sizeof(e)};
    for (BOOL ok = Thread32First(snap, &e); ok; ok = Thread32Next(snap, &e))
        if (e.th32OwnerProcessID == GetCurrentProcessId() && e.th32ThreadID != GetCurrentThreadId())
            ids.push_back(e.th32ThreadID);
    CloseHandle(snap);
    return ids;
}
static int freeze_once(const std::vector<DWORD>& ids) {
    struct Node { HANDLE h; Node* next; char pad[30000]; };
    Node* list = nullptr;
    int n = 0;
    for (DWORD id : ids) {
        HANDLE h = OpenThread(THREAD_ALL_ACCESS, FALSE, id);
        if (!h || SuspendThread(h) == DWORD(-1))
            continue;
        list = new Node{h, list, {}};  // what Encore does
        ++n;
    }
    while (list) {
        Node* next = list->next;
        ResumeThread(list->h);
        CloseHandle(list->h);
        delete list;
        list = next;
    }
    return n;
}
static int child(bool guarded, int freezers) {
    if (guarded && !kc::thread_freeze::guard(GetModuleHandleW(nullptr)))
        return 3;
    std::vector<std::thread> t, f;
    for (int i = 0; i < 4; ++i)
        t.emplace_back(churn);
    std::atomic<int> suspended{0};
    for (int i = 0; i < freezers; ++i)
        f.emplace_back([&] { const auto ids = others(); for (int k = 0; k < 2000; ++k) suspended += freeze_once(ids); });
    for (auto& x : f) x.join();
    g_stop = true;
    for (auto& x : t) x.join();
    const bool free_after = HeapLock(GetProcessHeap()) && HeapUnlock(GetProcessHeap());
    return suspended >= 2000 * 4 && free_after && kc::thread_freeze::g_held == 0 ? 0 : 4;
}
static DWORD run(const char* args, DWORD ms) {
    char self[MAX_PATH], cmd[600];
    GetModuleFileNameA(nullptr, self, MAX_PATH);
    snprintf(cmd, sizeof cmd, "\"%s\" %s", self, args);
    STARTUPINFOA si{sizeof si};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessA(nullptr, cmd, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) return 99;
    DWORD code = 98;
    if (WaitForSingleObject(pi.hProcess, ms) == WAIT_TIMEOUT) TerminateProcess(pi.hProcess, code = 97);
    else GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    return code;
}
int main(int c, char** v) {
    if (c == 3) return child(v[1][0] == 'g', atoi(v[2]));
    int fail = 0;
    auto check = [&](bool ok, const char* m, DWORD code) { printf("%s %s (%lu)\n", ok ? "ok  " : "FAIL", m, code); fail += !ok; };
    DWORD r = run("u 1", 8000);
    check(r == 97, "without the guard: hangs, as RTX Encore did", r);
    for (int i = 0; i < 3; ++i) { r = run("g 1", 15000); check(r == 0, "guarded: 2000 freezes, heap free afterwards", r); }
    r = run("u 2", 8000);
    check(r == 97, "two at once without the guard: hangs", r);
    for (int i = 0; i < 2; ++i) { r = run("g 2", 25000); check(r == 0, "guarded: two at once finish", r); }
    printf(fail ? "%d FAILED\n" : "all ok\n", fail);
    return fail != 0;
}
