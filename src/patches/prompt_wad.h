// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string_view>
#include <vector>

// R_UI.PROMPTS.WAD from the game's own R_UI.WAD and R_LANG_EN.WAD.
namespace Gow3::PromptModels {
// The G3_PROMPTS record's version: raise it whenever the generated meshes or textures change, so older files are made again.
inline constexpr std::uint32_t kFormat = 9;
inline constexpr char kDpadTexture[] = "TXBF2035D0.1F5248F7.dds";
inline constexpr std::uint32_t kDpadSize = 128;  // four 64x64 menu keys
inline constexpr std::uint32_t kUiWadLimit = 40 * 1024 * 1024;
inline constexpr std::uint32_t kVariantCount = 51;  // 19 3D world prompts + 32 2D menu/tutorial/PUM prompt variants
inline constexpr std::uint32_t kTextureMenu = 1;    // BC3/DXT5 unlit menu key texture (vs BC1 3D world atlas)
inline constexpr std::uint32_t kTexturePartial = 2; // BC1 atlas where only listed regions are patched (preserving unrelated icons)

struct AtlasPatch {
    std::uint16_t x0, y0, x1, y1;
    std::span<const std::uint8_t> rgb;  // (x1 - x0) * (y1 - y0) * 3 bytes
};

// Writes `output` from the local WADs. Logs unavailable or incompatible prompt assets.
bool BuildWad(const std::filesystem::path& ui_wad, const std::filesystem::path& output);
std::uint32_t ExpectedBlockBytes(std::uint32_t w, std::uint32_t h, std::uint32_t mips, bool bc3);
void EncodeBc1Block(const std::uint8_t (&texels)[16][3], std::uint8_t* out);
void EncodeBc3Block(const std::uint8_t (&texels)[16][4], std::uint8_t* out);
std::vector<std::uint8_t> PatchBc1Atlas(std::span<const std::uint8_t> base, std::uint32_t w, std::uint32_t h, std::uint32_t mips,
                                        std::span<const AtlasPatch> patches);
void PaintKeycap(std::span<const std::uint8_t> legend, std::uint8_t* rgba, int stride, int w, int h,
                 std::array<std::uint8_t, 3> ink = {250, 245, 229});
std::vector<std::uint8_t> KeyLegend(std::string_view label, int w, int h, float max_height = 0.85f, float max_width = 0.84f,
                                    bool aspect_correct = false);
std::vector<std::vector<std::uint8_t>> CleanPumCells(std::span<const std::uint8_t> native_bc1, std::uint32_t w, std::uint32_t h,
                                                     std::span<const std::array<int, 4>> cells);
std::vector<std::uint8_t> GameGlyphCoverage(const std::filesystem::path& lang_wad, std::string_view label, int w, int h,
                                            float cap_frac = 0.39f, float max_w = 0.65f, float max_h = 0.52f);
std::vector<std::uint8_t> PaintPumBadge(std::span<const std::uint8_t> base_rgb, std::span<const std::uint8_t> cov, int w, int h);
// R_UI's bumper fire with its top and bottom bands thinned in place (false: not the expected native payload).
bool ThinBumperFire(std::span<std::uint8_t> payload);
// R_PERM's in-world circle prompt: its coin made round in place (false: not the expected native payload), and the native
// circle symbol redrawn at `size` as a BC1 mip chain.
bool RoundCoin(std::span<std::uint8_t> payload);
std::vector<std::uint8_t> CircleSymbol(std::uint32_t size, std::uint32_t mips);
// Its Xbox face (the B of an Xbox 360 face button) as a BC1 mip chain, and its keyboard face (RGB) for a key's legend.
std::vector<std::uint8_t> CircleXboxB(std::uint32_t size, std::uint32_t mips);
std::vector<std::uint8_t> CircleKeyFace(const std::filesystem::path& lang_wad, std::string_view label, std::uint32_t size);
inline constexpr std::uint32_t kTextureCircle = 4;  // R_PERM's circle prompt texture: its keyboard face is CircleKeyFace

enum class InstrumentTexture { Diffuse, Normal, Gray, Light };
std::vector<std::uint8_t> PatchInstrumentBase(std::span<const std::uint8_t> native, std::uint32_t w, std::uint32_t h,
                                              std::uint32_t mips, InstrumentTexture kind);
std::vector<std::uint8_t> PatchInstrumentDiffuse(std::span<const std::uint8_t> native, std::uint32_t w, std::uint32_t h,
                                                 std::uint32_t mips, const std::filesystem::path& lang_wad,
                                                 std::span<const std::string_view> key_labels = {});
}
