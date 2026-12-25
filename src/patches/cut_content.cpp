// SPDX-License-Identifier: GPL-2.0-or-later
#include "patches/cut_content.h"
#include "main/host.h"
#include "patches/cut_wad.h"
#include "patches/extras.h"
#include "patches/hooks_internal.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <format>
#include <map>
#include <mutex>
#include <utility>
#include <vector>

namespace Gow3::CutContent {
namespace {
using Hooks::Guest;
std::atomic<bool> loading;  // the hero being loaded, or loaded last, comes from the rebuilt WAD

u32 Wanted() { return Extras::Enabled(Extras::Toggle::CutRage) ? (Combos | Specials | Blast) : 0; }

// 01100E40 reads a WAD's memory budget (heap and video bytes) from R_PERM's table. The game asks before it opens the file.
using BudgetFn = u64(PS4_SYSV_ABI*)(const char*, u32*, u32*, int);
BudgetFn original_budget;
constexpr u32 kExtraHeap = 1024 * 1024, kExtraVideo = 512 * 1024;  // added clips, scripts, and tornado particles
u64 PS4_SYSV_ABI Budget(const char* name, u32* heap, u32* video, int large) {
    const u64 found = original_budget(name, heap, video, large);
    if (name && !Hooks::CompareCaseInsensitive(name, "R_Hero")) {
        loading = Wanted() != 0;
        if (found && loading) *heap += kExtraHeap, *video += kExtraVideo;
    }
    return found;
}

template <class T> T Read(u64 address) { return *reinterpret_cast<const T*>(address); }

u64 Resolve(u64 handle) {  // an object from its handle; 0: gone
    const u64 entry = *Guest<const u64*>(0x44c098) + 8 + (handle >> 23 & 0x1ff) * 0x18;
    return handle & 7 || Read<u32>(entry) != u32(handle) ? 0 : Read<u64>(entry + 0x10);
}

// The script scales the vortex by the blast's radius, but the mesh is already a funnel (radius ~2 at the ground, flaring
// wider high up where it fades out). Scaling by .9 / 2.2 puts the visible vortex on the ground at ~90% of the damage area.
// Its shader fades to black and exports no alpha, as additive ones do, while the material asks for the ordinary alpha blend
// and only for the far side: a black wall behind Kratos. It gets both sides and the blue of the sword, as the blend's constant color.
void FixVortex(u64 effect) {
    constexpr float kWidth = .9f / 2.2f, kHeight = kWidth * .55f;
    for (const auto& [at, scale] : {std::pair{0x40, kWidth}, {0x54, kHeight}, {0x68, kWidth}}) *reinterpret_cast<float*>(effect + at) *= scale;
    u64 state = effect;
    for (const u32 at : {0x150, 0x100, 0x0, 0x38})
        if (!(state = Read<u64>(state + at))) return;
    constexpr u8 shipped[]{0, 0, 4, 0, 5, 1};  // add; source alpha, one minus source alpha
    if (std::memcmp(reinterpret_cast<const void*>(state + 0x10), shipped, sizeof(shipped))) return;
    auto* const bytes = reinterpret_cast<u8*>(state);
    bytes[0x12] = 13, bytes[0x14] = 1;                          // constant color, one
    bytes[0x16] = 230, bytes[0x17] = 165, bytes[0x18] = 65;     // blue first: the renderer does not swap it as it does the targets
    bytes[0x1b] |= 0x80;                                        // both sides
}

// SCR_GodModeComboBlast (01120CB0) still takes the event's owner (+0xb0) for a pointer; the shipped engine keeps the
// object's handle there, as every live script reads it. It gets the pointer for the length of the call. Nothing reserves
// the blast's effect either: by default no copy of an unreserved one may exist, so its first call raises that limit.
using BlastFn = void(PS4_SYSV_ABI*)(u64);
BlastFn original_blast;
void PS4_SYSV_ABI ComboBlast(u64 event) {
    u64& owner = *reinterpret_cast<u64*>(event + 0xb0);
    const u64 handle = owner;
    owner = Resolve(handle);
    if (!owner) return void(owner = handle);
    u32& limit = *Guest<u32*>(0x46bfe0);
    const u32 before = limit;
    const bool first = !(*reinterpret_cast<const u16*>(event + 0x4c) & 0x2000) && !*Guest<const u32*>(0x462664);  // the looped move joins a running blast
    if (first) limit = std::max(limit, 2u);
    original_blast(event);
    limit = before, owner = handle;
    if (const u64 effect = *Guest<const u64*>(0x462678); first && effect) FixVortex(effect);
}

// SCR_GodModeComboBlast's tables: five rows of 0x60 bytes, by the highest weapon level, each with an empty tier list.
void SetTiers(u64 tiers, u32 count) {
    const u64 global = *Guest<u64*>(0x420a58);
    if (!global) return;
    const u64 rows = global + 0x134 + *reinterpret_cast<const s32*>(global + 0x134);
    for (s32 i = 0; i < *reinterpret_cast<const s32*>(global + 0x138); ++i) {
        const u64 list = rows + i * 0x60 + 0x48;
        const s64 offset = s64(tiers - list);
        if (offset != s32(offset)) return Log("Cut content: the Combo Blast table is out of reach");
        reinterpret_cast<s32*>(list)[0] = s32(offset), reinterpret_cast<s32*>(list)[1] = s32(count);
    }
}

using Vec3 = std::array<float, 3>;
Vec3 operator+(Vec3 a, Vec3 b) { return {a[0] + b[0], a[1] + b[1], a[2] + b[2]}; }
Vec3 operator-(Vec3 a, Vec3 b) { return {a[0] - b[0], a[1] - b[1], a[2] - b[2]}; }
Vec3 operator*(Vec3 a, float s) { return {a[0] * s, a[1] * s, a[2] * s}; }
float Dot(Vec3 a, Vec3 b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

constexpr float kSearch = 28;
u32 Enemies(u64 controller) { return Guest<u32(PS4_SYSV_ABI*)(float, u64, u32, u64, int)>(0x6f2e0)(kSearch, controller, 2, 0, 1); }
u32 Enemy(u64 controller, u32 i) { return Guest<u32(PS4_SYSV_ABI*)(u64, u32)>(0x6f220)(controller, i); }
Vec3 Forward(u64 actor) { return Read<Vec3>(actor + 0x90) * -1; }  // the actor's third axis points behind him

// Turns `direction` to the nearest enemy ahead (within `min_dot`) and returns its distance; kSearch: none.
float Aim(u64 controller, Vec3 from, Vec3 axis, Vec3& direction, float min_dot = .6f) {
    float nearest = kSearch;
    for (u32 i = 0, count = Enemies(controller); i < count; ++i) {
        const u64 enemy = Resolve(Enemy(controller, i));
        if (!enemy) continue;
        const Vec3 to = Read<Vec3>(enemy + 0xa0) + Vec3{0, 1, 0} - from;
        const float distance = std::sqrt(Dot(to, to));
        if (distance < nearest && distance > .1f && Dot(to, axis) > distance * min_dot) nearest = distance, direction = to * (1 / distance);
    }
    return nearest;
}

u64 GodModeWad() { return Guest<u64(PS4_SYSV_ABI*)(u64, const char*)>(0x1f7320)(*Guest<const u64*>(0x15c4880), "WAD_R_W_GodMode"); }

void PlaceEffect(u64 effect, Vec3 at, Vec3 direction, float scale) {
    const float flat = std::max(std::hypot(direction[0], direction[2]), .001f);
    const Vec3 side{direction[2] / flat, 0, -direction[0] / flat};
    const Vec3 up{direction[1] * side[2], direction[2] * side[0] - direction[0] * side[2], -direction[1] * side[0]};
    const std::array<Vec3, 4> rows{side * scale, up * scale, direction * scale, at};
    for (u32 i = 0; i < 4; ++i) {
        const float row[]{rows[i][0], rows[i][1], rows[i][2], i == 3 ? 1.f : 0.f};
        std::memcpy(reinterpret_cast<void*>(effect + 0x40 + 0x10 * i), row, sizeof(row));
    }
    const u64 stamp = ++*Guest<u64*>(0x3cd7f8);  // the matrix is new: as SCR_GodModeComboBlast marks it
    *reinterpret_cast<u64*>(effect + 0x88) = Read<s16>(effect + 0x80) == -1 ? stamp : 0;
}

u64 SpawnEffect(u64 wad, const char* name, u32 min_limit) {
    const u64 wads = *Guest<const u64*>(0x15c4880), loader = Guest<const u64*>(0x15c47e0)[Read<u8>(wad + 8)];
    u32& limit = *Guest<u32*>(0x46bfe0);
    const u32 before = std::exchange(limit, std::max(limit, min_limit));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Read<u64>(Read<u64>(loader) + 0x80))(loader, wad);
    const u64 effect = Guest<u64(PS4_SYSV_ABI*)(const char*)>(0x17df00)(name);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Read<u64>(Read<u64>(wads) + 0x88))(wads);
    limit = before;
    return effect;
}

void DestroyEffect(u64& effect, bool alive) {
    if (effect && alive) Guest<void(PS4_SYSV_ABI*)(u64)>(0x17dfa0)(effect);
    effect = 0;
}

// The bolt of R2: the game has the two moves' clips and an unused blue effect (goOlympusSpecial), but no projectile for
// them. It flies from the tip of the sword along where Kratos aims (with a tight +/-12 deg assist) and pierces enemies.
// goOlympusSpecial is a short (~0.35 s) burst, so two instances alternate every 0.16 s to keep it lit for the whole flight.
struct Bolt {
    static constexpr float kSpeed = 30, kRadius = 2, kDamage = 25, kBlade = 1.8f, kScale = .75f, kPulse = .16f;
    std::array<u64, 2> effects{};
    u64 wad = 0;
    Vec3 at, direction;
    float left = 0, pulse = 0;
    u32 slot = 0;
    std::vector<u32> hit;

    void Spawn() {
        u64& target = effects[slot];
        slot ^= 1;
        DestroyEffect(target, GodModeWad() == wad);
        if ((target = SpawnEffect(wad, "goOlympusSpecial", 8u))) PlaceEffect(target, at, direction, kScale);
    }
    void Remove() {
        const bool alive = GodModeWad() == wad;
        for (u64& effect : effects) DestroyEffect(effect, alive);
        left = 0;
    }
    void Throw(u64 actor, u64 controller, bool air) {
        Remove();
        if (!(wad = GodModeWad())) return;
        const Vec3 forward = Forward(actor);
        direction = air ? Vec3{forward[0] * .9f, -.436f, forward[2] * .9f} : forward;
        static const u32 hand = Hash("rightWeapon1");
        const u64 skeleton = Read<u64>(Read<u64>(actor + 8) + 0x180);
        alignas(16) float joint[16]{};
        Guest<float*(PS4_SYSV_ABI*)(float*, u64, int)>(0x182a80)(joint, skeleton, Guest<int(PS4_SYSV_ABI*)(u64, u32)>(0x183a40)(skeleton, hand));
        at = Vec3{joint[12], joint[13], joint[14]} + direction * kBlade;
        Aim(controller, at, direction, direction, .975f);  // keep aligned with the blade (+/-12.8 deg max assist)
        left = kSearch, pulse = 0, slot = 0, hit.clear();
        Spawn();
    }
    void Fly(u64 controller, float seconds) {
        if (left <= 0) return;
        if (GodModeWad() != wad) return void((effects = {}, left = 0));  // it went with its WAD
        const float step = kSpeed * seconds;
        at = at + direction * step;
        if ((left -= step) <= 0) return Remove();
        if ((pulse += seconds) >= kPulse) pulse -= kPulse, Spawn();
        for (const u64 effect : effects)
            if (effect) PlaceEffect(effect, at, direction, kScale);
        for (u32 i = 0, count = Enemies(controller); i < count; ++i) {
            const u32 handle = Enemy(controller, i);
            const u64 enemy = Resolve(handle);
            if (!enemy || std::ranges::contains(hit, handle)) continue;
            const Vec3 away = Read<Vec3>(enemy + 0xa0) - at;
            if (std::hypot(away[0], away[2]) > kRadius || away[1] > 1.5f || away[1] < -4) continue;
            hit.push_back(handle);
            const u64 combat = Read<u64>(enemy + 0x250);
            constexpr u16 push[]{0x5bd0, 0xe9dc, 0};  // as the blast's: 250 and -3000
            Guest<u64(PS4_SYSV_ABI*)(float, float, u64, u64, int, int, u64, u32, u32, u32, u32, u32)>(0xe7840)(kDamage, 0, combat, 0, -1, -1, 0, 1, 0, 0, 0, 1);
            Guest<void(PS4_SYSV_ABI*)(u64, const u16*, u64)>(0xe73e0)(combat, push, 0);
        }
    }
};
Bolt bolt;

// Layers the imported goolympustornado vortex particles (BottomDust, BottomRock, lightningTwirl — without its mesh) and
// spiraling Blade of Olympus energy bursts (goOlympusSpecial) over goGodModeComboBlast's blue funnel.
struct VortexFx {
    static constexpr float kPulse = .09f, kSpin = 5.5f, kRise = 4.5f;
    struct Spark { u64 effect = 0; float angle = 0, dist = 0, y = 0, scale = 1; };
    u64 tornado = 0, hero_wad = 0, god_wad = 0;
    std::array<Spark, 4> sparks{};
    float clock = 0, phase = 0;
    u32 slot = 0;

    void Clear() {
        DestroyEffect(tornado, hero_wad && *Guest<const u64*>(0x453278) == hero_wad);
        const bool god_alive = god_wad && GodModeWad() == god_wad;
        for (Spark& s : sparks) DestroyEffect(s.effect, god_alive);
        hero_wad = 0, god_wad = 0, clock = 0;
    }
    void Tick(float seconds) {
        const u32 active = *Guest<const u32*>(0x462664);
        const u64 vortex = *Guest<const u64*>(0x462678), tier = *Guest<const u64*>(0x462670);
        const u64 current_hero = *Guest<const u64*>(0x453278), current_god = GodModeWad();
        if (!active || !vortex || !tier || !current_hero || !current_god) return Clear();
        if (hero_wad != current_hero || god_wad != current_god) Clear(), hero_wad = current_hero, god_wad = current_god;
        const Vec3 center = Read<Vec3>(vortex + 0x70);
        const float radius = Read<float>(tier + 0x10);
        if (!tornado && (tornado = SpawnEffect(hero_wad, "goolympustornado", 4u)))
            PlaceEffect(tornado, center, {0, 0, 1}, radius / 9.f);
        if ((clock -= seconds) <= 0) {
            clock = kPulse;
            Spark& s = sparks[slot];
            slot = (slot + 1) % sparks.size();
            DestroyEffect(s.effect, true);
            phase += 2.39996f;  // golden angle so bursts spread evenly around the funnel
            s.angle = phase;
            s.dist = radius * (.28f + .44f * float(slot & 1));
            s.y = .4f;
            s.scale = .9f + .05f * radius;
            s.effect = SpawnEffect(god_wad, "goOlympusSpecial", 8u);
        }
        for (Spark& s : sparks) {
            if (!s.effect) continue;
            s.angle += kSpin * seconds, s.y += kRise * seconds;
            const float c = std::cos(s.angle), sn = std::sin(s.angle);
            PlaceEffect(s.effect, {center[0] + c * s.dist, center[1] + s.y, center[2] + sn * s.dist}, {-sn, .25f, c}, s.scale);
        }
    }
};
VortexFx vortex_fx;

// What the restored moves need every frame. MOV_OlympusRunLeapLoop repeats the top of the jump, on a straight line over the
// floor at a constant speed, for as long as the target is away: up to 2 s in one pose. The flight gets a speed that covers
// the distance in under half a second, and the body an arc that ends with the strike, kept in the clip the leap's moves share.
void UpdateMoves(u64 scripts, u32 leap_height) {
    static u32 last, last_frames;
    static float seconds, clock, flight, height, peak;
    const u64 list = *Guest<const u64*>(0x44c098), actor = list ? Read<u64>(list + 0x18) : 0;
    const u64 record = actor ? Read<u64>(actor + 0x3f08) : 0, controller = actor ? Read<u64>(actor + 0x238) : 0;
    if (!record || !controller || !(Read<u8>(actor + 0x1c7) & 0x10)) return void((last = 0, bolt.Remove(), vortex_fx.Clear()));
    const float step = *Guest<const float*>(0x3cdcb8);
    const u32 move = Read<u32>(record + 0xc), frames = Read<u32>(actor + 0x50f8);
    const bool started = move != last || frames < last_frames;
    const float before = started ? 0 : seconds;
    seconds = before + step;

    static const u32 shot = Hash("MOV_OlympusCutBolt"), air = Hash("MOV_OlympusCutAirBolt"), run_up = Hash("MOV_OlympusRunLeap02"),
                     loop = Hash("MOV_OlympusRunLeapLoop"), clip_name = Hash("godOlympusJumpSlash");
    bolt.Fly(controller, step);
    vortex_fx.Tick(step);
    if (const float when = move == shot ? .48f : move == air ? .3f : 0; when > 0 && before < when && seconds >= when) bolt.Throw(actor, controller, move == air);

    constexpr float kPerSpeed = 3.65f, kStrike = .25f;  // units a second at speed 1; from the end of the flight to the blow
    auto* const longest = reinterpret_cast<u16*>(scripts + 0x199220 - 0xe10 + 8);  // the loop's event that ends it without a target
    if (move == loop && last == run_up) {
        Vec3 direction;
        const float distance = Aim(controller, Read<Vec3>(actor + 0xa0), Forward(actor), direction);
        const float way = distance < kSearch ? std::clamp(distance - 2, 1.5f, 14.f) : 7;
        clock = 0, flight = .16f + .02f * way, peak = .4f + .08f * way;
        *reinterpret_cast<u16*>(record) = Half(way / flight / kPerSpeed), *longest = Half(1);
    }
    if (flight > 0) {
        clock += step;
        const float x = clock / (flight + kStrike);
        height = std::max(4 * peak * x * (1 - x), 0.f);
        if (move == loop && clock > flight * 1.5f) *longest = 0;
        if (x >= 1 && move != loop) flight = 0;
        const u64 layer = Read<u64>(actor + 0x3e68), clip = layer ? Read<u64>(layer + 0x40) : 0;
        static u64 leap;
        if (clip && Read<u32>(clip + 0x20) == clip_name) leap = clip;
        if (leap && Read<u32>(leap + 0x20) == clip_name) *reinterpret_cast<u16*>(leap + leap_height) = Half(height);
    }
    last = move, last_frames = frames;
}
} // namespace

std::filesystem::path FindWad(const std::filesystem::path& game, std::string_view relative_path) {
    constexpr std::string_view prefix = "EXEC/WAD/PS4_LE/R_HERO0", suffix = ".WAD";
    if (!loading || relative_path.size() != prefix.size() + 1 + suffix.size() || !relative_path.starts_with(prefix) ||
        !relative_path.ends_with(suffix)) return {};
    static std::mutex lock;
    static std::map<char, std::filesystem::path> made;  // by costume; empty: it could not be made
    std::scoped_lock guard(lock);
    const auto [entry, first] = made.try_emplace(relative_path[prefix.size()]);
    if (first) {
        const auto hero = game / relative_path, fear = hero.parent_path() / "R_KRATOSFEAR10.WAD";
        auto output = game / PortDir::Root / "wads" / hero.stem();
        output += ".CUT.WAD";
        if (Current(hero, fear, output) || BuildWad(hero, fear, output)) entry->second = output;
    }
    return entry->second;
}

void Update() {
    const u64 wad = *Guest<const u64*>(0x453278);  // the hero, once loaded; the next value is another state's counter
    if (!loading || !wad) return;
    const u64 record = Guest<u64(PS4_SYSV_ABI*)(u32, u64)>(0x15ba00)(kExportHash, wad);
    if (!record) return;
    const u64 scripts = record - kExportOffset;
    auto* const h = reinterpret_cast<Header*>(scripts + kScriptBytes);
    if (h->magic != kMagic || h->version != kVersion) return;
    UpdateMoves(scripts, h->leap_height);
    u32 parts = Wanted();
    // The blast's effect is in this WAD; without it the game's script would read a null object.
    if (parts & Blast && !GodModeWad()) parts &= ~Blast;
    if (h->applied == parts) return;
    const auto* gates = reinterpret_cast<const Gate*>(reinterpret_cast<u64>(h) + h->gates);
    for (const Gate& g : std::span(gates, h->gate_count)) *reinterpret_cast<u32*>(scripts + g.at) = parts & g.part ? g.on : g.off;
    if (parts & Blast) SetTiers(reinterpret_cast<u64>(h) + h->tiers, h->tier_count);
    h->applied = parts;
    Log(std::format("Cut content: parts {:#x} on", parts));
}
} // namespace Gow3::CutContent

namespace Gow3::Hooks {
void AddCutContentHooks(Detours& detours) {
    constexpr u8 budget[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x68};
    CutContent::original_budget = reinterpret_cast<CutContent::BudgetFn>(PrepareTrampoline(0x100e40, budget));
    detours.emplace_back(0x100e40, reinterpret_cast<const void*>(CutContent::Budget));
    constexpr u8 blast[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x81, 0xec, 0xa8, 0x00, 0x00, 0x00};
    CutContent::original_blast = reinterpret_cast<CutContent::BlastFn>(PrepareTrampoline(0x120cb0, blast));
    detours.emplace_back(0x120cb0, reinterpret_cast<const void*>(CutContent::ComboBlast));
}
} // namespace Gow3::Hooks
