// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <functional>
#include <span>
#include <vector>
#include "orbis/common/types.h"

namespace Core { class Module; }

namespace Gow3::LiveDebug {
// Debug-register traps and a probe arena for tools/gowscope, owned by the port so nothing a tool leaves behind can end
// the process: the exception handler stays for the whole run, a trap nobody owns is disarmed where it fires, every hit
// is a register snapshot in a ring the tool reads (no tool code runs in the exception), and the arena sits within
// rel32 of the EBOOT for inline probe stubs. Exported as gow3_debug() / gow3_debug_arm().
void Install(Core::Module& eboot, uintptr_t guest_base);  // debug runs only (hooks.cpp)

struct Writer {
    u64 rip;         // live address after the writing instruction (a data trap stops after it; a rep movs/stos: on it)
    u64 callers[4];  // return addresses on the stack at the hit (guest code after a call), nearest first
    u32 count, thread;
};
// Port-owned hardware write watch on up to 4 addresses while `during` runs (it lets the game run: a frozen game is
// stepped); writers by instruction and callers. Takes all four trap slots meanwhile. False/empty when not installed.
std::vector<Writer> WatchWrites(std::span<const u64> addrs, u32 size, const std::function<void()>& during);
}
