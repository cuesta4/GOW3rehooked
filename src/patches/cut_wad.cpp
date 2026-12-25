// SPDX-License-Identifier: GPL-2.0-or-later
// R_HERO0x.WAD plus what the shipped game left out of the Rage of Sparta:
//
// - ANM_hero gains a sub-pack with 17 Blade of Olympus clips. The game ships them only for the Kratos of the Fear realm
//   (ANM_kratosfear in R_KRATOSFEAR10.WAD), who has another skeleton; ConvertClip moves them to the hero's.
// - DC_WAD_R_Hero (the move scripts) gains a block at its end: the moves that play those clips, new branch lists for the
//   shipped moves, and the gates that turn the new branches on (cut_content.cpp). Seven moves of the game that nothing
//   reached (MOV_OlympusRunSlam01, RunLeap01/02 and their parts, Run360, CombatFall) are linked again.
#include "patches/cut_wad.h"
#include "patches/wad_file.h"
#include <array>
#include <bit>
#include <chrono>
#include <map>
#include <numbers>
#include <optional>

namespace Gow3::CutContent {
std::uint32_t Hash(std::string_view name) {
    std::uint32_t x = 0;
    for (const char c : name) {
        x = (x + std::uint8_t(c >= 'a' && c <= 'z' ? c - 32 : c)) * 0x401;
        x ^= x >> 6;
    }
    return x;
}

std::uint16_t Half(float v) {
    const std::uint32_t b = std::bit_cast<std::uint32_t>(v);
    return v == 0 ? 0 : std::uint16_t((b >> 16 & 0x8000) | ((b & 0x7fffffff) + 0x1000 - 0x38000000) >> 13);
}

namespace {
using namespace Wad;
using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using s32 = std::int32_t;
using View = std::span<const u8>;
constexpr u32 kScripts = 0x9000c, kAnimation = 0x340001, kTexture = 0xd0001;

std::optional<size_t> TryFindRecord(View wad, u32 kind, std::string_view name) {
    for (size_t at = 0; at + 64 <= wad.size();) {
        const u32 size = Get<u32>(wad, at + 4);
        const auto* text = reinterpret_cast<const char*>(wad.data() + at + 8);
        if (size && Get<u32>(wad, at) == kind && std::string_view(text, strnlen(text, 56)) == name) {
            if (size > wad.size() - at - 64) break;
            return at;
        }
        at += 64 + ((u64(size) + 15) & ~u64(15));
    }
    return std::nullopt;
}
size_t FindRecord(View wad, u32 kind, std::string_view name) {
    if (const auto at = TryFindRecord(wad, kind, name)) return *at;
    Fail(std::format("no {} record", name));
}
View Payload(View wad, size_t record) { return wad.subspan(record + 64, Get<u32>(wad, record + 4)); }
View WholeRecord(View wad, size_t record) { return wad.subspan(record, 64 + ((u64(Get<u32>(wad, record + 4)) + 15) & ~u64(15))); }

// ---- Animation packs: u32 size at 0x1c, u16 descriptors and u16 sub-packs at 0x20, u32 clips at 0x24, the sub-packs'
// offsets at 0x2c, then the descriptors {kind, offset}: 0x03000000 the skeleton, 0x0100000b the end. ----

struct Pack {
    View data;
    u32 count = Get<u16>(data, 0x22), skeleton = Get<u32>(data, 0x2c + 4 * count + 4);
    explicit Pack(View d) : data(d) {
        if (Get<u16>(d, 0x20) != 2 || Get<u32>(d, 0x2c + 4 * count) != 0x03000000 || Get<u32>(d, 0x1c) != d.size() ||
            Get<u32>(d, skeleton + 0x10) != 0x4a480109)
            Fail("unexpected animation pack");
    }
    u32 Sub(u32 i) const { return Get<u32>(data, 0x2c + 4 * i); }
    // The clip and the sub-pack that holds it.
    std::pair<View, u32> Clip(u32 hash) const {
        for (u32 i = 0; i < count; ++i) {
            const u32 sub = Sub(i);
            if (Get<u32>(data, sub + 0xc) & 0x20020) continue;  // streamed or listed only by name
            for (u32 k = 0; k < Get<u32>(data, sub + 0x10); ++k) {
                const u32 at = sub + Get<u32>(data, sub + 0x58 + 4 * k);
                if (Get<u32>(data, at + 0x20) == hash) return {data.subspan(at, Get<u32>(data, at + 0x5c)), sub};
            }
        }
        Fail("missing animation clip");
    }
};

// ---- Clips: a 0x110-byte header, then an ICE blob: two joint groups, each with constant and per-frame tracks decoded by
// a list of commands {u16 command, params: count, context, data offset | slot, ...}. A track's destination is joint * 0x30
// + {0 scale, 0x10 rotation, 0x20 translation}. ----

constexpr u32 kIce = 0x110;
constexpr std::array<u32, 2> kHeroJoints{128, 123}, kFearJoints{114, 101};
// The Fear realm Kratos's joints on the hero's skeleton (same tree and bind pose); -1: his weapons' and cape's.
constexpr std::array<std::int16_t, 215> kJoints{
    0,   1,   2,   3,   4,   5,   6,   7,   8,   10,  11,  12,  13,  14,  15,  16,  17,  18,  19,  20,  21,  22,  23,  24,  25,
    26,  27,  28,  29,  30,  31,  35,  39,  40,  41,  42,  43,  44,  45,  46,  48,  50,  52,  53,  55,  57,  59,  60,  61,  62,
    63,  64,  -1,  65,  66,  67,  68,  69,  70,  71,  72,  73,  74,  75,  77,  78,  79,  81,  82,  83,  85,  86,  87,  88,  89,
    90,  94,  96,  98,  102, 103, 104, 105, 106, 107, 108, 109, 110, 111, 112, 113, 114, 115, 116, 118, 119, 120, 122, 123, 124,
    126, 127, 128, 130, 131, 132, 133, 134, 135, 136, 137, 138, 140, 141, 142, 143, 145, 146, 147, 149, 150, 151, 152, 154, 155,
    156, 157, 159, 160, 161, 163, -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,
    -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,
    -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  -1,  220, 221, 222, 223, 224, 226, 227, 229, 230, 231, 232, 233, 234,
    235, 236, 237, 238, 239, 240, 241, 242, 243, 244, 245, 246, 247, 248, 250};

u32 Words(u16 command) {
    switch (command) {
    case 0x15: case 0x16: case 0x18: case 0x19: return 3;
    case 0x0f: case 0x10: case 0x1b: case 0x1c: case 0x1d: case 0x1e: return 4;
    case 0x0b: return 6;
    default: Fail("unexpected animation command");
    }
}
struct Group {
    u32 commands, first_frame, code, data, end, frame_size;  // `code` starts after the validity masks, `data` after the code
    Group(View ice, u32 index) {
        const u32 at = Get<u32>(ice, 0x18) + 16 * index;
        if (Get<u16>(ice, at + 6) != 1) Fail("unexpected animation frame table");
        commands = Get<u32>(ice, at), frame_size = Get<u16>(ice, at + 10);
        first_frame = Get<u32>(ice, Get<u32>(ice, 0x1c) + 8 * Get<u16>(ice, at + 4));
        code = data = commands + 16 * ((ice[at + 14] > 0) + (ice[at + 15] > 0));
        end = code + Get<u16>(ice, at + 8);
        while (const u16 c = Get<u16>(ice, data)) data += 2 + 2 * Words(c);
        data = code + ((data + 2 - code + 15) & ~15u);
    }
};

void AppendRotation(Bytes& out, std::array<float, 4> q) {  // 48 bits: three components (16, 15, 15) and the dropped one's index
    u32 largest = 0;
    for (u32 i = 1; i < 4; ++i)
        if (std::abs(q[i]) > std::abs(q[largest])) largest = i;
    constexpr u8 order[4][3]{{3, 1, 2}, {0, 3, 2}, {0, 1, 3}, {0, 1, 2}};
    constexpr u32 bits[]{16, 15, 15};
    u64 packed = 0;
    for (u32 i = 0; i < 3; ++i) {
        const float v = q[largest] < 0 ? -q[order[largest][i]] : q[order[largest][i]];
        const u32 steps = 1u << bits[i];
        packed = packed << bits[i] | u32(std::clamp((v / std::numbers::sqrt2_v<float> + .5f) * float(steps) + .5f, 0.f, float(steps - 1)));
    }
    packed = packed << 2 | largest;
    for (int shift = 40; shift >= 0; shift -= 8) out.push_back(u8(packed >> shift));
}

// The commands and data of one of the hero's groups from the source clip's: every track keeps its data and gets the
// hero's joint. Joints the source lacks (and tracks of joints the hero lacks go to the group's spare slot) rest at `pose`.
Bytes ConvertGroup(View ice, View pose, u32 target, u32 frame_size) {
    const u32 sources = target + 1;  // the hero's second group also has joints of the source's first one
    const u32 joints = kHeroJoints[target], first = target ? kHeroJoints[0] : 0;
    std::vector<Group> groups;
    u32 code = 16 + 2;  // the two rest commands and the terminator
    for (u32 g = 0; g < sources; ++g) {
        groups.emplace_back(ice, g);
        for (u32 at = groups[g].code; const u16 c = Get<u16>(ice, at); at += 2 + 2 * Words(c)) code += 2 + 2 * Words(c);
    }
    Bytes out((code + 15) & ~15u);
    std::vector<bool> written(joints * 3);
    u32 to = 0, frame_offset = 0;
    const auto emit = [&](u16 v) { Put(out, to, v), to += 2; };
    for (u32 g = 0; g < sources; ++g) {
        const Group& s = groups[g];
        const u32 base = u32(out.size());
        out.insert(out.end(), ice.begin() + s.data, ice.begin() + s.end);
        Pad(out, 16);
        for (u32 at = s.code; const u16 c = Get<u16>(ice, at); at += 2 + 2 * Words(c)) {
            std::array<u16, 6> p{};
            for (u32 i = 0; i < Words(c); ++i) p[i] = Get<u16>(ice, at + 2 + 2 * i);
            const u32 list = base + (p[2] & 0xfff0) - (s.data - s.code);
            if (list >= out.size() || list > 0xffff) Fail("animation data out of range");
            p[2] = u16(list | (p[2] & 15));
            if (c == 0x0b) p[4] = u16(p[4] + frame_offset), p[5] = u16(frame_size);
            if (c == 0x15 || c == 0x16 || c == 0x18 || c == 0x0f || c == 0x10) {
                for (u32 i = 0; i < ((p[0] & 0x7fffu) + 3 & ~3u); ++i) {
                    const u16 dest = Get<u16>(out, list + 2 * i);
                    const u32 joint = dest / 0x30, track = dest % 0x30 / 0x10;
                    const int hero = joint < kFearJoints[g] ? kJoints[joint + (g ? kFearJoints[0] : 0)] : -1;
                    const bool here = hero >= int(first) && hero < int(first + joints);
                    if (here) written[(hero - first) * 3 + track] = true;
                    Put(out, list + 2 * i, u16(here ? (hero - first) * 0x30 + dest % 0x30 : joints * 0x30 + dest % 0x10));
                }
            }
            emit(c);
            for (u32 i = 0; i < Words(c); ++i) emit(p[i]);
        }
        frame_offset += s.frame_size;
    }
    std::vector<u16> vectors, rotations;
    for (u32 t = 0; t < written.size(); ++t)
        if (!written[t]) (t % 3 == 1 ? rotations : vectors).push_back(u16(t / 3 * 0x30 + t % 3 * 0x10));
    const auto rest = [&](u16 command, std::vector<u16>& list, auto&& value) {
        list.resize((list.size() + 7) & ~size_t(7), list.back());  // the game writes eight at a time, past a shorter list
        if (out.size() > 0xffff) Fail("animation data too large");
        emit(command), emit(u16(list.size())), emit(0x0c), emit(u16(out.size()));
        for (const u16 dest : list) Append(out, dest);
        for (const u16 dest : list) value(48 * (first + dest / 0x30) + dest % 0x30);
        Pad(out, 16);
    };
    rest(0x15, vectors, [&](u32 at) { for (u32 i = 0; i < 3; ++i) Append(out, Get<float>(pose, at + 4 * i)); });
    rest(0x18, rotations, [&](u32 at) { AppendRotation(out, Get<std::array<float, 4>>(pose, at)); });
    if (out.size() > 0xffff) Fail("animation data too large");
    return out;
}

// His mesh has a bounding sphere for each of the hero's clips, by the clip's index; past the table he is culled at random.
// The new clips borrow the index with the widest sphere: 4 units, in every costume.
constexpr u16 kWidestClip = 0x5c3;

Bytes ConvertClip(View clip, View pose, u32 hierarchy) {
    const View ice = clip.subspan(kIce);
    if (Get<u32>(ice, 0) != 0x43440106) Fail("unexpected animation clip");
    const u32 frames = Get<u16>(ice, 10);
    const std::array<Group, 2> from{Group(ice, 0), Group(ice, 1)};
    const std::array<u32, 2> frame_size{from[0].frame_size, from[0].frame_size + from[1].frame_size};
    Bytes out(clip.begin(), clip.begin() + kIce + 0x60);
    for (u32 g = 0; g < 2; ++g) {
        const Bytes code = ConvertGroup(ice, pose, g, frame_size[g]);
        const size_t entry = kIce + 0x30 + 16 * g;
        Put(out, entry, u32(out.size() - kIce)), Put(out, entry + 4, u16(g)), Put(out, entry + 6, u16(1));
        Put(out, entry + 8, u16(code.size())), Put(out, entry + 10, u16(frame_size[g])), Put(out, entry + 12, u16(0));
        out[entry + 14] = u8(kHeroJoints[g]), out[entry + 15] = g ? 3 : 0;  // joints and float channels: the game skips a group whose counts are not the skeleton's
        for (u32 j = 0; j < 128; j += 64)  // valid joints, from the top bit of each u64
            Append(out, kHeroJoints[g] >= j + 64 ? ~u64(0) : ~u64(0) << (j + 64 - kHeroJoints[g]));
        if (g) Append(out, u64(1) << 63), Append(out, u64(0));  // the first float, as in the source
        out.insert(out.end(), code.begin(), code.end());
    }
    for (u32 g = 0; g < 2; ++g) {
        const size_t begin = out.size();
        for (u32 f = 0; f < frames; ++f)
            for (u32 s = 0; s <= g; ++s) {
                const auto* data = ice.subspan(from[s].first_frame + f * from[s].frame_size, from[s].frame_size).data();
                out.insert(out.end(), data, data + from[s].frame_size);
            }
        Pad(out, 16);
        Put(out, kIce + 0x50 + 8 * g, u32(begin - kIce)), Put(out, kIce + 0x54 + 8 * g, u32((out.size() - begin) / 16));
    }
    out.resize(out.size() + 0x10), Pad(out, 0x40);  // the bit reader looks past the last frame
    Put(out, kIce + 4, hierarchy), Put(out, 0x1e, kWidestClip);
    for (const u32 at : {0x5c, 0xa0, 0xb4, 0xc8}) {
        if (Get<u32>(clip, at) != clip.size()) Fail("unexpected animation clip header");
        Put(out, at, u32(out.size()));
    }
    return out;
}

constexpr const char* kClips[]{
    "wpnOlympusAirBolt", "wpnOlympusBlock", "wpnOlympusMagicEnter", "wpnOlympusMagicExit", "wpnOlympusMagicLoop", "wpnOlympusSpecialBolt",
    "wpnOlympusSpecialRush", "wpnOlympusSpecialUpper", "wpnOlympusSlam01", "wpnOlympusSlam03", "wpnOlympusSlam04", "wpnOlympusSlash02",
    "wpnOlympusSpecialStab", "wpnOlympusGOW301", "wpnOlympusSlamStart", "wpnOlympusSlashStart", "godOlympusJumpSlash"};

// The height (y) of joint 0 in a converted clip, constant and zero: all the other joints hang from it.
u32 RootHeight(View clip) {
    const View ice = clip.subspan(kIce);
    const Group g(ice, 0);
    for (u32 at = g.code; const u16 c = Get<u16>(ice, at); at += 2 + 2 * Words(c)) {
        const u32 count = Get<u16>(ice, at + 2) & 0x7fff, list = g.code + (Get<u16>(ice, at + 6) & 0xfff0);
        for (u32 i = 0; c == 0x16 && i < count; ++i)
            if ((Get<u16>(ice, list + 2 * i) & 0xfff0) == 0x20) return kIce + list + 2 * count + 6 * i + 2;
    }
    Fail("the leap has no constant height");
}

Bytes AddClips(View hero, View fear, u32& leap_height) {
    const Pack to(hero), from(fear);
    const View pose = hero.subspan(to.skeleton + 0x10 + 0x60, 48 * (kHeroJoints[0] + kHeroJoints[1]));
    const u32 hierarchy = Get<u32>(hero, to.skeleton + 0x14), clips = Get<u32>(hero, 0x24), table = 0x2c + 4 * to.count;
    if (Get<u16>(hero, to.skeleton + 0x20) != kHeroJoints[0] + kHeroJoints[1] || Get<u16>(fear, from.skeleton + 0x20) != kFearJoints[0] + kFearJoints[1] ||
        to.Sub(0) < table + 4 + 16)
        Fail("unexpected skeleton");
    Bytes out(hero.begin(), hero.end());
    Pad(out, 0x40);
    const size_t sub = out.size();
    const u32 like = to.Clip(Hash("wpnOlympusSlash01")).second;  // the hero's Blade of Olympus sub-pack
    out.insert(out.end(), hero.begin() + like, hero.begin() + like + 0x58);
    constexpr std::string_view name = "OlympusCut";
    std::memset(out.data() + sub + 0x18, 0, 0x38), std::memcpy(out.data() + sub + 0x18, name.data(), name.size());
    Put(out, sub, to.count), Put(out, sub + 8, clips), Put(out, sub + 0x10, u32(std::size(kClips))), Put(out, sub + 0x50, Hash(name));
    out.resize(out.size() + 4 * std::size(kClips)), Pad(out, 0x40);
    for (u32 i = 0; i < std::size(kClips); ++i) {
        Bytes clip = ConvertClip(from.Clip(Hash(kClips[i])).first, pose, hierarchy);
        if (kClips[i] == std::string_view("godOlympusJumpSlash")) leap_height = RootHeight(clip);
        Put(out, sub + 0x58 + 4 * i, u32(out.size() - sub));
        out.insert(out.end(), clip.begin(), clip.end());
    }
    // One more offset in the table: the descriptors move 4 bytes into the padding before the first sub-pack.
    std::memmove(out.data() + table + 4, out.data() + table, 16);
    Put(out, table, u32(sub)), Put(out, table + 4 + 12, u32(out.size()));
    Put(out, 0x1c, u32(out.size())), Put(out, 0x22, u16(to.count + 1)), Put(out, 0x24, u32(clips + std::size(kClips)));
    return out;
}

// ---- Move scripts. Offsets are R_HERO00.WAD's, as research and gowscope show them; At() makes them payload offsets.
// A move: halves speed and blend, flags, clip and name hashes, then three {offset, count} lists of offsets (branches, hit
// windows, timed events). Every offset is relative to its own position. ----

constexpr u32 At(u32 file) { return file - 0xe10; }
enum Move : u32 {
    Idle = At(0x6820), RunEnter = At(0x68e8), RunStop = At(0x69d4), RunLoop = At(0xf7160), Fall = At(0xf69c8), CombatLand = At(0xf6a70),
    Strike01 = At(0x6adc), Strike02 = At(0x6b74), Strike03 = At(0x6c10), Strike04 = At(0x6cac), Strike06 = At(0x6d48), Strike07 = At(0xf45ac),
    Slam11 = At(0x6f64), Slam21 = At(0x70d8), End = At(0x87cc), AirEnd = At(0xb90c),
    Slam01 = At(0x19a0a4), Spin = At(0x199ce0), Rush = At(0x1967cc), Leap = At(0x197204), LeapLoop = At(0x197320), LeapEnd = At(0x197440),
    LeapHit = At(0x197ec8), Plunge = At(0x1966b4),  // the shipped moves nothing reached
};
enum List : u32 { Branches = 0x10, Windows = 0x18, Events = 0x20 };
enum Button : u8 { Cross = 1, Square = 2, Triangle = 3, Circle = 4, L1 = 5, R1 = 8, R2 = 9, Auto = 0xc, Blocked = 0x13, Script = 0x2a };
enum Press : u8 { Pressed = 1, Held = 3, Down = 4, Released = 5 };
// When a branch may be taken. Ground/Air alone: at the end of its time range (the input is remembered); Now: at once.
constexpr u32 Ground = 1, Air = 2, Now = 0x200000;

constexpr u32 kEvades[]{At(0xf3d48), At(0xf3d80), At(0xf3db8), At(0xf3df0)};  // branches of MOV_OlympusRunSlam11
constexpr u32 kIdleAtEnd = At(0x6fc0), kThrow = At(0xf6560);
constexpr u32 kEffects = At(0xf3fdc), kUpdate = At(0xf4030);                  // SCR_FullScreenEffect, SCR_GodModeUpdate
constexpr u32 kRelaxed = At(0xf9288);                                         // the state flags of MOV_OlympusIdle
// What every live rage attack has for its whole length: attack state, trails' rumble, steering, SCR_BloodPointsAdjust, hit sound.
constexpr u32 kAttack[]{At(0xf3f54), At(0xf3f6c), At(0xf3fa0), At(0xf3fd2), kEffects, At(0xf4024), kUpdate, At(0xf403c), At(0xf41a4)};
constexpr u32 kSwing = At(0xf4134), kFinalSwing = At(0xf416c), kGroundHit = At(0xf4188), kShout = At(0xf41f8), kGrunt = At(0xf41dc);
constexpr u32 kIntoGround = At(0x2178c), kReckoning = At(0x21738);
constexpr u32 kRecovery = At(0xf3f60);                                         // from here a hit or a guard may interrupt
constexpr u32 kShockwave[]{At(0xf4010), At(0xf404c), At(0xf40cc), At(0xf4100)};  // RunSlam11's ground impact: effect, concussion, rumble
constexpr u32 kCamera[]{At(0x199e74), At(0x197010)}, kSlowOnHit = At(0x199e5e);  // Spin's smooth zoom (0.80), Rush's closer zoom (0.75); Spin's hit slow-mo
constexpr u32 kLight = At(0xf3ec4), kLaunch = At(0x196f04);                    // hit windows: a stagger, a knock back

struct Hit { float from, to, damage; bool launch = false; };

class Scripts {
public:
    explicit Scripts(View original) : out(original.begin(), original.end()) {
        Pad(out, 16);
        out.resize(kScriptBytes + sizeof(Header));
    }
    Bytes Finish(u32 leap_height) {
        BuildCombos(), BuildSpecials(), BuildBlast();
        Header h{kMagic, kVersion, 0, u32(out.size() - kScriptBytes), u32(gates.size()), 0, 0, leap_height};
        for (const Gate& g : gates) Append(out, g);
        constexpr u16 push = 0x5bd0, gravity = 0xe9dc;  // 250 and -3000, as in the rage's concussions
        const auto tier = [&](std::int16_t hits, float damage, float seconds, float radius) {
            Append(out, BlastTier{hits, 0, damage, 5, 0, -1, seconds, radius, Hash("zeroJoint"), {push, gravity, 0}, {push, gravity, 0}});
            ++h.tier_count;
        };
        h.tiers = u32(out.size() - kScriptBytes);
        tier(kBlastHits, 4, 2, 9), tier(30, 6, 2.5f, 11), tier(60, 8, 3, 13), tier(100, 12, 3.5f, 16);
        std::memcpy(out.data() + kScriptBytes, &h, sizeof(h));
        Pad(out, 16);
        return std::move(out);
    }

private:
    static constexpr std::int16_t kBlastHits = 10;
    Bytes out;
    std::vector<Gate> gates;
    std::map<u32, std::vector<u32>> added, added_front;
    std::array<u32, 6> combo_moves{};

    void Link(u32 at, u32 target) { Put(out, at, s32(target - at)); }
    std::vector<u32> Read(u32 move, List list) const {
        std::vector<u32> items(Get<u32>(out, move + list + 4));
        const u32 at = move + list + Get<u32>(out, move + list);
        for (u32 i = 0; i < items.size(); ++i) items[i] = at + 4 * i + Get<u32>(out, at + 4 * i);
        return items;
    }
    void Write(u32 move, List list, const std::vector<u32>& items) {
        const u32 at = u32(out.size());
        out.resize(at + 4 * items.size());
        for (u32 i = 0; i < items.size(); ++i) Link(at + 4 * i, items[i]);
        Put(out, move + list + 4, u32(items.size()));
        items.empty() ? Put(out, move + list, 0u) : Link(move + list, at);
    }
    u32 Clone(u32 from, u32 size) {
        Pad(out, 4);
        const u32 at = u32(out.size());
        out.resize(at + size);
        std::memcpy(out.data() + at, out.data() + from, size);
        Pad(out, 4);
        return at;
    }

    u32 Branch(u32 target, u32 state, Button button, Press press = Pressed, float from = 0, float to = 1, float blend = 0) {
        const u32 at = Clone(At(0x6878), 0x38);  // MOV_OlympusIdle's own loop: the rage active, no other condition
        Link(at, target), Put(out, at + 8, state);
        Put(out, at + 0x14, Half(from)), Put(out, at + 0x16, Half(to)), Put(out, at + 0x18, Half(blend));
        out[at + 0x30] = button, out[at + 0x31] = press;
        return at;
    }
    u32 Moving(float from) {  // to the run as soon as the stick asks for it
        const u32 at = Branch(RunEnter, Ground | Now, Auto, Pressed, from);
        out[at + 0x32] = 2;
        return at;
    }
    // The rage ran out: MOV_OlympusEnd on the ground, AirEnd in the air.
    void Exhausted(std::vector<u32>& list, float from) {
        for (const auto [source, state] : {std::pair{At(0xf3e28), Ground}, {At(0xf3e60), Air}}) {
            const u32 at = Clone(source, 0x38);
            Link(at, state == Ground ? End : AirEnd), Put(out, at + 0x14, Half(from));
            list.push_back(at);
        }
    }
    // An attack's next one: remembered until `at`, immediate after it.
    void Follow(std::vector<u32>& list, Button button, u32 target, float at) {
        list.push_back(Branch(target, Ground, button, Pressed, 0, at, .1f));
        list.push_back(Branch(target, Ground | Now, button, Pressed, at, 1, .1f));
    }
    void Release(std::vector<u32>& list, float recovery) {
        list.push_back(kIdleAtEnd), list.push_back(Moving(recovery)), list.push_back(kThrow);
        list.insert(list.end(), std::begin(kEvades), std::end(kEvades));
        Exhausted(list, recovery);
    }
    u32 Event(u32 from, float start, float end = 1) {
        constexpr auto size = [](u8 type) { return type == 9 ? 0x1c : type == 0x14 ? 0x14 : type == 0x2c || type == 0x2d ? 0x34 : type == 0x31 ? 0x66 : 0xc; };
        const u32 at = Clone(from, u32(size(out[from])));
        Put(out, at + 4, Half(start)), Put(out, at + 6, Half(end));
        if (out[from] == 0x14) Link(at + 12, from + 12 + Get<u32>(out, from + 12));
        return at;
    }
    u32 NewMove(std::string_view name, std::string_view clip, float speed, float blend = .1f) {
        const u32 at = u32(out.size());
        out.resize(at + 0x28);
        Put(out, at, Half(speed)), Put(out, at + 2, Half(blend)), Put(out, at + 4, 0x1700u), Put(out, at + 8, Hash(clip));
        Put(out, at + 12, Hash(name));
        return at;
    }
    void Attack(u32 move, std::initializer_list<Hit> hits, float recovery, float shockwave = 0) {
        std::vector<u32> windows, events(std::begin(kAttack), std::end(kAttack));
        for (const Hit& hit : hits) {
            if (hit.to > hit.from) {  // else only the sound of the swing
                const u32 at = Clone(hit.launch ? kLaunch : kLight, 0x24);
                Put(out, at, Half(hit.from)), Put(out, at + 2, Half(hit.to)), Put(out, at + 0x16, Half(hit.damage));
                windows.push_back(at);
            }
            events.push_back(Event(hit.damage >= 15 ? kFinalSwing : kSwing, std::max(hit.from - .06f, .01f)));
        }
        events.push_back(Event(recovery > .6f ? kShout : kGrunt, .02f)), events.push_back(Event(kRecovery, recovery));
        if (shockwave > 0) {
            for (const u32 e : kShockwave) events.push_back(Event(e, shockwave));
            events.push_back(Event(kGroundHit, shockwave));
        }
        Write(move, Windows, windows), Write(move, Events, events);
    }

    // What the shipped specials do: the camera moves in, closer from `finish`, and the hits after it run in slow motion.
    void Cinematic(u32 move, float finish) {
        auto events = Read(move, Events);
        events.insert(events.end(), {Event(kCamera[0], 0, finish), Event(kCamera[1], finish), Event(kSlowOnHit, finish)});
        Write(move, Events, events);
    }

    // Points a shipped branch elsewhere while the part is on.
    void Retarget(Part part, std::initializer_list<u32> branches, u32 target) {
        for (const u32 file : branches) gates.push_back({At(file), part, Get<u32>(out, At(file)), target - At(file)});
    }
    // Branches added to a shipped move stay without any valid state, so the game skips them, until the part is on.
    void Add(Part part, u32 move, u32 branch, bool front = false) {
        gates.push_back({branch + 8, part, 0, Get<u32>(out, branch + 8)});
        Put(out, branch + 8, 0u);
        (front ? added_front : added)[move].push_back(branch);
    }
    void WriteAdded() {
        for (auto& [move, branches] : added_front) {
            auto list = Read(move, Branches);
            list.insert(list.begin(), branches.begin(), branches.end());
            Write(move, Branches, list);
        }
        for (auto& [move, branches] : added) {
            auto list = Read(move, Branches);
            list.insert(list.end(), branches.begin(), branches.end());
            Write(move, Branches, list);
        }
        added_front.clear(), added.clear();
    }

    void BuildCombos() {
        const u32 slash = NewMove("MOV_OlympusCutSlash02", "wpnOlympusSlash02", 1.7f), slam1 = NewMove("MOV_OlympusCutSlam01", "wpnOlympusSlam01", 1.5f),
                  slam3 = NewMove("MOV_OlympusCutSlam03", "wpnOlympusSlam03", 1.5f), slam4 = NewMove("MOV_OlympusCutSlam04", "wpnOlympusSlam04", 1.35f),
                  slashes = NewMove("MOV_OlympusCutSlashStart", "wpnOlympusSlashStart", 1.5f),
                  slams = NewMove("MOV_OlympusCutSlamStart", "wpnOlympusSlamStart", 1.5f);
        combo_moves = {slash, slam1, slam3, slam4, slashes, slams};
        const auto hold = [&](Button button, u32 target, float from, float to) { return Branch(target, Ground, button, Held, from, to, .05f); };

        Attack(slash, {{.48f, .57f, 7}}, .66f);
        std::vector<u32> list;
        Follow(list, Square, Strike02, .62f), Follow(list, Triangle, Slam11, .62f), Follow(list, Cross, Slam21, .62f);
        list.push_back(hold(Square, slashes, .5f, .6f));
        Release(list, .8f), Write(slash, Branches, list);

        Attack(slam1, {{.33f, .42f, 10}}, .55f);
        list.clear();
        Follow(list, Triangle, slam3, .5f), Follow(list, Square, Strike01, .5f), Follow(list, Cross, Slam21, .5f);
        list.push_back(hold(Triangle, slams, .38f, .48f));
        Release(list, .75f), Write(slam1, Branches, list);

        Attack(slam3, {{.21f, .32f, 12}}, .5f);
        list.clear();
        Follow(list, Triangle, slam4, .45f), Follow(list, Square, Strike01, .45f), Follow(list, Cross, Slam21, .45f);
        Release(list, .75f), Write(slam3, Branches, list);

        Attack(slam4, {{.46f, .56f, 25, true}}, .7f, .52f);
        list.clear();
        Follow(list, Square, Strike01, .75f), Follow(list, Triangle, Slam11, .75f), Follow(list, Cross, Slam21, .75f);
        Release(list, .8f), Write(slam4, Branches, list);

        Attack(slashes, {{.20f, .24f, 6}, {.28f, .32f, 6}, {.36f, .40f, 6}, {.44f, .48f, 6}, {.51f, .56f, 6}, {.78f, .84f, 15, true}}, .86f);
        list.clear();
        Follow(list, Square, Strike01, .86f), Follow(list, Triangle, Slam11, .86f), Follow(list, Cross, Slam21, .86f);
        Release(list, .88f), Write(slashes, Branches, list);

        Attack(slams, {{.15f, .20f, 8}, {.35f, .40f, 8}, {.47f, .52f, 8}, {.72f, .79f, 25, true}}, .84f, .75f);
        list.clear();
        Follow(list, Square, Strike01, .86f), Follow(list, Triangle, Slam11, .86f), Follow(list, Cross, Slam21, .86f);
        Release(list, .88f), Write(slams, Branches, list);

        // MOV_OlympusRunSlam01 ships without the rage's events, evades or a way back to the idle; its own triangle branch
        // would leave it on the first frame.
        auto events = Read(Slam01, Events);
        events.insert(events.end(), std::begin(kAttack), std::end(kAttack) - 1);  // it has the hit sound
        events.push_back(Event(kRecovery, .86f));
        Write(Slam01, Events, events);
        list.clear();
        Follow(list, Triangle, Slam11, .86f), Follow(list, Square, Strike01, .86f), Follow(list, Cross, Slam21, .86f);
        Release(list, .9f), Write(Slam01, Branches, list);

        Retarget(Combos, {0xf9080, 0xf8834, 0xf77b0, 0xf68b0, 0xf8408, 0xf73bc, 0xf6b60}, Slam01);  // triangle: idle, run, stop, hits, landing
        Retarget(Combos, {0x6b3c, 0xf6410}, slash);                                                  // square in the first strike
        Retarget(Combos, {0xf5f70, 0xf5fa8, 0xf5a88, 0xf5ac0, 0xf55a0, 0xf55d8, 0xf50c0, 0xf50f8, 0xf4b00, 0xf4b38}, slam1);  // triangle in the later ones
        Add(Combos, Strike01, hold(Square, slashes, .17f, .27f));
        Add(Combos, Slam11, hold(Triangle, slams, .16f, .28f));
        Add(Combos, Fall, Branch(Plunge, Air | Now, Triangle));
        WriteAdded();
    }

    void BuildSpecials() {
        const u32 stance = NewMove("MOV_OlympusCutBlock", "wpnOlympusBlock", 1), upper = NewMove("MOV_OlympusCutUpper", "wpnOlympusSpecialUpper", 1.15f),
                  stab = NewMove("MOV_OlympusCutStab", "wpnOlympusSpecialStab", 1.5f), bolt = NewMove("MOV_OlympusCutBolt", "wpnOlympusSpecialBolt", 1.25f),
                  air = NewMove("MOV_OlympusCutAirBolt", "wpnOlympusAirBolt", 1.25f);
        Write(stance, Events, {kRelaxed, kEffects, kUpdate});
        std::vector<u32> list{Branch(Idle, Ground, Auto), Branch(stance, Ground, L1, Down), Branch(stance, Ground, Blocked), Branch(Idle, Ground | Now, L1, Released),
                              Branch(Spin, Ground | Now, Square, Pressed, 0, 1, .1f), Branch(upper, Ground | Now, Triangle, Pressed, 0, 1, .1f),
                              Branch(Rush, Ground | Now, Circle, Pressed, 0, 1, .1f), Branch(Leap, Ground | Now, Cross, Pressed, 0, 1, .1f),
                              Branch(bolt, Ground | Now, R2, Pressed, 0, 1, .1f)};
        list.insert(list.end(), std::begin(kEvades), std::end(kEvades));
        Exhausted(list, 0), Write(stance, Branches, list);

        const auto next = [&](float at) {
            Follow(list, Square, Strike01, at), Follow(list, Triangle, Slam11, at), Follow(list, Cross, Slam21, at);
        };
        Attack(upper, {{.45f, .55f, 15, true}, {.73f, .80f, 30, true}}, .84f, .75f);
        Cinematic(upper, .72f);
        list.clear(), next(.84f), Release(list, .86f), Write(upper, Branches, list);

        Attack(stab, {{.10f, .16f, 8}, {.36f, .44f, 10}, {.76f, .84f, 20, true}}, .86f);
        Cinematic(stab, .7f);
        list.clear(), next(.88f), Release(list, .88f), Write(stab, Branches, list);

        Attack(bolt, {{.38f, .38f, 15}}, .6f);  // cut_content.cpp throws the bolt itself
        list.clear(), next(.65f), Release(list, .75f), Write(bolt, Branches, list);

        Attack(air, {{.31f, .31f, 15}}, .6f);
        list = {Branch(Fall, Air, Auto), Branch(CombatLand, Ground | Now, Auto, Pressed, .45f)};
        Exhausted(list, .6f), Write(air, Branches, list);

        list.clear(), next(.78f), Release(list, .82f), Write(Spin, Branches, list);  // it ships with no branch at all
        {
            auto events = Read(Spin, Events);
            events.push_back(kEffects), Write(Spin, Events, events);  // its shipped SCR_FullScreenEffect is zeroed out
        }

        // The leaps ship with the evades, items and magic of the other weapons; the rage has its own evades and none of the rest.
        const auto relink = [&](u32 move, u32 kept, bool combo) {
            const auto shipped = Read(move, Branches);
            list.assign(shipped.begin(), shipped.begin() + kept);
            if (combo) Follow(list, Square, stab, .66f);
            list.insert(list.end(), std::begin(kEvades), std::end(kEvades));
            list.insert(list.end(), shipped.end() - 2, shipped.end());  // MOV_OlympusEnd and AirEnd
            Write(move, Branches, list);
            if (move == LeapEnd) return;
            auto events = Read(move, Events);
            // Leap and LeapLoop ship with tight low closeup cameras (0.35) that crop Kratos while airborne; widen to Spin's 0.80.
            if (move == Leap || move == LeapLoop)
                for (u32& e : events)
                    if (out[e] == 0x31) e = Clone(e, 0x66), Put(out, e + 0xe, Half(.80f));
            events.push_back(kEffects);  // Rush and LeapLoop lack SCR_FullScreenEffect; Leap and LeapHit ship with it zeroed out
            Write(move, Events, events);
        };
        relink(Rush, 1, true), relink(Leap, 2, false), relink(LeapLoop, 3, false), relink(LeapEnd, 1, false), relink(LeapHit, 1, false);

        // Immediate L1 block cancel from normal strings (matching Blades of Exile, with a short blend; L1 specials stay uninterruptible).
        for (const u32 move : {Idle, RunEnter, RunLoop, RunStop, CombatLand, Strike01, Strike02, Strike03, Strike04, Strike06, Strike07, Slam11, Slam21, Slam01})
            Add(Specials, move, Branch(stance, Ground | Now, L1, Down, 0, 1, .08f), true);
        for (const u32 move : combo_moves) Add(Specials, move, Branch(stance, Ground | Now, L1, Down, 0, 1, .08f), true);
        for (const u32 move : {Idle, RunEnter, RunLoop, RunStop}) Add(Specials, move, Branch(bolt, Ground | Now, R2, Pressed, 0, 1, .1f));
        Add(Specials, Fall, Branch(air, Air | Now, R2, Pressed, 0, 1, .1f));
        WriteAdded();
    }

    void BuildBlast() {
        const u32 enter = NewMove("MOV_OlympusCutBlastEnter", "wpnOlympusMagicEnter", 1.25f), loop = NewMove("MOV_OlympusCutBlastLoop", "wpnOlympusMagicLoop", 1),
                  exit = NewMove("MOV_OlympusCutBlastExit", "wpnOlympusMagicExit", 1.25f);
        Write(enter, Events, {kAttack[0], kEffects, kUpdate, Event(kShout, .02f), Event(kReckoning, .02f), Event(kGroundHit, .8f), Event(kIntoGround, .8f)});
        std::vector<u32> list{Branch(loop, Ground, Auto)};
        Exhausted(list, 0), Write(enter, Branches, list);

        const u32 script = Clone(kUpdate, 0xc);
        Put(out, script + 8, Hash("SCR_GodModeComboBlast"));
        Write(loop, Events, {kAttack[0], kEffects, kUpdate, script});
        list = {Branch(loop, Ground, Auto), Branch(exit, Ground | Now, Script)};
        Exhausted(list, 0), Write(loop, Branches, list);

        Write(exit, Events, {kEffects, kUpdate, Event(kRecovery, .3f)});
        list.clear(), Release(list, .5f), Write(exit, Branches, list);

        for (const u32 move : {Idle, RunEnter, RunLoop, RunStop, Strike01, Strike02, Strike03, Strike04, Strike06, Strike07, Slam11}) {
            const bool striking = move != Idle && move != RunEnter && move != RunLoop && move != RunStop;
            const u32 at = Branch(enter, Ground | Now, R1, Pressed, striking ? .5f : 0, 1, .1f);
            Put(out, at + 0x22, kBlastHits);  // only with that many hits on the counter
            Add(Blast, move, at);
        }
        WriteAdded();
    }
};

// Only the particle systems (BottomDust, BottomRock, lightningTwirl + vortex/gravity fields) from goolympustornado,
// omitting the Blades of Athena tornado mesh (MDL_aacca187) and its 23 textures/shaders.
constexpr const char* kTornadoTextures[]{"TX3CA1DF38.52CCF09C.dds", "TXEBDDEDC4.FC235A91.dds", "TXE142661B.2300443B.dds"};

void AppendTornado(Bytes& out, View hero, View fear) {
    const auto copy_rec = [&](size_t at) {
        const View rec = WholeRecord(fear, at);
        out.insert(out.end(), rec.begin(), rec.end());
    };
    const auto copy_range = [&](size_t begin, size_t end) {
        if (begin >= end) Fail("unexpected goolympustornado range");
        out.insert(out.end(), fear.begin() + begin, fear.begin() + end);
    };
    for (const char* name : kTornadoTextures)
        if (!TryFindRecord(hero, kTexture, name)) copy_rec(FindRecord(fear, kTexture, name));
    // MAT_particleshader1 and MAT_particleshader2 (each wrapped in GroupStart/GroupEnd).
    const size_t ps1 = FindRecord(fear, 0x560001, "MAT_particleshader1") - 64;
    const size_t ps_end = FindRecord(fear, 0x770001, "F46E4102_FFFFFFFF");
    copy_range(ps1, ps_end);
    copy_rec(FindRecord(fear, kAnimation, "ANM_olympustornado"));
    // Emitters, vortex/gravity fields, particle sets/containers, then goolympustornado without its MDL_aacca187 attachment.
    const size_t emitters = FindRecord(fear, 0x2a0001, "PEM_BDemit");
    const size_t end = FindRecord(fear, 0x9000b, "DC_WAD_R_KratosFear10");
    for (size_t at = emitters; at < end;) {
        const View rec = WholeRecord(fear, at);
        const auto* text = reinterpret_cast<const char*>(rec.data() + 8);
        if (!(Get<u32>(rec, 0) == 1 && std::string_view(text, strnlen(text, 56)) == "MDL_aacca187"))
            out.insert(out.end(), rec.begin(), rec.end());
        at += rec.size();
    }
}

struct Stamp { u32 magic = kMagic, version = kVersion; u64 hero, fear; };  // the G3_CUT record, last in the file
Stamp MakeStamp(const std::filesystem::path& hero, const std::filesystem::path& fear) {
    return {.hero = std::filesystem::file_size(hero), .fear = std::filesystem::file_size(fear)};
}
} // namespace

bool Current(const std::filesystem::path& hero, const std::filesystem::path& fear, const std::filesystem::path& output) try {
    std::ifstream file(output, std::ios::binary);
    std::array<char, sizeof(Stamp)> found{};
    const Stamp wanted = MakeStamp(hero, fear);
    return file.seekg(-std::streamoff((sizeof(Stamp) + 15) & ~size_t(15)), std::ios::end).read(found.data(), found.size()) &&
           !std::memcmp(found.data(), &wanted, sizeof(wanted));
} catch (const std::exception&) {
    return false;
}

bool BuildWad(const std::filesystem::path& hero, const std::filesystem::path& fear, const std::filesystem::path& output) try {
    const auto start = std::chrono::steady_clock::now();
    const Bytes wad = ReadFile(hero), source = ReadFile(fear);
    const size_t scripts = FindRecord(wad, kScripts, "DC_WAD_R_Hero"), animation = FindRecord(wad, kAnimation, "ANM_hero");
    u64 hash = 0xcbf29ce484222325;
    for (const u8 b : Payload(wad, scripts)) hash = (hash ^ b) * 0x100000001b3;
    if (Payload(wad, scripts).size() != kScriptBytes || hash != 0x7b58dd1e4321fb6b || scripts > animation) Fail(std::format("unexpected move scripts {:#x}", hash));

    Bytes out;
    out.reserve(wad.size() + 0x380000);
    size_t copied = 0;
    const auto replace = [&](size_t record, const Bytes& payload) {
        out.insert(out.end(), wad.begin() + copied, wad.begin() + record + 64);
        Put(out, out.size() - 60, u32(payload.size()));
        out.insert(out.end(), payload.begin(), payload.end());
        Pad(out, 16);
        copied = record + 64 + ((u64(Get<u32>(wad, record + 4)) + 15) & ~u64(15));
    };
    u32 leap_height = 0;
    const Bytes clips = AddClips(Payload(wad, animation), Payload(source, FindRecord(source, kAnimation, "ANM_kratosfear")), leap_height);
    replace(scripts, Scripts(Payload(wad, scripts)).Finish(leap_height));
    replace(animation, clips);
    out.insert(out.end(), wad.begin() + copied, wad.end());
    AppendTornado(out, wad, source);
    const Stamp stamp = MakeStamp(hero, fear);
    AppendRecord(out, 0x16, "G3_CUT", {reinterpret_cast<const u8*>(&stamp), sizeof(stamp)});  // no loader handler: skipped
    Install(output, out);
    Log(std::format("Cut content: made {} (+{} bytes) in {} ms", output.filename().string(), out.size() - wad.size(),
                    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count()));
    return true;
} catch (const std::exception& e) {
    Log(std::format("Cut content: cannot make {} ({}); the original stays", output.filename().string(), e.what()));
    return false;
}
}
