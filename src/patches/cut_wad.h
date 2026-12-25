// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>
#include <filesystem>
#include <string_view>

// The hero's WAD with the cut Blade of Olympus moves restored, from the game's own R_HERO0x.WAD and R_KRATOSFEAR10.WAD.
namespace Gow3::CutContent {
std::uint32_t Hash(std::string_view name);  // the game's name hash (011E4CA0)
std::uint16_t Half(float v);             // for zero and normal values

enum Part : std::uint32_t { Combos = 1, Specials = 2, Blast = 4 };  // the switches of the menu, as a mask

// The block appended to the hero's script data: which branches each part turns on, switched in memory while the game runs.
inline constexpr std::uint32_t kMagic = 0x55433347;    // "G3CU"
inline constexpr std::uint32_t kVersion = 7;           // raise it whenever the generated WAD changes: older files are made again
inline constexpr std::uint32_t kScriptBytes = 1977408; // DC_WAD_R_Hero as shipped; the block starts here
inline constexpr std::uint32_t kExportHash = 0x8632b5, kExportOffset = 0x488;  // an exported record of it, to find it in memory
struct Header {
    std::uint32_t magic, version, applied, gates, gate_count, tiers, tier_count;  // offsets are from the header
    std::uint32_t leap_height;  // in the godOlympusJumpSlash clip: the half with the height of the whole body, for cut_content.cpp to move
};
struct Gate { std::uint32_t at, part, off, on; };  // the u32 at script data + `at` is `on` while the part is, else `off`
// A row of SCR_GodModeComboBlast's table (the shipped tables are empty): the last one whose hits the counter reaches is used.
struct BlastTier {
    std::int16_t hits, pad;
    float damage;                 // per tick
    std::int8_t ticks, pad2;      // per second
    std::int16_t kind;            // attack type (-1: none)
    float seconds, radius;
    std::uint32_t joint;
    std::uint16_t air[3], ground[3];  // halves: push, gravity, spin
};
static_assert(sizeof(Header) == 32 && sizeof(Gate) == 16 && sizeof(BlastTier) == 0x24);

// Whether `output` was made from these two files by this version.
bool Current(const std::filesystem::path& hero, const std::filesystem::path& fear, const std::filesystem::path& output);
// Writes `output`. Logs and returns false when the game's files are not the expected ones.
bool BuildWad(const std::filesystem::path& hero, const std::filesystem::path& fear, const std::filesystem::path& output);
}
