// SPDX-License-Identifier: GPL-2.0-or-later
// EBOOT 6E72330E9092E5164049B865E5568F2D450904001A73FE0A2F4B39194C195B3C (VA = 0x01000000 + RVA).
#include "patches/hooks_internal.h"
#include "debug/live_boom.h"
#include "debug/live_debug.h"
#include "main/host.h"
#include "patches/extras.h"
#include <algorithm>
#include <format>
#include <stdexcept>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif

namespace Gow3 {
namespace Hooks {
uintptr_t guest_base;

// Copies a verified prologue into executable memory followed by a jump back past it; `branch` is the offset of
// one rel32 call or conditional branch inside the prologue, retargeted through an absolute jump.
void* PrepareTrampoline(u64 rva, std::span<const u8> prologue, u32 branch) {
    const auto* entry = Guest<const u8*>(rva);
    if (std::memcmp(entry, prologue.data(), prologue.size()))
        throw std::runtime_error(std::format("Engine prologue at RVA {:#x} does not match EBOOT", rva));
    std::vector<u8> code(prologue.size() + 14 + (branch ? 14 : 0));
    std::copy(prologue.begin(), prologue.end(), code.begin());
    const auto jump = [&](size_t at, uintptr_t target) {
        code[at] = 0xff; code[at + 1] = 0x25;
        std::memcpy(code.data() + at + 6, &target, sizeof(target));
    };
    jump(prologue.size(), reinterpret_cast<uintptr_t>(entry + prologue.size()));
    if (branch) {
        const u32 end = branch + (prologue[branch] == 0xe8 ? 5 : 6);
        s32 displacement;
        std::memcpy(&displacement, prologue.data() + end - 4, sizeof(displacement));
        jump(prologue.size() + 14, reinterpret_cast<uintptr_t>(entry + end + displacement));
        displacement = s32(prologue.size() + 14 - end);
        std::memcpy(code.data() + end - 4, &displacement, sizeof(displacement));
    }
#ifdef _WIN32
    auto* allocation = VirtualAlloc(nullptr, code.size(), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!allocation) throw std::runtime_error("Allocate engine trampoline");
    std::memcpy(allocation, code.data(), code.size());
    DWORD old{};
    if (!VirtualProtect(allocation, code.size(), PAGE_EXECUTE_READ, &old) ||
        !FlushInstructionCache(GetCurrentProcess(), allocation, code.size()))
        throw std::runtime_error("Publish engine trampoline");
#else
    auto* allocation = mmap(nullptr, code.size(), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (allocation == MAP_FAILED) throw std::runtime_error(HostError("Allocate engine trampoline"));
    std::memcpy(allocation, code.data(), code.size());
    if (mprotect(allocation, code.size(), PROT_READ | PROT_EXEC) != 0) {
        const auto error = HostError("Publish engine trampoline");
        munmap(allocation, code.size());
        throw std::runtime_error(error);
    }
#endif
    return allocation;
}
} // namespace Hooks

void InstallHooks(Core::Module& eboot, const Config& config) {
    using namespace Hooks;
    guest_base = eboot.GetBaseAddress();
    if (DebugEnabled()) {  // tools/gowscope's live support and the boom detector: debug runs only
        LiveDebug::Install(eboot, guest_base);
        LiveBoom::Install(guest_base);
    }

    Detours detours;
    AddFrameHooks(detours, config);
    AddGameplayHooks(detours, config);
    AddDisplayHooks(detours, config);
    AddDiagnosticHooks(detours);
    AddTitleMenuHooks(detours, config);
    AddPromptHooks(detours);
    AddCutContentHooks(detours);

    std::vector<MemoryPatch> patches;
    for (const auto [rva, target] : detours) {
        // jmp qword ptr [rip+0]; dq target
        std::vector<u8> jump{0xff, 0x25, 0, 0, 0, 0};
        const auto address = reinterpret_cast<u64>(target);
        jump.insert(jump.end(), reinterpret_cast<const u8*>(&address), reinterpret_cast<const u8*>(&address) + 8);
        patches.push_back({rva, {Guest<const u8*>(rva), Guest<const u8*>(rva) + jump.size()}, std::move(jump)});
    }
    AddFramePatches(eboot, patches, config);
    AddDisplayPatches(patches);
    AddPowerUpMenuPatches(eboot, patches);
    MemoryPatcher(eboot).Apply(patches, "hooks");
    Log("Job queue patched: spin loops at 011A5910, 011A59D0, 011A5D70 and 011A5E30 pause and yield; 011A5DF6 unlocks before "
        "signaling; 01166003 keeps unchanged color correction LUT halves");
    if (DebugEnabled()) Log(std::format("Installed {} game detours", detours.size()));
    Extras::InstallHooks(eboot);
}
} // namespace Gow3
