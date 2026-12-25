// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "patches/hooks.h"
#include "patches/memory_patcher.h"
#include <cstring>
#include <utility>
#include <vector>
#ifndef _WIN32
#include <strings.h>
#endif

namespace Gow3::Hooks {
using Detours = std::vector<std::pair<u64, const void*>>;

extern uintptr_t guest_base;
template <class T> T Guest(u64 rva) { return reinterpret_cast<T>(guest_base + rva); }
inline u32 Caller(void* address) { return u32(reinterpret_cast<uintptr_t>(address) - guest_base + 0x1000000); }
[[gnu::always_inline]] inline int CompareCaseInsensitive(const char* lhs, const char* rhs) {
#ifdef _WIN32
    return _stricmp(lhs, rhs);
#else
    return strcasecmp(lhs, rhs);
#endif
}

void* PrepareTrampoline(u64 rva, std::span<const u8> prologue, u32 branch = 0);
void AddFrameHooks(Detours& detours, const Config& config);
void AddFramePatches(Core::Module& eboot, std::vector<MemoryPatch>& patches, const Config& config);
void AddGameplayHooks(Detours& detours, const Config& config);
void GuardPlayerStalls();
void AddDisplayHooks(Detours& detours, const Config& config);
void AddDisplayPatches(std::vector<MemoryPatch>& patches);
void AddDiagnosticHooks(Detours& detours);
void AddTitleMenuHooks(Detours& detours, const Config& config);
void AddPowerUpMenuPatches(Core::Module& eboot, std::vector<MemoryPatch>& patches);
bool RefreshMenuLanguage();
void AddPromptHooks(Detours& detours);
void AddCutContentHooks(Detours& detours);
} // namespace Gow3::Hooks
