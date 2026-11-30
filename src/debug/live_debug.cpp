// SPDX-License-Identifier: GPL-2.0-or-later
#include "debug/live_debug.h"
#include "debug/debug.h"
#include "orbis/core/memory.h"
#include "orbis/core/module.h"
#include "orbis/common/util.h"
#include "orbis/core/linker.h"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#include <tlhelp32.h>
#endif

#ifdef _WIN32
#define GOW3_EXPORT extern "C" __declspec(dllexport)
#else
#define GOW3_EXPORT extern "C" __attribute__((visibility("default")))
#endif
GOW3_EXPORT u32 gow3_debug_arm();
namespace Gow3::LiveDebug {
namespace {
enum TrapKind : u32 { Off = 0, Exec = 1, Write = 2, ReadWrite = 3 };
struct Trap {
    u64 address;  // live address
    u32 kind;
    u32 size;     // 1, 2, 4 or 8 (data traps)
    std::atomic<u64> hits;
};
struct TrapRecord {  // GPRs in the x64 CONTEXT order: rax rcx rdx rbx rsp rbp rsi rdi r8..r15
    std::atomic<u64> seq;  // index + 1 once the record is complete
    u32 slot;
    u32 thread;
    u64 frame;
    u64 rip;
    u64 gpr[16];
    u64 eflags;
    u8 xmm[16][16];
    u64 stack_bytes;  // of stack[] read from rsp up (the end of its committed region bounds it)
    u64 stack[32];    // the tool keeps the return addresses among them: who called the writer
};
constexpr u64 kRecords = 4096, kArenaSize = 0x100000;
struct Info {
    u32 version = 2, record_size = sizeof(TrapRecord);
    u64 capacity = kRecords;
    TrapRecord* ring;
    std::atomic<u64>* head;
    Trap* traps;
    u8* arena;
    u64 arena_size;
    std::atomic<u64>* arena_used;  // bytes handed out (tools bump it; never freed: a thread may still run a stub)
};

Trap traps[4]{};
TrapRecord* ring{};
std::atomic<u64> head{}, arena_used{};
Info info{};
uintptr_t base{};

#ifdef _WIN32
std::mutex arm_mutex;
std::unordered_set<DWORD> armed;  // threads carrying the current traps
std::jthread rearm;

bool Any() {
    for (const auto& t : traps) if (t.kind != Off) return true;
    return false;
}

u64 Dr7() {
    u64 dr7 = 0;
    for (u32 i = 0; i < 4; ++i) {
        const auto& t = traps[i];
        if (t.kind == Off) continue;
        const u64 rw = t.kind == Exec ? 0 : t.kind == Write ? 1 : 3;
        const u64 len = t.kind == Exec ? 0 : t.size == 1 ? 0 : t.size == 2 ? 1 : t.size == 8 ? 2 : 3;
        dr7 |= (1ull << (2 * i)) | (rw << (16 + 4 * i)) | (len << (18 + 4 * i));
    }
    return dr7;
}

// Resolved at run time, not imported: thread enumeration + OpenThread + SetThreadContext read as thread hijacking to
// Defender's ML (#124).
#define GOW3_K32(f) static const auto p##f = reinterpret_cast<decltype(&f)>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), #f))

// Writes the traps to every thread of the process (only_new: those not armed yet); returns the threads written.
u32 ArmThreads(bool only_new) {
    std::scoped_lock lock(arm_mutex);
    GOW3_K32(CreateToolhelp32Snapshot);
    GOW3_K32(Thread32First);
    GOW3_K32(Thread32Next);
    GOW3_K32(OpenThread);
    GOW3_K32(SetThreadContext);
    if (!pCreateToolhelp32Snapshot || !pThread32First || !pThread32Next || !pOpenThread || !pSetThreadContext) return 0;
    std::vector<DWORD> ids;
    if (const HANDLE snap = pCreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0); snap != INVALID_HANDLE_VALUE) {
        THREADENTRY32 e{sizeof(e)};
        for (BOOL ok = pThread32First(snap, &e); ok; ok = pThread32Next(snap, &e))
            if (e.th32OwnerProcessID == GetCurrentProcessId() && e.th32ThreadID != GetCurrentThreadId()) ids.push_back(e.th32ThreadID);
        CloseHandle(snap);
    }
    if (!only_new) armed.clear();
    const u64 dr7 = Dr7();
    u32 written = 0;
    for (const DWORD id : ids) {
        if (only_new && armed.contains(id)) continue;
        const HANDLE h = pOpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, id);
        if (!h) continue;
        if (SuspendThread(h) != DWORD(-1)) {  // nothing between suspend and resume allocates or locks
            CONTEXT c{};
            c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
            if (GetThreadContext(h, &c)) {
                c.Dr0 = traps[0].address, c.Dr1 = traps[1].address, c.Dr2 = traps[2].address, c.Dr3 = traps[3].address;
                c.Dr7 = dr7, c.Dr6 = 0;
                if (pSetThreadContext(h, &c)) ++written, armed.insert(id);
            }
            ResumeThread(h);
        }
        CloseHandle(h);
    }
    return written;
}

LONG CALLBACK OnTrap(EXCEPTION_POINTERS* e) {
    if (e->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP) return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT* c = e->ContextRecord;
    const u32 fired = u32(c->Dr6 & 0xf);
    if (!fired) return EXCEPTION_CONTINUE_SEARCH;  // a debugger's single step
    const u64 dr[4]{c->Dr0, c->Dr1, c->Dr2, c->Dr3};
    bool exec = false;
    for (u32 i = 0; i < 4; ++i) {
        if (!(fired & (1u << i))) continue;
        Trap& t = traps[i];
        if (t.kind == Off || t.address != dr[i]) {  // nobody's trap any more: disarm it on this thread and go on
            c->Dr7 &= ~(3ull << (2 * i));
            continue;
        }
        t.hits.fetch_add(1, std::memory_order_relaxed);
        exec |= t.kind == Exec;
        const u64 n = head.fetch_add(1, std::memory_order_relaxed);
        TrapRecord& r = ring[n % kRecords];
        r.seq.store(0, std::memory_order_relaxed);
        r.slot = i, r.thread = GetCurrentThreadId(), r.rip = c->Rip, r.eflags = c->EFlags;
        r.frame = *reinterpret_cast<const u32*>(base + 0x1a780a4);
        const u64 g[16]{c->Rax, c->Rcx, c->Rdx, c->Rbx, c->Rsp, c->Rbp, c->Rsi, c->Rdi,
                        c->R8, c->R9, c->R10, c->R11, c->R12, c->R13, c->R14, c->R15};
        std::memcpy(r.gpr, g, sizeof(g));
        std::memcpy(r.xmm, &c->Xmm0, sizeof(r.xmm));
        MEMORY_BASIC_INFORMATION mi{};
        const u64 end = VirtualQuery(reinterpret_cast<void*>(c->Rsp), &mi, sizeof(mi)) && mi.State == MEM_COMMIT
                            ? reinterpret_cast<u64>(mi.BaseAddress) + mi.RegionSize : c->Rsp;
        r.stack_bytes = std::min<u64>(sizeof(r.stack), end - c->Rsp);
        std::memcpy(r.stack, reinterpret_cast<const void*>(c->Rsp), r.stack_bytes);
        r.seq.store(n + 1, std::memory_order_release);
    }
    c->Dr6 = 0;
    if (exec) c->EFlags |= 0x10000;  // RF: run the instruction instead of faulting on it again
    return EXCEPTION_CONTINUE_EXECUTION;
}
#endif
} // namespace

void Install(Core::Module& eboot, uintptr_t guest_base) {
    base = guest_base;
    ring = new TrapRecord[kRecords]();
    void* arena{};
    if (eboot.memory->MapMemory(&arena, guest_base, kArenaSize, Core::MemoryProt::CpuReadWrite | Core::MemoryProt::CpuExec,
                                Core::MemoryMapFlags::NoFlags, Core::VMAType::System, "gow3 live probes"))
        arena = nullptr;  // probes are then unavailable; traps still work
    info.ring = ring, info.head = &head, info.traps = traps;
    info.arena = static_cast<u8*>(arena), info.arena_size = arena ? kArenaSize : 0, info.arena_used = &arena_used;
#ifdef _WIN32
    AddVectoredExceptionHandler(1, OnTrap);
#endif
}

#ifdef _WIN32
namespace {
// Guest code (the EBOOT and the modules the linker loaded), for return addresses on a stack.
bool GuestCode(u64 a) {
    static const std::vector<std::pair<u64, u64>> spans = [] {
        std::vector<std::pair<u64, u64>> v;
        const auto* linker = Common::Singleton<Core::Linker>::Instance();
        for (s32 i = 0; const Core::Module* m = linker->GetModule(i); ++i) v.push_back({m->GetBaseAddress(), m->GetBaseAddress() + m->aligned_base_size});
        return v;
    }();
    for (const auto& [lo, hi] : spans)
        if (a >= lo + 8 && a < hi) return true;
    return false;
}
// After a call: E8 rel32, or an FF /2 form ending at `a` (2, 3 or 6 bytes).
bool AfterCall(u64 a) {
    const auto* p = reinterpret_cast<const u8*>(a);
    return p[-5] == 0xE8 || (p[-2] == 0xFF && (p[-1] & 0x38) == 0x10) || (p[-3] == 0xFF && (p[-2] & 0x38) == 0x10) ||
           (p[-6] == 0xFF && (p[-5] & 0x38) == 0x10);
}
} // namespace
#endif

std::vector<Writer> WatchWrites(std::span<const u64> addrs, u32 size, const std::function<void()>& during) {
    std::vector<Writer> out;
#ifdef _WIN32
    if (!ring || addrs.empty()) return out;
    const u32 n = u32(std::min<size_t>(addrs.size(), 4));
    for (u32 i = 0; i < 4; ++i) traps[i].kind = Off;
    for (u32 i = 0; i < n; ++i) traps[i].address = addrs[i] & ~u64(size - 1), traps[i].size = size, traps[i].hits = 0, traps[i].kind = Write;
    const u64 from = head.load(std::memory_order_acquire);
    gow3_debug_arm();
    during();
    for (u32 i = 0; i < 4; ++i) traps[i].kind = Off;
    gow3_debug_arm();  // disarms every thread and stops the re-arming thread
    const u64 to = head.load(std::memory_order_acquire);
    for (u64 k = to > from + kRecords ? to - kRecords : from; k < to; ++k) {
        const TrapRecord& r = ring[k % kRecords];
        if (r.seq.load(std::memory_order_acquire) != k + 1 || r.slot >= n) continue;
        Writer w{r.rip, {}, 1, r.thread};
        for (u64 q = 0, c = 0; q < r.stack_bytes / 8 && c < 4; ++q)
            if (GuestCode(r.stack[q]) && AfterCall(r.stack[q])) w.callers[c++] = r.stack[q];
        auto it = std::find_if(out.begin(), out.end(), [&](const Writer& o) { return o.rip == w.rip && !std::memcmp(o.callers, w.callers, sizeof(w.callers)); });
        if (it != out.end()) ++it->count;
        else out.push_back(w);
    }
    std::sort(out.begin(), out.end(), [](const Writer& a, const Writer& b) { return a.count > b.count; });
#else
    during();
#endif
    return out;
}
} // namespace Gow3::LiveDebug

GOW3_EXPORT const void* gow3_debug() { return Gow3::LiveDebug::ring ? &Gow3::LiveDebug::info : nullptr; }  // null outside debug runs

// Applies traps[] (written by the tool) to every thread and keeps arming new threads while any trap is on.
GOW3_EXPORT u32 gow3_debug_arm() {
#ifdef _WIN32
    using namespace Gow3::LiveDebug;
    if (!ring) return 0;  // not installed (a run without debug)
    const u32 written = ArmThreads(false);
    if (Any() && !rearm.joinable())
        rearm = std::jthread([](std::stop_token stop) {
            while (!stop.stop_requested() && Any()) { std::this_thread::sleep_for(std::chrono::milliseconds(250)); ArmThreads(true); }
        });
    if (!Any() && rearm.joinable()) { rearm.request_stop(); rearm.join(); }
    return written;
#else
    return 0;
#endif
}

// The guest modules the linker loaded (EBOOT first, then libc, libSceFios2...): file stem, base, mapped size; for the
// tool to name addresses inside them with their own decompilation.
struct ModuleRecord {
    char name[64];
    u64 base, size;
};
GOW3_EXPORT const void* gow3_modules(u64* count) {
    static std::vector<ModuleRecord> table;
    table.clear();
    const auto* linker = Common::Singleton<Core::Linker>::Instance();
    for (s32 i = 0; const Core::Module* m = linker->GetModule(i); ++i) {
        ModuleRecord r{{}, m->GetBaseAddress(), m->aligned_base_size};
        std::snprintf(r.name, sizeof(r.name), "%s", m->file.stem().string().c_str());
        table.push_back(r);
    }
    *count = table.size();
    return table.data();
}

// Ends the process the way a bug would, to check the crash dumps (main/entry.cpp): 1 std::abort (the renderer's ASSERT),
// 2 a write through a null pointer (an unhandled exception), 3 std::terminate. Nothing happens unless a tool calls it.
GOW3_EXPORT void gow3_debug_crash(u32 kind) {
    if (!Gow3::DebugEnabled()) return;
    if (kind == 1) std::abort();
    if (kind == 2) *static_cast<volatile u32*>(nullptr) = 0;
    if (kind == 3) std::terminate();
}
