// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstddef>
#include "main/config.h"
#include "orbis/common/types.h"

namespace Core {
class Module;
}

namespace Gow3::Extras {

enum class Toggle : size_t {
    InfiniteHealth,
    InfiniteMagic,
    InfiniteItem,
    InfiniteRage,
    MaxRedOrbs,
    InfiniteDoubleJumps,
    UnlockChaos,
    AutoQte,
    BalancedRage,
    CutCombos,
    CutSpecials,
    CutBlast,
    MotionBlur,
    DepthOfField,
    Bloom,
    LighterParticles,
    Count
};

void LoadFromConfig(const Config& config);
void WriteToConfig(Config& config);
void InstallHooks(Core::Module& eboot);

u32 Vibration();
void SetVibration(u32 percent);
// Gamepad input while the window is in the background (players with the game on another monitor).
bool ControllerInBackground();
void SetControllerInBackground(bool enabled);
// The DLAA/DLSS preset, applied live: the renderer recreates its NGX feature at the next evaluation.
DlssPreset Preset();
void SetPreset(DlssPreset preset);
// The FSR SDK provider version name ("auto": the SDK's choice), applied live like the preset. The generation
// changes with each Set, so the renderer re-reads the name only then.
std::string FsrVersion();
void SetFsrVersion(std::string_view name);
u32 FsrVersionGeneration();
// Sharpening of the 3D scene in percent (SharpnessLevels, 0 is off), applied live.
u32 Sharpness();
void SetSharpness(u32 percent);

bool Enabled(Toggle toggle);
void SetEnabled(Toggle toggle, bool enabled);
bool Available(Toggle toggle);

// Damage multiplier cheats in percent (DamageScales, 100 is off), applied live.
enum class Damage : size_t { Dealt, Taken };
u32 DamageScale(Damage damage);
void SetDamageScale(Damage damage, u32 percent);
bool DamageAvailable();

void ResetCheats();
void Save();

} // namespace Gow3::Extras
