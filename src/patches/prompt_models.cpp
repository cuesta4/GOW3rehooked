// SPDX-License-Identifier: GPL-2.0-or-later
#include "patches/prompt_models.h"
#include "input/input_handler.h"
#include "main/config.h"
#include "main/host.h"
#include "main/image_resize.h"
#include "orbis/core/memory.h"
#include "patches/hooks_internal.h"
#include "patches/prompt_wad.h"
#include "ui/controls_ui.h"
#include "ui/imgui_core.h"
#include <algorithm>
#include <array>
#include <bit>
#include <format>
#include <fstream>
#include <memory>
#include <mutex>
#include <stb_image.h>
#include <tuple>
#include <unordered_map>
#include <vector>

#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include "imstb_truetype.h"

namespace Gow3::PromptModels {
namespace {
enum Mode : int { PlayStation, Xbox, Keyboard };
using ImGui::Core::ControllerImage;
constexpr std::string_view kControllerTexture = "TXCE352DC5.E93C485F.dds";
std::array<std::vector<u8>, size_t(ControllerImage::Count)> controller_images;

struct Region { std::string binding; u16 x0, y0, x1, y1; bool flipped; };
struct Texture {
    std::string name;
    u32 width, height, mips, flags;
    std::vector<u8> native, xbox;  // linear BC1/BC3 mip chains
    std::vector<Region> regions;   // the keyboard keys' legends
    std::vector<u64> objects;      // the resident textures of the name (011C8750's 128-byte objects); R_PERM has a circle
    int shown = -1;                // the mode its pixels show
    u32 legends = 0;               // the input config generation of its keyboard legends
};

// A part of a native mesh: its stream entries (12 bytes each: pool handle, encoding, size) and its segment (vertices,
// triangles << 8 | flags, s32 offset of the indices from this field, flags); the variants' resident counterparts.
struct Part {
    u8* streams;
    u8* segment;
    u16 count;
    std::vector<u8> native;                 // the streams then the segment, as loaded
    std::array<const u8*, 2> streams_of{};  // Xbox, keyboard
    std::array<const u8*, 2> segment_of{};
};
struct Site { u8* mesh = nullptr; std::vector<Part> parts; };

// A prompt legend drawn by the game's text: its SCR_UIText script record and the text object it made (010F9C00's
// 0x6B0-byte object: a copy of the record's text block at +0x550, the string at +0x554, its scale at +0x590).
constexpr size_t kTextString = 0x554, kTextLength = 0x3c, kTextScale = 0x590;
struct Text {
    std::string script, xbox, binding;
    u64 record = 0;  // the resident script record
    u8* object = nullptr;
    std::array<char, kTextLength> native{};
    float scale = 1;
};

std::mutex lock;
std::filesystem::path wad_path, lang_wad_path;
bool loaded = false;
bool start_token_ready = false;
u32 key_face = 0, key_ink = 0;
std::vector<Texture> textures;
std::vector<Text> texts;
std::unordered_map<std::string, u64> early;  // textures created before R_UI opened (R_PERM's circle), by name
std::unordered_map<std::string, Site> sites;  // by the native mesh's name (MG_...)
std::atomic<u32> captures{0};
// R_PERM's in-world circle prompt: its texture is made at kCoinSize under a name of its own (kCoinTexture, set in the texture
// and in its one material): the game resolves a texture by name, first loaded first, so R_UI's QTE circle button used to
// draw R_PERM's copy. It keeps its own 128 copy of kCircleTexture now.
constexpr std::string_view kCircleTexture = "TX9D590CC8.27D5BB88.dds", kCoinTexture = "TX9D590CC9.27D5BB88.dds";
constexpr std::string_view kCoinMaterial = "MAT_minicircle_minigamecirclebutton";
constexpr u32 kCoinSize = 512, kCoinMips = 10;
std::vector<u8> coin_symbol, coin_header, coin_payload;
struct Instrument {
    std::string_view name;
    u32 width, height, mips;
    InstrumentTexture kind;
    std::vector<u8> native, xbox;
    std::vector<u64> objects;
    int shown = -1;
    u32 legends = 0;
};
// OLY150 area-WAD music instrument / swordtrack button maps: 2 diffuses (per-mode) + 3 shared flat maps.
std::array<Instrument, 5> instruments{{
    {"TX2CDFA5F8.F2C4FECB.dds", 2048, 2048, 11, InstrumentTexture::Diffuse},
    {"TX0C09B6DB.7485CA2D.dds", 2048, 2048, 11, InstrumentTexture::Diffuse},
    {"TXF489D97F.2CBA0C02.dds", 2048, 2048, 11, InstrumentTexture::Normal},
    {"TX4158CBF9.70725051.dds", 2048, 2048, 11, InstrumentTexture::Gray},
    {"TXEACA5E71.B9CB5700.dds", 512, 512, 9, InstrumentTexture::Light},
}};
std::atomic<bool> active{false}, pending_text_rebuild{false};
std::atomic<int> current_mode{PlayStation};

template <class T> T Read(const u8* p) { T v; std::memcpy(&v, p, sizeof(v)); return v; }

// Calls f(streams, count, segment) for each part of a resident mesh (011E8E30's copy of the payload's CPU part: the
// group table at +0x18, groups, LOD, part table and the mesh descriptor after each 0x20-byte part header; the loader made
// the part's mesh offset an address and the stream offsets pool handles).
template <class F> bool ForEachPart(u8* mesh, F&& f) {
    const u32 size = Read<u32>(mesh + 4);
    const auto inside = [&](const u8* p) { return p >= mesh && p < mesh + size; };
    for (u16 g = 0, groups = Read<u16>(mesh + 8); g < groups; ++g) {
        u8* group = mesh + Read<u32>(mesh + 0x18 + 4 * g);
        u8* lod = group + Read<u32>(group + 4);
        u8* table = lod + 16 + Read<u32>(lod + 16);
        if (!inside(group) || !inside(lod) || !inside(table)) return false;
        for (u16 j = 0, parts = Read<u16>(lod + 4); j < parts; ++j) {
            u8* part = table + 4 * j + Read<s32>(table + 4 * j);
            u8* descriptor = part + 0x20;
            if (!inside(part) || Read<u64>(part + 0x18) != reinterpret_cast<u64>(descriptor)) return false;
            u8* streams = descriptor + 20 + Read<u32>(descriptor + 20);
            u8* segment = descriptor + 0x18 + Read<u32>(descriptor + 0x18);
            if (!inside(streams) || !inside(segment) || Read<u16>(descriptor + 8) != 1) return false;
            f(streams, Read<u16>(descriptor), segment);
        }
    }
    return true;
}

// The metadata record follows the original WAD, and the mesh records extend to EOF.
bool Load(const std::filesystem::path& path, u64 ui_size) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    const auto file_size = in.tellg();
    u8 header[64];
    if (file_size < std::streamoff(ui_size + sizeof(header)) || file_size > kUiWadLimit ||
        !in.seekg(ui_size) || !in.read(reinterpret_cast<char*>(header), sizeof(header)) || Read<u32>(header) != 0x16 ||
        std::memcmp(header + 8, "G3_PROMPTS", sizeof("G3_PROMPTS")))
        return false;
    const u32 size = Read<u32>(header + 4);
    if (size < 24 || ui_size + sizeof(header) + size > u64(file_size)) return false;
    std::vector<u8> data(size);
    if (!in.read(reinterpret_cast<char*>(data.data()), data.size()) || std::memcmp(data.data(), "G3PM", 4) ||
        Read<u32>(data.data() + 4) != kFormat)
        return false;
    const u8* p = data.data() + 8;
    const auto end = data.data() + data.size();
    const u32 count = Read<u32>(p + 8), text_count = Read<u32>(p + 12);
    if (count != 20 || text_count != 2) return false;
    p += 16;
    decltype(textures) cached_textures;
    decltype(texts) cached_texts;
    decltype(sites) cached_sites;
    const auto blob = [&](u32 offset, u32 size) {
        return offset && offset + u64(size) <= data.size() ? std::vector<u8>(data.data() + offset, data.data() + offset + size)
                                                           : std::vector<u8>{};
    };
    for (u32 i = 0; i < count; ++i) {
        if (end - p < 64) return false;
        Texture t{std::string(reinterpret_cast<const char*>(p), strnlen(reinterpret_cast<const char*>(p), 32))};
        t.width = Read<u32>(p + 32), t.height = Read<u32>(p + 36), t.mips = Read<u32>(p + 40);
        const u32 size = Read<u32>(p + 44);
        t.flags = Read<u32>(p + 60);
        if (!t.width || !t.height || t.width > 1024 || t.height > 1024 ||
            !t.mips || t.mips > u32(std::bit_width(std::max(t.width, t.height))))
            return false;
        if (size != ExpectedBlockBytes(t.width, t.height, t.mips, (t.flags & kTextureMenu) != 0)) return false;
        t.native = blob(Read<u32>(p + 48), size), t.xbox = blob(Read<u32>(p + 52), size);
        const u32 regions = Read<u32>(p + 56);
        p += 64;
        if (t.native.empty() || t.xbox.empty() || regions > (end - p) / 28) return false;
        for (u32 r = 0; r < regions; ++r, p += 28) {
            Region region{std::string(reinterpret_cast<const char*>(p), strnlen(reinterpret_cast<const char*>(p), 16)),
                          Read<u16>(p + 16), Read<u16>(p + 18), Read<u16>(p + 20), Read<u16>(p + 22), (Read<u32>(p + 24) & 1) != 0};
            if (region.x0 >= region.x1 || region.y0 >= region.y1 || region.x1 > t.width || region.y1 > t.height) return false;
            t.regions.push_back(std::move(region));
        }
        cached_textures.push_back(std::move(t));
    }
    const auto field = [](const u8* at, size_t size) { return std::string(reinterpret_cast<const char*>(at), strnlen(reinterpret_cast<const char*>(at), size)); };
    if (text_count > (end - p) / 64) return false;
    for (u32 i = 0; i < text_count; ++i, p += 64) cached_texts.push_back({field(p, 32), field(p + 32, 16), field(p + 48, 16)});
    u64 at = ui_size + sizeof(header) + ((data.size() + 15) & ~15ull);
    for (u32 i = 0; i < kVariantCount; ++i) {
        if (at + sizeof(header) > u64(file_size) || !in.seekg(at) || !in.read(reinterpret_cast<char*>(header), sizeof(header))) return false;
        const auto* name_bytes = reinterpret_cast<const char*>(header + 8);
        const std::string_view name{name_bytes, strnlen(name_bytes, sizeof(header) - 8)};
        const u32 bytes = Read<u32>(header + 4);
        if (Read<u32>(header) != 0x520001 || !bytes || name.size() < 5 || !(name.starts_with(" MX_") || name.starts_with(" MK_")))
            return false;
        cached_sites.try_emplace("MG_" + std::string(name.substr(4)));
        at += sizeof(header) + ((bytes + 15ull) & ~15ull);
    }
    if (at != u64(file_size)) return false;
    key_face = Read<u32>(data.data() + 8), key_ink = Read<u32>(data.data() + 12);
    if (!coin_symbol.empty())  // R_PERM's coin texture at its own size: the keyboard legend over the whole face
        cached_textures.push_back({std::string(kCoinTexture), kCoinSize, kCoinSize, kCoinMips, kTextureCircle, coin_symbol,
                                   CircleXboxB(kCoinSize, kCoinMips),
                                   {{"circle", 0, 0, u16(kCoinSize), u16(kCoinSize), false}}});
    textures = std::move(cached_textures), texts = std::move(cached_texts), sites = std::move(cached_sites);
    for (auto& t : textures)
        if (const auto e = early.find(t.name); e != early.end()) t.objects.push_back(e->second), t.shown = PlayStation;
    loaded = true;
    active.store(true, std::memory_order_release);
    Log(std::format("Prompt models: {} textures, {} meshes with Xbox or keyboard versions, {} texts", textures.size(), sites.size(),
                    texts.size()));
    return true;
}

void Write(u8* at, const void* bytes, size_t size) {
    if (!std::memcmp(at, bytes, size)) return;
    Core::Memory::Instance()->InvalidateMemory(reinterpret_cast<VAddr>(at), size);  // reopens the GPU-tracked pages
    std::memcpy(at, bytes, size);
}

void Show(Part& part, int mode) {
    const int v = mode - 1;
    if (v < 0 || !part.streams_of[v]) {
        Write(part.streams, part.native.data(), part.count * 12u);
        return Write(part.segment, part.native.data() + part.count * 12u, 16);
    }
    const u8* segment = part.segment_of[v];
    const s64 indices = reinterpret_cast<s64>(segment + 8 + Read<s32>(segment + 8)) - reinterpret_cast<s64>(part.segment + 8);
    if (indices != s32(indices)) return;
    u8 replaced[16];
    std::memcpy(replaced, segment, 16);
    const s32 offset = s32(indices);
    std::memcpy(replaced + 8, &offset, 4);
    Write(part.streams, part.streams_of[v], part.count * 12u);
    Write(part.segment, replaced, 16);
}

// ---- Keyboard legends: the game's GoWIII_en letters on the 3D keys (Cinzel Bold on the menu keys and as a fallback), then the
// mip chain the native uploader takes ----

stbtt_fontinfo* Font() {
    static stbtt_fontinfo font;
    static const bool ready = [] {
        const auto ttf = ImGui::Core::CinzelBoldFont();
        return stbtt_InitFont(&font, ttf.data(), stbtt_GetFontOffsetForIndex(ttf.data(), 0)) != 0;
    }();
    return ready ? &font : nullptr;
}

float LineWidth(stbtt_fontinfo* font, std::string_view text, float scale) {
    int width = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        int advance, bearing;
        stbtt_GetCodepointHMetrics(font, u8(text[i]), &advance, &bearing);
        width += advance + (i + 1 < text.size() ? stbtt_GetCodepointKernAdvance(font, u8(text[i]), u8(text[i + 1])) : 0);
    }
    return width * scale;
}

// Coverage (0..255) of the label centered in a w x h key face; two lines when one would be too small.
} // namespace

std::vector<u8> KeyLegend(std::string_view label, int w, int h, float max_height, float max_width, bool aspect_correct) {
    std::vector<u8> coverage(size_t(w) * h);
    auto* font = Font();
    if (!font || label.empty()) return coverage;
    int ascent, descent, gap;
    stbtt_GetFontVMetrics(font, &ascent, &descent, &gap);
    const float aspect_x = aspect_correct ? float(w) / float(h) : 1.f;
    std::vector<std::string_view> lines{label};
    float scale_y = stbtt_ScaleForPixelHeight(font, h * max_height);
    scale_y *= std::min(1.f, w * max_width / std::max(1.f, LineWidth(font, label, scale_y * aspect_x)));
    if (const auto space = label.rfind(' '); space != label.npos && scale_y < stbtt_ScaleForPixelHeight(font, h * (max_height * 0.53f))) {
        lines = {label.substr(0, space), label.substr(space + 1)};
        scale_y = stbtt_ScaleForPixelHeight(font, h * (max_height * 0.58f));
        scale_y *= std::min(1.f, w * max_width / std::max(1.f, std::max(LineWidth(font, lines[0], scale_y * aspect_x),
                                                                       LineWidth(font, lines[1], scale_y * aspect_x))));
    }
    const float scale_x = scale_y * aspect_x;
    const float cap = ascent * scale_y * 0.72f, pitch = cap * 1.45f;  // Cinzel is all capitals
    float baseline = (h + cap) * 0.5f - pitch * (lines.size() - 1) * 0.5f;
    for (const auto line : lines) {
        float x = (w - LineWidth(font, line, scale_x)) * 0.5f;
        for (size_t i = 0; i < line.size(); ++i) {
            const int c = u8(line[i]);
            int advance, bearing, gw, gh, gx, gy;
            stbtt_GetCodepointHMetrics(font, c, &advance, &bearing);
            const float shift = x - std::floor(x);
            if (u8* glyph = stbtt_GetCodepointBitmapSubpixel(font, scale_x, scale_y, shift, 0, c, &gw, &gh, &gx, &gy)) {
                for (int y = 0; y < gh; ++y)
                    for (int col = 0; col < gw; ++col) {
                        const int px = int(std::floor(x)) + gx + col, py = int(baseline) + gy + y;
                        if (px >= 0 && py >= 0 && px < w && py < h)
                            coverage[size_t(py) * w + px] = std::max(coverage[size_t(py) * w + px], glyph[y * gw + col]);
                    }
                stbtt_FreeBitmap(glyph, nullptr);
            }
            x += advance * scale_x + (i + 1 < line.size() ? stbtt_GetCodepointKernAdvance(font, c, u8(line[i + 1])) * scale_x : 0);
        }
        baseline += pitch;
    }
    return coverage;
}

namespace {
// A key's name on prompt keys: one to four characters (ControlsUi::KeyLabel's names abbreviated).
std::string ShortLabel(std::string_view label) {
    static constexpr std::pair<std::string_view, std::string_view> kShort[]{
        {"SPACE", "SPC"}, {"ENTER", "ENT"}, {"BACKSPACE", "BKSP"}, {"DELETE", "DEL"}, {"INSERT", "INS"}, {"PAGE UP", "PGUP"},
        {"PAGE DOWN", "PGDN"}, {"DOWN", "DN"}, {"LEFT", "LFT"}, {"RIGHT", "RGT"}, {"L SHIFT", "SHFT"}, {"R SHIFT", "SHFT"},
        {"L CTRL", "CTRL"}, {"R CTRL", "CTRL"}, {"L ALT", "ALT"}, {"R ALT", "ALT"}, {"L WIN", "WIN"}, {"R WIN", "WIN"},
        {"CAPS LOCK", "CAPS"}, {"PRINT SCR", "PRSC"}, {"SCROLL LOCK", "SCRL"}, {"PAUSE", "PAUS"}, {"NUM ENTER", "NENT"},
        {"MOUSE 1", "M1"}, {"MOUSE 2", "M2"}, {"MOUSE 3", "M3"}, {"MOUSE 4", "M4"}};
    if (const auto it = std::ranges::find(kShort, label, &std::pair<std::string_view, std::string_view>::first); it != std::end(kShort))
        return std::string(it->second);
    std::string out;
    for (const char ch : label)
        if (ch != ' ' && out.size() < 4) out += ch;
    return out;
}

std::vector<u8> EncodePixels(const Texture& t, std::vector<u8> px);

std::vector<u8> KeyboardPixels(const Texture& t) {
    if (t.flags & kTexturePartial) {
        std::vector<std::array<int, 4>> cells;
        std::vector<std::string> labels;
        cells.reserve(t.regions.size()), labels.reserve(t.regions.size());
        for (const auto& r : t.regions) {
            if (r.x0 >= r.x1 || r.y0 >= r.y1 || r.x1 > t.width || r.y1 > t.height) continue;
            const auto keys = Input::KeyboardBindings(r.binding);
            labels.push_back(keys.empty() ? std::string{} : ShortLabel(ControlsUi::KeyLabel(keys.front())));
            cells.push_back({int(r.x0), int(r.y0), int(r.x1), int(r.y1)});
        }
        const auto bases = CleanPumCells(t.native, t.width, t.height, cells);
        std::vector<std::vector<u8>> rgbs;
        std::vector<AtlasPatch> patches;
        rgbs.reserve(bases.size()), patches.reserve(bases.size());
        for (size_t i = 0; i < bases.size(); ++i) {
            const int rw = cells[i][2] - cells[i][0], rh = cells[i][3] - cells[i][1];
            const auto cov = GameGlyphCoverage(lang_wad_path, labels[i], rw, rh);
            rgbs.push_back(PaintPumBadge(bases[i], cov, rw, rh));
            patches.push_back({u16(cells[i][0]), u16(cells[i][1]), u16(cells[i][2]), u16(cells[i][3]), rgbs.back()});
        }
        return PatchBc1Atlas(t.native, t.width, t.height, t.mips, patches);
    }
    const bool menu = (t.flags & kTextureMenu) != 0;
    const int ch = menu ? 4 : 3;
    const u32 w = t.width, h = t.height;
    std::vector<u8> px(size_t(w) * h * ch);
    const u8 face[3]{u8(key_face), u8(key_face >> 8), u8(key_face >> 16)};
    const u8 ink[3]{u8(key_ink), u8(key_ink >> 8), u8(key_ink >> 16)};
    if (menu) {
        for (size_t i = 0; i < size_t(w) * h; ++i) px[i * 4] = px[i * 4 + 1] = px[i * 4 + 2] = 16;
    } else {
        for (size_t i = 0; i < size_t(w) * h; ++i) std::memcpy(&px[i * 3], face, 3);
    }
    for (const auto& r : t.regions) {
        const auto keys = Input::KeyboardBindings(r.binding);
        const std::string label = keys.empty() ? std::string{} : ControlsUi::KeyLabel(keys.front());
        if (t.flags & kTextureCircle) {
            px = CircleKeyFace(lang_wad_path, ShortLabel(label), w);
            break;
        }
        const int rw = r.x1 - r.x0, rh = r.y1 - r.y0;
        if (rw <= 0 || rh <= 0 || r.x1 > w || r.y1 > h) continue;
        if (menu) {
            const auto coverage = KeyLegend(ShortLabel(label), rw, rh, 0.44f, 0.72f, true);
            PaintKeycap(coverage, &px[(size_t(r.y0) * w + r.x0) * 4], int(w) * 4, rw, rh);
            continue;
        }
        const auto coverage = GameGlyphCoverage(lang_wad_path, ShortLabel(label), rw, rh, 0.38f, 0.74f, 0.62f);  // the game's own letters
        for (int y = 0; y < rh; ++y)
            for (int x = 0; x < rw; ++x) {
                const u8 a = coverage[size_t(r.flipped ? rh - 1 - y : y) * rw + (r.flipped ? rw - 1 - x : x)];
                u8* texel = &px[(size_t(r.y0 + y) * w + r.x0 + x) * 3];
                for (int k = 0; k < 3; ++k) texel[k] = u8((face[k] * (255 - a) + ink[k] * a + 127) / 255);
            }
    }
    return EncodePixels(t, std::move(px));
}

std::vector<u8> EncodePixels(const Texture& t, std::vector<u8> px) {
    const bool menu = (t.flags & kTextureMenu) != 0;
    const int ch = menu ? 4 : 3;
    std::vector<u8> out;
    out.reserve(ExpectedBlockBytes(t.width, t.height, t.mips, menu));
    const size_t block_bytes = menu ? 16 : 8;
    for (u32 level = 0, lw = t.width, lh = t.height; level < t.mips; ++level) {
        for (u32 by = 0; by < std::max(1u, (lh + 3) / 4); ++by)
            for (u32 bx = 0; bx < std::max(1u, (lw + 3) / 4); ++bx) {
                out.resize(out.size() + block_bytes);
                u8* dst = out.data() + out.size() - block_bytes;
                if (menu) {
                    u8 texels[16][4];
                    for (u32 i = 0; i < 16; ++i) {
                        const u32 x = std::min(bx * 4 + i % 4, lw - 1), y = std::min(by * 4 + i / 4, lh - 1);
                        std::memcpy(texels[i], &px[(size_t(y) * lw + x) * 4], 4);
                    }
                    EncodeBc3Block(texels, dst);
                } else {
                    u8 texels[16][3];
                    for (u32 i = 0; i < 16; ++i) {
                        const u32 x = std::min(bx * 4 + i % 4, lw - 1), y = std::min(by * 4 + i / 4, lh - 1);
                        std::memcpy(texels[i], &px[(size_t(y) * lw + x) * 3], 3);
                    }
                    EncodeBc1Block(texels, dst);
                }
            }
        if (level + 1 == t.mips) break;
        const u32 nw = std::max(1u, lw / 2), nh = std::max(1u, lh / 2);
        if (t.name == kControllerTexture) {
            px = ImageResize::ResizeRgba(px.data(), lw, lh, nw, nh);
            lw = nw, lh = nh;
            continue;
        }
        std::vector<u8> next(size_t(nw) * nh * ch);
        for (u32 y = 0; y < nh; ++y)
            for (u32 x = 0; x < nw; ++x)
                for (int k = 0; k < ch; ++k) {
                    const auto at = [&](u32 sx, u32 sy) { return px[(size_t(std::min(sy, lh - 1)) * lw + std::min(sx, lw - 1)) * ch + k]; };
                    next[(size_t(y) * nw + x) * ch + k] = u8((at(2 * x, 2 * y) + at(2 * x + 1, 2 * y) + at(2 * x, 2 * y + 1) + at(2 * x + 1, 2 * y + 1) + 2) / 4);
                }
        px = std::move(next), lw = nw, lh = nh;
    }
    return out;
}

std::vector<u8> ControllerPixels(const Texture& t, std::span<const u8> png) {
    int w, h, channels;
    if (png.empty() || !stbi_info_from_memory(png.data(), int(png.size()), &w, &h, &channels) ||
        w <= 0 || h <= 0 || w > 4096 || h > 4096 || (channels != 2 && channels != 4)) return {};
    std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> pixels(
        stbi_load_from_memory(png.data(), int(png.size()), &w, &h, &channels, 4), stbi_image_free);
    if (!pixels) return {};
    int left = w, top = h, right = 0, bottom = 0;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            if (pixels.get()[(y * w + x) * 4 + 3] >= 128) {
                left = std::min(left, x), top = std::min(top, y);
                right = std::max(right, x + 1), bottom = std::max(bottom, y + 1);
            }
    if (right <= left || bottom <= top) return {};
    // MAT_pausecontroller maps a 2:1 texture onto a 16:9 quad. Fit the original visible bounds in display space.
    constexpr double aspect = (16. / 9.) / 2.;
    const int sw = right - left, sh = bottom - top;
    const double scale = std::min(914 * aspect / sw, 490. / sh);
    const int dw = std::max(1, int(std::round(sw * scale / aspect))), dh = std::max(1, int(std::round(sh * scale)));
    const auto fit = ImageResize::ResizeRgba(pixels.get() + (top * w + left) * 4, sw, sh, dw, dh, w * 4);
    std::vector<u8> canvas(size_t(t.width) * t.height * 4);
    const int x0 = 53 + (914 - dw) / 2, y0 = 11 + (490 - dh) / 2;
    for (int y = 0; y < dh; ++y)
        std::memcpy(canvas.data() + ((y0 + y) * t.width + x0) * 4, fit.data() + y * dw * 4, dw * 4);
    return EncodePixels(t, std::move(canvas));
}

void LoadControllerImages(const std::filesystem::path& dir) {
    Texture t{std::string(kControllerTexture), 1024, 512, 10, kTextureMenu};
    constexpr std::pair<ControllerImage, const char*> files[]{
        {ControllerImage::DualSense, "dualsense.png"}, {ControllerImage::XboxOne, "xbox_one.png"},
        {ControllerImage::XboxSeries, "xbox_series.png"}, {ControllerImage::SwitchPro, "switch_pro.png"},
        {ControllerImage::Keyboard, "keyboard.png"}};
    bool any = false;
    for (auto [image, file] : files) {
        std::ifstream in(dir / file, std::ios::binary | std::ios::ate);
        if (!in) continue;
        const auto size = in.tellg();
        auto& variant = controller_images[size_t(image)];
        if (size > 0 && size <= 32 * 1024 * 1024) {
            std::vector<u8> png(static_cast<size_t>(size));
            if (in.seekg(0).read(reinterpret_cast<char*>(png.data()), size)) variant = ControllerPixels(t, png);
        }
        if (variant.empty()) Log(std::format("Controller Display: cannot load {} (expected a transparent PNG)", file));
        else any = true;
    }
    if (any) textures.push_back(std::move(t));
    else Log("Controller Display: no controller PNGs in _rehooked_/textures, keeping the original image");
}

void UploadTexture(u32 width, u32 height, u32 mips, const std::vector<u64>& objects, const std::vector<u8>& pixels) {
    for (const u64 object : objects) {
        const auto* o = reinterpret_cast<const u8*>(object);
        if (Read<u16>(o + 0x1c) == width && Read<u16>(o + 0x1e) == height && Read<u16>(o + 0x22) == mips) {
            if (const u64 holder = Read<u64>(o + 0x78))
                if (const u64 dest = Read<u64>(reinterpret_cast<const u8*>(holder) + 0x20)) {
                    const u64 span = std::max<u64>({4096, pixels.size(), Read<u32>(reinterpret_cast<const u8*>(holder) + 0x28)});
                    Core::Memory::Instance()->InvalidateMemory(dest, span);
                }
            Hooks::Guest<void(PS4_SYSV_ABI*)(u64, const u8*)>(0x1c7540)(object, pixels.data());
        }
    }
}

// 011C7540 (texture object, linear pixels) tiles every mip into the texture's resident block, as when it loaded.
void Publish(Texture& t, int mode, u32 generation, ControllerImage image) {
    if (t.objects.empty()) return;
    if (t.name == kControllerTexture) {
        if (t.native.empty()) return;
        if (controller_images[size_t(image)].empty()) {
            if (image == ControllerImage::XboxSeries) image = ControllerImage::XboxOne;
            else if (image == ControllerImage::XboxOne) image = ControllerImage::XboxSeries;
        }
        const auto& variant = controller_images[size_t(image)];
        const bool available = variant.size() == t.native.size();
        const int target = available ? int(image) : PlayStation;
        if (t.shown != target) UploadTexture(t.width, t.height, t.mips, t.objects, available ? variant : t.native);
        t.shown = target;
        return;
    }
    std::vector<u8> legends;
    const std::vector<u8>* pixels = &t.native;
    if (mode == Xbox && !t.xbox.empty()) pixels = &t.xbox;
    if (mode == Keyboard && !t.regions.empty()) {
        if (t.shown == Keyboard && t.legends == generation) return;
        legends = KeyboardPixels(t);
        if (legends.size() != t.native.size()) return;
        pixels = &legends;
    } else if (t.shown == mode) {
        return;
    }
    UploadTexture(t.width, t.height, t.mips, t.objects, *pixels);
    t.shown = mode, t.legends = generation;
}

void PublishInstrument(Instrument& inst, int mode, u32 generation, std::span<const std::string_view, 4> key_labels) {
    if (inst.objects.empty() || inst.native.empty()) return;
    const bool flat = inst.kind != InstrumentTexture::Diffuse;
    const int target = mode == PlayStation ? PlayStation : (flat ? Xbox : mode);
    if (target != Keyboard && inst.shown == target) return;
    if (target == Keyboard && inst.shown == Keyboard && inst.legends == generation) return;
    std::vector<u8> temp;
    const std::vector<u8>* pixels = &inst.native;
    if (target == Xbox) {
        if (inst.xbox.empty()) {
            inst.xbox = flat ? PatchInstrumentBase(inst.native, inst.width, inst.height, inst.mips, inst.kind)
                             : PatchInstrumentDiffuse(inst.native, inst.width, inst.height, inst.mips, lang_wad_path);
        }
        if (inst.xbox.size() != inst.native.size()) return;
        pixels = &inst.xbox;
    } else if (target == Keyboard) {
        temp = PatchInstrumentDiffuse(inst.native, inst.width, inst.height, inst.mips, lang_wad_path, key_labels);
        if (temp.size() != inst.native.size()) return;
        pixels = &temp;
    }
    UploadTexture(inst.width, inst.height, inst.mips, inst.objects, *pixels);
    inst.shown = target, inst.legends = target == Keyboard ? generation : 0;
}

// The legend in the game's font: LS/RS, the key's name shrunk to about the width of the native "L3", or the native one.
void Retext(const Text& t, int mode) {
    std::array<char, kTextLength> text{};
    float scale = t.scale;
    if (mode == PlayStation) {
        text = t.native;
    } else {
        std::string label = t.xbox;
        if (mode == Keyboard) {
            const auto keys = Input::KeyboardBindings(t.binding);
            label = keys.empty() ? std::string{} : ShortLabel(ControlsUi::KeyLabel(keys.front()));
            std::ranges::transform(label, label.begin(), [](char c) { return c >= 'a' && c <= 'z' ? char(c - 32) : c; });
            if (auto* font = Font()) {
                const float width = LineWidth(font, label, 1), native = LineWidth(font, t.native.data(), 1);
                if (width > 0) scale *= std::min(1.f, 1.6f * native / width);
            }
        }
        std::memcpy(text.data(), label.data(), std::min(label.size(), text.size() - 1));
    }
    Write(t.object + kTextString, text.data(), text.size());
    Write(t.object + kTextScale, &scale, sizeof(scale));
}
} // namespace

// The first open of R_UI.WAD makes R_UI.PROMPTS.WAD from it when the file is missing or from an older kFormat.
std::filesystem::path FindWad(const std::filesystem::path& game, std::string_view relative_path) {
    if (relative_path != WadPath) return {};
    std::scoped_lock guard(lock);
    if (wad_path.empty()) {
        wad_path = game / PortDir::Root / "textures" / WadName;
        const auto ui_wad = game / relative_path;
        lang_wad_path = ui_wad.parent_path() / "R_LANG_EN.WAD";
        std::error_code error;
        const auto ui_size = std::filesystem::file_size(ui_wad, error);
        if (!error && ui_size > 0 && ui_size < kUiWadLimit && !Load(wad_path, ui_size)) {
            const bool built = BuildWad(ui_wad, wad_path);
            if (!Load(wad_path, ui_size) && built) Log("Prompt models: could not load the generated R_UI.PROMPTS.WAD");
        }
        if (loaded) LoadControllerImages(wad_path.parent_path());
        early = {};
    }
    return loaded ? wad_path : std::filesystem::path{};
}

// The loader is about to create a resource: R_PERM's coin is made round in place, and its texture (the first of its name,
// before R_UI opens) is handed over at kCoinSize, renamed kCoinTexture like its material's reference. Returns the record
// header and payload to create it from.
std::pair<const u8*, const u8*> Substitute(std::string_view name, const u8* header, const u8* payload) {
    const u32 size = Read<u32>(header + 4);
    if (name == kCoinMaterial) {
        std::lock_guard guard(lock);
        if (wad_path.empty() && !coin_symbol.empty())  // R_PERM's, once its texture took kCoinTexture (it loads first)
            if (const auto at = std::string_view(reinterpret_cast<const char*>(payload), size).find(kCircleTexture); at != std::string_view::npos)
                std::memcpy(const_cast<u8*>(payload) + at, kCoinTexture.data(), kCoinTexture.size());
        return {header, payload};
    }
    if (name == "MG_5cef139e_0") {
        if (!RoundCoin({const_cast<u8*>(payload), size})) Log("Prompt models: unexpected R_PERM circle prompt mesh");
        return {header, payload};
    }
    if (name == "MG_e681102c_0") {
        if (!ThinBumperFire({const_cast<u8*>(payload), size})) Log("Prompt models: unexpected bumper fire mesh");
        return {header, payload};
    }
    if (const auto inst = std::ranges::find(instruments, name, &Instrument::name); inst != instruments.end()) {
        std::scoped_lock guard(lock);
        constexpr size_t kDds = 0x4c, kPixels = kDds + 128;
        const bool bc3 = inst->kind == InstrumentTexture::Normal;
        const char* fourcc = bc3 ? "DXT5" : "DXT1";
        size_t expected = 0;
        for (u32 l = 0, lw = inst->width, lh = inst->height; l < inst->mips; ++l, lw = std::max(1u, lw / 2), lh = std::max(1u, lh / 2))
            expected += size_t((lw + 3) / 4) * ((lh + 3) / 4) * (bc3 ? 16u : 8u);
        if (inst->native.empty() && size >= kPixels + expected && std::memcmp(payload + kDds, "DDS ", 4) == 0 &&
            Read<u32>(payload + kDds + 12) == inst->height && Read<u32>(payload + kDds + 16) == inst->width &&
            Read<u32>(payload + kDds + 28) == inst->mips && std::memcmp(payload + kDds + 84, fourcc, 4) == 0)
            inst->native.assign(payload + kPixels, payload + kPixels + expected);
        return {header, payload};
    }
    if (name == kControllerTexture) {
        std::scoped_lock guard(lock);
        constexpr size_t dds = 0x4c, pixels = dds + 128;
        const auto t = std::ranges::find(textures, name, &Texture::name);
        if (t != textures.end() && t->native.empty() && size == pixels + ExpectedBlockBytes(t->width, t->height, t->mips, true) &&
            !std::memcmp(payload + dds, "DDS ", 4) && !std::memcmp(payload + dds + 84, "DXT5", 4) && Read<u32>(payload + dds + 12) == t->height &&
            Read<u32>(payload + dds + 16) == t->width && Read<u32>(payload + dds + 28) == t->mips)
            t->native.assign(payload + pixels, payload + size);
        return {header, payload};
    }
    if (name == kDpadTexture) {
        // Enlarge the resident texture without moving the WAD records addressed by the widescreen patches.
        std::scoped_lock guard(lock);
        constexpr size_t dds = 0x4c, pixels = dds + 128;
        const auto t = std::ranges::find(textures, name, &Texture::name);
        if (t == textures.end() || t->width != kDpadSize || t->height != kDpadSize || t->mips != 1 ||
            size != pixels + 4096 || std::memcmp(payload + dds, "DDS ", 4) || std::memcmp(payload + dds + 84, "DXT5", 4) ||
            Read<u32>(payload + dds + 12) != 64 || Read<u32>(payload + dds + 16) != 64)
            return {header, payload};
        static std::vector<u8> record;
        if (record.empty()) {
            record.assign(header, header + 64);
            record.insert(record.end(), payload, payload + pixels);
            record.insert(record.end(), t->native.begin(), t->native.end());
            const u32 bytes = u32(pixels + t->native.size());
            std::memcpy(record.data() + 4, &bytes, 4);
            std::memcpy(record.data() + 64 + dds + 12, &t->height, 4);
            std::memcpy(record.data() + 64 + dds + 16, &t->width, 4);
        }
        return {record.data(), record.data() + 64};
    }
    if (name != kCircleTexture) return {header, payload};
    std::scoped_lock guard(lock);
    constexpr size_t kDds = 0x4c, kPixels = kDds + 128;  // the record's prefix (its name at +4), then "DDS " and its header
    if (!wad_path.empty() || !coin_symbol.empty() || size != kPixels + 10928 || std::memcmp(payload + kDds, "DDS ", 4) ||
        Read<u32>(payload + kDds + 12) != 128 || Read<u32>(payload + kDds + 16) != 128 || std::memcmp(payload + kDds + 84, "DXT1", 4) ||
        std::memcmp(payload + 4, kCircleTexture.data(), kCircleTexture.size()))
        return {header, payload};
    coin_symbol = CircleSymbol(kCoinSize, kCoinMips);
    coin_payload.assign(payload, payload + kPixels);
    std::memcpy(coin_payload.data() + 4, kCoinTexture.data(), kCoinTexture.size());
    for (const auto [at, value] : {std::pair{kDds + 12, kCoinSize}, {kDds + 16, kCoinSize}, {kDds + 28, kCoinMips}})
        std::memcpy(coin_payload.data() + at, &value, 4);
    coin_payload.insert(coin_payload.end(), coin_symbol.begin(), coin_symbol.end());
    // 011E7E70 registers the resource under its own record header's name once it is made: renamed in place too
    std::memcpy(const_cast<u8*>(header) + 8, kCoinTexture.data(), kCoinTexture.size());
    coin_header.assign(header, header + 64);
    const u32 bytes = u32(coin_payload.size());
    std::memcpy(coin_header.data() + 4, &bytes, 4);
    Log(std::format("Prompt models: the circle prompt's texture at {0}x{0}", kCoinSize));
    return {coin_header.data(), coin_payload.data()};
}

// The loader created a resource: keep the prompt meshes and textures.
void Created(std::string_view name, u64 resource) {
    if (!resource || name.size() < 5) return;
    std::scoped_lock guard(lock);
    if (const auto inst = std::ranges::find(instruments, name, &Instrument::name); inst != instruments.end()) {
        if (inst->native.empty() || inst->objects.size() >= 4 || std::ranges::find(inst->objects, resource) != inst->objects.end())
            return;
        inst->objects.push_back(resource);
        inst->shown = inst->objects.size() == 1 || inst->shown == PlayStation ? PlayStation : -1;
        captures.fetch_add(1, std::memory_order_release);
        return;
    }
    if (!loaded) {
        if (name.starts_with("TX") && wad_path.empty() && early.size() < 4096) early.try_emplace(std::string(name), resource);
        return;
    }
    auto* mesh = reinterpret_cast<u8*>(resource);
    // R_UI stays loaded for the whole run: the first mesh of a name is its own. The textures' names are only in R_UI and
    // R_PERM, which are both resident.
    if (name.starts_with("MG_")) {
        const auto site = sites.find(std::string(name));
        if (site == sites.end() || site->second.mesh) return;
        Site fresh{mesh};
        const bool ok = ForEachPart(mesh, [&](u8* streams, u16 count, u8* segment) {
            Part part{streams, segment, count, std::vector<u8>(streams, streams + count * 12u)};
            part.native.insert(part.native.end(), segment, segment + 16);
            fresh.parts.push_back(std::move(part));
        });
        site->second = ok ? std::move(fresh) : Site{};
        if (!ok) Log(std::format("Prompt models: unexpected layout of {}", name));
    } else if (name.starts_with(" MX_") || name.starts_with(" MK_")) {
        const auto site = sites.find("MG_" + std::string(name.substr(4)));
        if (site == sites.end() || !site->second.mesh) return;
        const int v = name[2] == 'X' ? 0 : 1;
        size_t i = 0;
        auto& parts = site->second.parts;
        if (!parts.empty() && parts[0].streams_of[v]) return;
        const bool ok = ForEachPart(mesh, [&](u8* streams, u16 count, u8* segment) {
            if (i < parts.size() && parts[i].count == count) parts[i].streams_of[v] = streams, parts[i].segment_of[v] = segment;
            ++i;
        });
        if (!ok || i != parts.size()) {
            for (auto& part : parts) part.streams_of[v] = part.segment_of[v] = nullptr;
            return Log(std::format("Prompt models: {} does not match its native mesh", name));
        }
    } else if (name.starts_with("SCP_")) {
        const auto t = std::ranges::find(texts, name, &Text::script);
        if (t == texts.end() || t->record) return;
        t->record = resource;
        return;
    } else if (name.starts_with("TX")) {
        const auto t = std::ranges::find(textures, name, &Texture::name);
        if (t == textures.end() || t->objects.size() >= 4 || std::ranges::find(t->objects, resource) != t->objects.end()) return;
        t->objects.push_back(resource);
        t->shown = t->objects.size() == 1 || t->shown == PlayStation ? PlayStation : -1;  // a new one shows the native pixels
    } else {
        return;
    }
    captures.fetch_add(1, std::memory_order_release);
}

// 010F9C00 made a text object from a script record's text block: keep the prompt legends' latest.
void TextCreated(u8* object, u64 block) {
    std::scoped_lock guard(lock);
    Text* owner = nullptr;  // the nearest record before the block: the prompts' records are adjacent
    for (auto& t : texts)
        if (t.record && block - t.record < 0x400 && (!owner || t.record > owner->record)) owner = &t;
    if (!owner) return;
    owner->object = object;
    std::memcpy(owner->native.data(), object + kTextString, owner->native.size());
    owner->native.back() = 0;
    std::memcpy(&owner->scale, object + kTextScale, sizeof(owner->scale));
    captures.fetch_add(1, std::memory_order_release);
}

void Destroyed(u64 resource) {
    if (!resource) return;
    std::scoped_lock guard(lock);
    for (auto& t : textures) std::erase(t.objects, resource);
    for (auto& inst : instruments) {
        if (std::erase(inst.objects, resource) && inst.objects.empty()) {
            inst.shown = -1;
            inst.legends = 0;
            std::vector<u8>{}.swap(inst.native);
            std::vector<u8>{}.swap(inst.xbox);
        }
    }
}

void Update() {
    static int shown = -1;
    static u32 seen_captures = ~0u, seen_generation = ~0u;
    static auto shown_image = ControllerImage::DualShock;
    const auto [style, image] = ImGui::Core::EffectivePrompts();
    const int mode = style == PromptStyle::PC ? Keyboard : style == PromptStyle::PlayStation ? PlayStation : Xbox;
    const u32 capture = captures.load(std::memory_order_acquire), generation = mode == Keyboard ? Input::ConfigGeneration() : 0;
    if (mode == shown && image == shown_image && capture == seen_captures && generation == seen_generation) return;
    std::scoped_lock guard(lock);
    current_mode.store(mode, std::memory_order_release);
    if (loaded && start_token_ready) {
        const char token = mode == PlayStation ? 'S' : '!';
        if (*Hooks::Guest<const char*>(0x350ff5) != token)
            Core::Memory::Instance()->TryWriteBacking(Hooks::Guest<void*>(0x350ff5), &token, 1);
    }
    for (auto& [_, site] : sites)
        for (auto& part : site.parts) Show(part, mode);
    for (auto& t : textures) Publish(t, mode, generation, image);
    std::array<std::string, 4> key_storage;
    std::array<std::string_view, 4> key_labels{};
    if (mode == Keyboard) {
        static constexpr const char* kBindings[4]{"cross", "circle", "square", "triangle"};
        for (size_t i = 0; i < 4; ++i) {
            const auto keys = Input::KeyboardBindings(kBindings[i]);
            key_storage[i] = keys.empty() ? std::string{} : ShortLabel(ControlsUi::KeyLabel(keys.front()));
            key_labels[i] = key_storage[i];
        }
    }
    for (auto& inst : instruments) PublishInstrument(inst, mode, generation, key_labels);
    for (const auto& t : texts)
        if (t.object) Retext(t, mode);
    if (loaded) pending_text_rebuild.store(true, std::memory_order_release);
    shown = mode, shown_image = image, seen_captures = capture, seen_generation = generation;
}

void OnTextTick() {
    if (active.load(std::memory_order_acquire) && pending_text_rebuild.exchange(false, std::memory_order_acq_rel))
        *Hooks::Guest<u32*>(0x44ea80) = 1;
}

float IconAdvanceScale(const u8* go) {
    if (!active.load(std::memory_order_acquire) || !go) return 1.f;
    const int mode = current_mode.load(std::memory_order_acquire);
    if (mode == PlayStation) return 1.f;
    const char* name = reinterpret_cast<const char*>(go + 0x10);
    struct Entry { const char* name; float xbox, keyboard; };
    static constexpr Entry entries[]{
        {"gocirclebutton", 1.0f, 1.10f},   {"gosquarebutton", 1.0f, 1.10f}, {"goxbutton", 1.0f, 1.10f},
        {"gotrianglebutton", 1.0f, 1.10f}, {"goupbutton", 1.0f, 1.10f},     {"godownbutton", 1.0f, 1.10f},
        {"goleftbutton", 1.0f, 1.10f},     {"gorightbutton", 1.0f, 1.10f},  {"gol3", 1.0f, 1.0f},
        {"gor3", 1.0f, 1.0f},              {"gol1button", 1.0f, 1.0f},      {"gol2button", 1.0f, 1.0f},
        {"gor1button", 1.0f, 1.0f},        {"gor2button", 1.0f, 1.0f},      {"gostartbutton", 1.15f, 1.43f},
        {"goselectbutton", 1.15f, 1.43f},
    };
    for (const Entry& e : entries)
        if (!Hooks::CompareCaseInsensitive(name, e.name)) return mode == Keyboard ? e.keyboard : e.xbox;
    return 1.f;
}
} // namespace Gow3::PromptModels

namespace Gow3::Hooks {
namespace {
// 011EA220 creates a WAD record's resident resource: the factory for the payload's first byte (table 025C47E0), method
// 0x50 (factory, header, payload). The header's name is at +8.
using CreateFn = u64(PS4_SYSV_ABI*)(void*, const u8*, const u8*, const u8*);
u64 PS4_SYSV_ABI CreateResource(const u8* header, const u8* payload) {
    std::tie(header, payload) = PromptModels::Substitute({reinterpret_cast<const char*>(header + 8), strnlen(reinterpret_cast<const char*>(header + 8), 56)},
                                                         header, payload);
    auto* factory = Guest<void* const*>(0x15c47e0)[*payload];
    if (!factory) return 0;
    const u64 resource = (*static_cast<CreateFn* const*>(factory))[0x50 / 8](factory, header, payload, header);
    PromptModels::Created({reinterpret_cast<const char*>(header + 8), strnlen(reinterpret_cast<const char*>(header + 8), 56)}, resource);
    return resource;
}

// 010F9C00 builds a UI text object for a script instance; its text block is the record's (+0x98 base, +0xA4 offset).
using TextFn = void(PS4_SYSV_ABI*)(u8*, const u8*, u64, u64, u64, u64);
TextFn original_text = nullptr;
void PS4_SYSV_ABI CreateText(u8* object, const u8* script, u64 a, u64 b, u64 c, u64 d) {
    original_text(object, script, a, b, c, d);
    PromptModels::TextCreated(object, *reinterpret_cast<const u64*>(script + 0x98) + *reinterpret_cast<const u32*>(script + 0xa4));
}

// 010F3B80 clears the text-rebuild flag (DAT_0144EA80) before scripts and text layout run.
using TextTickFn = void(PS4_SYSV_ABI*)();
TextTickFn original_text_tick = nullptr;
void PS4_SYSV_ABI TextTick() {
    original_text_tick();
    PromptModels::OnTextTick();
    // Changing Game Text reloads the language without leaving the selected row.
    if (RefreshMenuLanguage()) *Guest<u32*>(0x44ea80) = 1;
}

// 010FE9D0 places an inline prompt icon in a text layout and returns its horizontal cursor advance.
using PlaceIconFn = float(PS4_SYSV_ABI*)(float, float, u8*, const u8*);
PlaceIconFn original_place_icon = nullptr;
float PS4_SYSV_ABI PlaceIcon(float x, float y, u8* text, const u8* go) {
    return original_place_icon(x, y, text, go) * PromptModels::IconAdvanceScale(go);
}

// 011C80B0 tears down a texture object before its resident holder is released (area WAD unload / object destroy).
using DestroyTextureFn = void(PS4_SYSV_ABI*)(u64);
DestroyTextureFn original_destroy_texture = nullptr;
void PS4_SYSV_ABI DestroyTexture(u64 resource) {
    PromptModels::Destroyed(resource);
    original_destroy_texture(resource);
}
} // namespace

void AddPromptHooks(Detours& detours) {
    constexpr u8 prologue[]{0x48, 0x89, 0xf0, 0x48, 0x89, 0xf9, 0x0f, 0xb6, 0x10, 0x48, 0x8d, 0x35, 0xb0, 0xa5, 0x3d, 0x01};
    if (std::memcmp(Guest<const u8*>(0x1ea220), prologue, sizeof(prologue)) != 0) return;
    detours.emplace_back(0x1ea220, reinterpret_cast<const void*>(CreateResource));
    constexpr u8 destroy_tex[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x56, 0x53, 0x48, 0x89, 0xfb, 0xc7, 0x43, 0x18, 0xff, 0xff, 0xff, 0xff};
    if (std::memcmp(Guest<const u8*>(0x1c80b0), destroy_tex, sizeof(destroy_tex)) == 0) {
        original_destroy_texture = reinterpret_cast<DestroyTextureFn>(PrepareTrampoline(0x1c80b0, destroy_tex));
        detours.emplace_back(0x1c80b0, reinterpret_cast<const void*>(DestroyTexture));
    }
    constexpr u8 text[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x58};
    if (std::memcmp(Guest<const u8*>(0xf9c00), text, sizeof(text)) != 0) return;
    original_text = reinterpret_cast<TextFn>(PrepareTrampoline(0xf9c00, text));
    detours.emplace_back(0xf9c00, reinterpret_cast<const void*>(CreateText));
    constexpr u8 text_tick[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x38};
    constexpr u8 place_icon[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x58};
    if (std::memcmp(Guest<const u8*>(0xf3b80), text_tick, sizeof(text_tick)) == 0 &&
        std::memcmp(Guest<const u8*>(0xfe9d0), place_icon, sizeof(place_icon)) == 0) {
        original_text_tick = reinterpret_cast<TextTickFn>(PrepareTrampoline(0xf3b80, text_tick));
        original_place_icon = reinterpret_cast<PlaceIconFn>(PrepareTrampoline(0xfe9d0, place_icon));
        detours.emplace_back(0xf3b80, reinterpret_cast<const void*>(TextTick));
        detours.emplace_back(0xfe9d0, reinterpret_cast<const void*>(PlaceIcon));
    }
    PromptModels::start_token_ready = std::memcmp(Guest<const char*>(0x350ff5), "StartButton", 12) == 0;
}
} // namespace Gow3::Hooks
