// SPDX-License-Identifier: GPL-2.0-or-later
#include "patches/hooks_internal.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <immintrin.h>
#include <utility>

namespace Gow3::Hooks {
namespace {
struct alignas(16) CollisionHit {
    __m128 point, normal;
    float distance;
    u32 unknown;
    uintptr_t node, surface;
    u8 extra[40];
};
static_assert(sizeof(CollisionHit) == 0x60 && offsetof(CollisionHit, node) == 0x28);
using RayQuery = u32(PS4_SYSV_ABI*)(__m128, __m128, u64, u64, u64, u64, u64, u64);
using ContactQuery = u64(PS4_SYSV_ABI*)(__m128, __m128, u64, u64, u64, u64, u64, u64);
using ModeQuery = u64(PS4_SYSV_ABI*)(uintptr_t, u32, u32, uintptr_t, __m128*);
using MotionPhysics = __m128(PS4_SYSV_ABI*)(uintptr_t, uintptr_t);
RayQuery original_ray_query;
ContactQuery original_hang_query;
ModeQuery original_mode_query;
MotionPhysics original_motion_physics, original_air_motion;
using ChargedPressFn = void(PS4_SYSV_ABI*)(uintptr_t);
ChargedPressFn original_charged_press;
using EntrySensor = void(PS4_SYSV_ABI*)(const u8*, uintptr_t, int);
EntrySensor original_entry_sensor;
using BindSoundDefinitionFn = void(PS4_SYSV_ABI*)(u8*, const u8*, const u8*);
BindSoundDefinitionFn original_bind_sound_definition;
using SoundEmitterFn = void(PS4_SYSV_ABI*)(uintptr_t);
SoundEmitterFn original_update_sound_emitter;
using DestroySoundEmitterFn = void(PS4_SYSV_ABI*)(uintptr_t, uintptr_t);
DestroySoundEmitterFn original_destroy_sound_emitter;
using UpdateMusicDeckFn = void(PS4_SYSV_ABI*)(float, uintptr_t);
UpdateMusicDeckFn original_update_music_deck, original_stop_music;
using PlayMusicDeckFn = void(PS4_SYSV_ABI*)(float, uintptr_t, const char*);
PlayMusicDeckFn original_play_music_deck;
struct CornerMotion { uintptr_t actor; __m128 offset; bool valid{}; };
thread_local CornerMotion* corner_motion{};
struct AirFrame { uintptr_t actor, context; __m128 offset; float weight; bool applied{}; };
thread_local AirFrame* air_frame{};

uintptr_t MainActor() {
    const auto table = *Guest<const uintptr_t*>(0x44c098);
    return table ? *reinterpret_cast<const uintptr_t*>(table + 0x18) : 0;
}

uintptr_t ActorForHandle(u32 handle) {
    const auto table = *Guest<const uintptr_t*>(0x44c098);
    const auto slot = (handle >> 23) * 0x18;
    if ((handle & 7) || !table || *reinterpret_cast<const u32*>(table + 8 + slot) != handle) return 0;
    return *reinterpret_cast<const uintptr_t*>(table + 0x18 + slot);
}

void PS4_SYSV_ABI BindSoundDefinition(u8* sound, const u8* owner, const u8* bank) {
    original_bind_sound_definition(sound, owner, bank);
    // The turn event queues a one-shot. These banks mark it repeatable (#153).
    // 053H is shared by HDS350 and HDS375. Bank IDs are stored little-endian.
    if ((sound[0x3d] & 1) && bank &&
        (!std::memcmp(bank + 0xc, "009O", 4) || !std::memcmp(bank + 0xc, "053H", 4)) &&
        !std::memcmp(sound + 4, "SND_PUSHBLOCK_Rotate", sizeof("SND_PUSHBLOCK_Rotate"))) {
        sound[0x3d] &= 0xfe;
    }
}

// Emitter entries: +0x10 Scream handle, +0x18 sound definition (cleared to request a stop), def +0x3d bit 0 repeat.
// Stops the voices of entries whose stop was requested (cleared definition) or, when `repeating`, that would restart.
void StopEmitterVoices(uintptr_t emitter, u32 mode, bool repeating) {
    const auto stop = Guest<u32(PS4_SYSV_ABI*)(u32, u32)>(0x245dc0);
    for (auto node = *reinterpret_cast<uintptr_t*>(emitter + 0x98); node != emitter + 0x98;
         node = *reinterpret_cast<uintptr_t*>(node)) {
        auto& handle = *reinterpret_cast<u32*>(node + 0x10);
        const auto sound = *reinterpret_cast<const u8* const*>(node + 0x18);
        if (handle && (!sound || (repeating && (sound[0x3d] & 1)))) stop(std::exchange(handle, 0), mode);
    }
}

// 011D8230 returns at once while 0117A4E0 reports the emitter's part inactive, so a music change that the script
// makes in that window (010128A0 clears the old repeat entry) never stops the old voice (#154, #161).
void PS4_SYSV_ABI UpdateSoundEmitter(uintptr_t emitter) {
    if (!Guest<bool(PS4_SYSV_ABI*)(uintptr_t)>(0x17a4e0)(emitter)) StopEmitterVoices(emitter, 0, false);
    original_update_sound_emitter(emitter);
}

// 011DBFF0 destroys the emitter through 011D7620, which frees the entries without stopping them. A repeat voice
// left there has no owner left to stop it.
void PS4_SYSV_ABI DestroySoundEmitter(uintptr_t manager, uintptr_t emitter) {
    StopEmitterVoices(emitter, 1, true);
    original_destroy_sound_emitter(manager, emitter);
}

// The sound job (011D9720, which nothing waits for) zeroes the voice count at emitter+0x11D and counts again while it
// holds the Scream lock. The music manager reads it unlocked: a zero read there marks a playing deck as empty, no
// later stop reaches its loop, and the next song plays over it (the likely cause of #201). The lock is recursive.
struct ScreamLock {
    ScreamLock() { Guest<void(PS4_SYSV_ABI*)()>(0x26b4f0)(); }
    ~ScreamLock() { Guest<void(PS4_SYSV_ABI*)()>(0x26b500)(); }
};

// Unloading a WAD locks its sound bank while the copy in another loaded WAD takes over, and no voice of it can start
// (01248680 returns 0). A loop queued then stays in the emitter to try again, but 011D8230 does not count it. The deck
// would be emptied and the loop would start later with nothing left to stop it. Count what is still queued.
void CountQueuedMusic(uintptr_t deck) {
    const auto emitter = *reinterpret_cast<const uintptr_t*>(deck + 8);
    auto& voices = *reinterpret_cast<s8*>(emitter + 0x11d);
    for (auto node = *reinterpret_cast<const uintptr_t*>(emitter + 0x98); voices <= 0 && node != emitter + 0x98;
         node = *reinterpret_cast<const uintptr_t*>(node)) {
        if (*reinterpret_cast<const uintptr_t*>(node + 0x18)) voices = 1;
    }
}

void PS4_SYSV_ABI UpdateMusicDeck(float elapsed, uintptr_t deck) {
    const ScreamLock lock;
    CountQueuedMusic(deck);
    original_update_music_deck(elapsed, deck);
}

void PS4_SYSV_ABI PlayMusicDeck(float fade, uintptr_t deck, const char* name) {
    const ScreamLock lock;
    CountQueuedMusic(deck);
    original_play_music_deck(fade, deck, name);
}

void PS4_SYSV_ABI StopMusic(float fade, uintptr_t manager) {
    const ScreamLock lock;
    original_stop_music(fade, manager);
}

// The forge approach replaces the active WAD list. Returning to the dock bypasses LoadHds125,
// even when the checkpoint has retained Hds125's entity state (#119).
void PS4_SYSV_ABI EnterHadesRopeZone(const u8* sensor, uintptr_t actor, int event) {
    original_entry_sensor(sensor, actor, event);
    if (event != 2 || !actor || actor != *Guest<const uintptr_t*>(0x40d110) || *Guest<const u32*>(0x44cbb0) != 5)
        return;

    const auto id = *reinterpret_cast<const u16*>(sensor + 0x52);
    // Hds100's rope tutorial, drop prompt and three encounters share the entry sensor class.
    if (id != 429 && id != 431 && (id < 505 || id > 507)) return;
    const auto* area = *reinterpret_cast<const u8* const*>(sensor + 0x78);
    const auto* wad = *reinterpret_cast<const u8* const*>(area + 0xe8);
    if (!wad || std::strcmp(*reinterpret_cast<const char* const*>(wad + 0x50) + 0x48, "WAD_Hds100")) return;

    // Global variable 2 in Hds100's script context is SecondVisit, also the guard on LoadHds125.
    const auto globals = *reinterpret_cast<const s32*>(area + 0x10);
    const auto visit = Guest<const s16*>(0x40d2d0)[globals + 2];
    if (visit < 0 || Guest<const u32*>(0x40d910)[visit * 10]) return;

    constexpr u32 requested = 1, visible = 2, ready = 0x80000;
    auto* row = Guest<u8*>(0x4551f0);
    for (s32 i = 0, count = *Guest<const s32*>(0x4551c0); i < count; ++i, row += 0x48) {
        const auto* name = reinterpret_cast<const char*>(row + 0x30);
        if (std::strcmp(name, "Hds125")) continue;
        auto& flags = *reinterpret_cast<u32*>(row + 0x14);
        if ((flags & (requested | visible | ready)) == (requested | visible | ready)) return;
        // Change just this entry. The native scheduler handles dependencies and the saved entity state.
        flags |= requested | visible;
        Guest<void(PS4_SYSV_ABI*)(u8*)>(0x103960)(row);
        if (flags & ready) {
            const auto* slot = Guest<const u8*(PS4_SYSV_ABI*)(const u8*)>(0x102f30)(row);
            if (slot) Guest<void(PS4_SYSV_ABI*)(const void*)>(0x100d90)(*reinterpret_cast<const void* const*>(slot + 0xe8));
        } else {
            Guest<void(PS4_SYSV_ABI*)(int, const char* const*)>(0x102f80)(1, &name);
        }
        return;
    }
}
__m128 ActorCenterOffset(uintptr_t actor) {
    const auto offset = _mm_loadu_ps(reinterpret_cast<const float*>(actor + 0x180));
    return _mm_add_ps(_mm_add_ps(
        _mm_mul_ps(_mm_shuffle_ps(offset, offset, 0), _mm_loadu_ps(reinterpret_cast<const float*>(actor + 0x70))),
        _mm_mul_ps(_mm_shuffle_ps(offset, offset, 0x55), _mm_loadu_ps(reinterpret_cast<const float*>(actor + 0x80)))),
        _mm_mul_ps(_mm_shuffle_ps(offset, offset, 0xaa), _mm_loadu_ps(reinterpret_cast<const float*>(actor + 0x90))));
}
float Dot3(__m128 a, __m128 b) {
    const auto p = _mm_mul_ps(a, b);
    return _mm_cvtss_f32(_mm_add_ss(_mm_add_ss(p, _mm_shuffle_ps(p, p, 0x55)), _mm_shuffle_ps(p, p, 0xaa)));
}
u32 ContactFlags(uintptr_t surface) {
    if (!surface) return 0;
    const auto* p = reinterpret_cast<const u8*>(surface + *Guest<const u32*>(0x420500));
    return u32(p[0]) << 24 | u32(p[1]) << 16 | u32(p[2]) << 8 | p[3];
}

// 010970F0: blade air motion. At higher rates the pivot displacement repeats every frame; ProbeMotionPhysics
// keeps its 59.94 Hz share.
__m128 PS4_SYSV_ABI ResolveBladeAirMotion(uintptr_t actor, uintptr_t context) {
    const auto animation = *reinterpret_cast<const uintptr_t*>(actor + 0x508);
    const float delta = *reinterpret_cast<const float*>(context + 0x148);
    const float weight = 1.f - delta * 59.94f;
    const bool correct = actor == MainActor() && (*reinterpret_cast<const u32*>(actor + 0x1c0) & 4) &&
        !(*reinterpret_cast<const u32*>(actor + 0xb0c) & 0x2000) && animation &&
        *reinterpret_cast<const u16*>(animation + 0x164) == 0x3c && delta > 0 && weight > 0.0001f &&
        *reinterpret_cast<const float*>(actor + 0x18c) == 0;
    AirFrame frame{actor, context, correct ? ActorCenterOffset(actor) : _mm_setzero_ps(), weight};
    const auto previous = air_frame;
    air_frame = correct ? &frame : nullptr;
    const auto result = original_air_motion(actor, context);
    air_frame = previous;
    return result;
}
// 0109FD20
__m128 PS4_SYSV_ABI ProbeMotionPhysics(uintptr_t actor, uintptr_t context) {
    if (air_frame && air_frame->actor == actor && air_frame->context == context && !air_frame->applied) {
        air_frame->applied = true;
        alignas(16) float direction[4];
        _mm_store_ps(direction, _mm_loadu_ps(reinterpret_cast<const float*>(actor + 0x90)));
        const float length = std::hypot(direction[0], direction[2]);
        if (std::isfinite(length) && length > 0.0001f) {
            // Air control is horizontal; yaw convergence must not retain the wall's pitch.
            const float x = direction[0] / length, z = direction[2] / length;
            _mm_storeu_ps(reinterpret_cast<float*>(actor + 0x70), _mm_setr_ps(z, 0, -x, 0));
            _mm_storeu_ps(reinterpret_cast<float*>(actor + 0x80), _mm_setr_ps(0, 1, 0, 0));
            _mm_storeu_ps(reinterpret_cast<float*>(actor + 0x90), _mm_setr_ps(x, 0, z, 0));
            const auto offset = ActorCenterOffset(actor);
            // Retain the 59.94 Hz pivot motion instead of repeating its full displacement every frame.
            const auto correction = _mm_mul_ps(_mm_sub_ps(air_frame->offset, offset), _mm_set1_ps(air_frame->weight));
            _mm_storeu_ps(reinterpret_cast<float*>(actor + 0xa0), _mm_add_ps(
                _mm_loadu_ps(reinterpret_cast<const float*>(actor + 0xa0)), correction));
        }
    }
    return original_motion_physics(actor, context);
}

using ResampleCut = void(PS4_SYSV_ABI*)(uintptr_t, u32);
ResampleCut original_resample_cut;
// 0114F890 (only from 011538D0, with a cut channel) resamples a cutscene pose (camera, actors, shadow casters) whose
// cut channel ctl+0xF0[ctl+0x12C] is fractional, i.e. inside the 30 Hz key span holding a camera cut: half a key
// before or 1.5 keys after it. Its test is channel - floor(channel of the last evaluation) (ctl+0x128, set by
// 01150C60), and the resample overwrites the channel. When another frame follows a resample past the cut in the same
// span (above 60 FPS, or slowed animation), it sees 0.8 - 1 < 0, skips the resample and shows the interpolation
// between the two shots (camera halfway, shadow missing). Keep this frame's own channel value.
void PS4_SYSV_ABI ResampleCameraCut(uintptr_t controller, u32 mode) {
    float* channel = *reinterpret_cast<float* const*>(controller + 0xf0) + *reinterpret_cast<const s32*>(controller + 0x12c);
    const float value = *channel;
    original_resample_cut(controller, mode);
    *channel = value;
}

using PrepareActorMotion = void(PS4_SYSV_ABI*)(uintptr_t, u32, uintptr_t);
using RebaseActor = void(PS4_SYSV_ABI*)(uintptr_t, const __m128*);
PrepareActorMotion original_prepare_actor_motion;
RebaseActor original_rebase_actor;
struct GrappleRelease { uintptr_t object; bool hanging, blending; };
struct GrappleMotionStep { uintptr_t actor; float share; };
thread_local GrappleRelease grapple_release{};
thread_local GrappleMotionStep* grapple_motion_step{};

// 010800F0 sees the change from grapple motion to collision-only motion before the actor becomes airborne.
void PS4_SYSV_ABI PrepareGrappleRelease(uintptr_t actor, u32 mode, uintptr_t context) {
    if (actor != MainActor()) {
        original_prepare_actor_motion(actor, mode, context);
        return;
    }
    const auto object = *reinterpret_cast<const uintptr_t*>(actor + 8);
    const auto state = *reinterpret_cast<const u16*>(actor + 0x1c0);
    const auto motion = *reinterpret_cast<const u32*>(context + 0x16c);
    const float blend = *reinterpret_cast<const float*>(actor + 0x1a8);
    const bool releasing = object && grapple_release.object == object && motion == 1 &&
        ((state == 0x4000 && grapple_release.hanging && blend < 1.f) ||
         ((state == 0x4000 || state == 8) && grapple_release.blending));
    // Apply once more when the blend ends. The object can still hold the last blended pose.
    grapple_release = {object, state == 0x4000 && motion == 0x17, releasing && blend < 1.f};
    const float share = *reinterpret_cast<const float*>(context + 0x148) * GameFrameRate(60);
    GrappleMotionStep step{actor, share};
    const auto previous = grapple_motion_step;
    grapple_motion_step = releasing && share > 0.f && share < 1.f ? &step : nullptr;
    original_prepare_actor_motion(actor, mode, context);
    grapple_motion_step = previous;
}

// 010E8C99 feeds the actor's own visual origin back into physics. Keep its 59.94 Hz displacement share.
void PS4_SYSV_ABI RebaseGrappleRelease(uintptr_t actor, const __m128* pose) {
    const auto* step = grapple_motion_step;
    if (step && actor == step->actor && Caller(__builtin_return_address(0)) == 0x010e8c9c) {
        const auto object = *reinterpret_cast<const uintptr_t*>(actor + 8);
        if (object && *reinterpret_cast<const s16*>(object + 0x80) == -1 &&
            !*reinterpret_cast<const uintptr_t*>(object + 0x28)) {
            const auto position = _mm_load_ps(reinterpret_cast<const float*>(actor + 0xa0));
            const auto delta = _mm_mul_ps(_mm_sub_ps(pose[3], position), _mm_set1_ps(step->share));
            const __m128 adjusted[]{pose[0], pose[1], pose[2], _mm_blend_ps(_mm_add_ps(position, delta), pose[3], 8)};
            original_rebase_actor(actor, adjusted);
            return;
        }
    }
    original_rebase_actor(actor, pose);
}

// 010597A0: hang contact. During a ledge corner (ResolveLedgeMotion) a rejected hang retries pushed off the wall.
u64 PS4_SYSV_ABI HangContact(__m128 start, __m128 second, u64 a, u64 b, u64 c, u64 d, u64 e, u64 f) {
    const auto caller = Caller(__builtin_return_address(0));
    auto result = original_hang_query(start, second, a, b, c, d, e, f);
    if (caller == 0x1098cc1 && result == 8 && (d & 0x30) && corner_motion && corner_motion->actor == a &&
        (*reinterpret_cast<const u32*>(a + 0x1c0) & 0x14) == 4 && *reinterpret_cast<const float*>(a + 0x124) < 0) {
        CollisionHit wall;
        std::memcpy(&wall, Guest<const void*>(0x466330), sizeof(wall));
        const auto normal = _mm_loadu_ps(reinterpret_cast<const float*>(a + 0x310));
        const auto position = _mm_loadu_ps(reinterpret_cast<const float*>(b));
        const float radius = *reinterpret_cast<const float*>(a + 0x178) * 0.5f;
        const float distance = Dot3(_mm_sub_ps(position, wall.point), normal);
        const auto bits = *reinterpret_cast<const u32*>(c) & *reinterpret_cast<const u32*>(c + 4) & 31;
        bool supported = (bits & (bits - 1)) && wall.node &&
            wall.surface == *reinterpret_cast<const uintptr_t*>(a + 0x330) &&
            Dot3(wall.normal, normal) > 0.995f && Dot3(normal, normal) > 0.995f && Dot3(normal, normal) < 1.005f &&
            std::abs(Dot3(normal, _mm_loadu_ps(reinterpret_cast<const float*>(a + 0x80)))) < 0.1f;
        const auto* contacts = *reinterpret_cast<const CollisionHit* const*>(c + 8);
        for (u32 i = 0; supported && i < 5; ++i) {
            if (!(bits & (1u << i))) continue;
            supported = contacts[i].node &&
                *reinterpret_cast<const uintptr_t*>(contacts[i].node + 0x28) == *reinterpret_cast<const uintptr_t*>(wall.node + 0x28) &&
                (ContactFlags(contacts[i].surface) & 1) &&
                Dot3(contacts[i].normal, _mm_loadu_ps(reinterpret_cast<const float*>(a + 0x80))) > 0.85f;
        }
        if (supported && distance >= 0 && distance < radius) {
            // The mode dispatcher discards this local proposal on failure; publish the offset after it returns.
            const auto offset = _mm_mul_ps(normal, _mm_set1_ps(radius - distance));
            const auto retry = original_ray_query(position, _mm_add_ps(position, offset), a, b, c, d, e, f);
            std::memcpy(Guest<void*>(0x466330), &wall, sizeof(wall));
            if (!retry) { corner_motion->offset = offset; corner_motion->valid = true; }
        }
    }
    return result;
}
// 0112BCE0, SCR_ChargedPress per-frame update (MOV_PushKick). Its rate controller omits clip length, so a hitch
// followed by a shorter frame spikes the animation rate (up to 7x at 480 FPS); and FUN_010E37A0 checks animation end
// before this runs on the next frame, exiting the move with X held whenever a long frame crosses the end (#116). Track
// charge directly in clip time and cap the rate so one max-capped frame (4/59.94 s) cannot reach clip end before latch.
void PS4_SYSV_ABI ChargedPressUpdate(uintptr_t script) {
    original_charged_press(script);
    const auto state = *reinterpret_cast<const uintptr_t*>(script + 0xd8);
    if (!state) return;
    const auto flags = *reinterpret_cast<const u32*>(state);
    if (*reinterpret_cast<const u16*>(script + 0x4a) != 0) {
        // Post-latch release halts the script without setting move+0xc4 |= 2, relying solely on anim->rate = 1.0
        // reaching clip end. Mirror pre-latch release so br[1] exits MOV_PushKick even if rate restore is skipped (#147).
        if (flags & 4) {
            if (const auto move = *reinterpret_cast<const uintptr_t*>(script + 0xb8))
                *reinterpret_cast<u32*>(move + 0xc4) |= 2;
        }
        return;
    }
    if (flags & 4) return;
    const auto config = *reinterpret_cast<const uintptr_t*>(state + 0x20);
    if (!config || (*reinterpret_cast<const u16*>(config) & 3) != 3) return;
    const float rate = *reinterpret_cast<const float*>(state + 0x14);
    const float dt = *Guest<const float*>(0x3cdca0);
    if (!(rate > 0.f) || !(dt > 0.f)) return;

    const auto actor = ActorForHandle(*reinterpret_cast<const u32*>(script + 0xb0));
    if (!actor) return;

    const auto anim_comp = (*reinterpret_cast<uintptr_t(PS4_SYSV_ABI* const*)(uintptr_t)>(
        *reinterpret_cast<const uintptr_t*>(actor) + 0x70))(actor);
    const auto anim = anim_comp ? *reinterpret_cast<const uintptr_t*>(anim_comp + 0xe0) : 0;
    const auto clip = anim ? *reinterpret_cast<const uintptr_t*>(anim + 0x40) : 0;
    const auto holder = anim ? *reinterpret_cast<const uintptr_t*>(anim + 0x58) : 0;
    const auto owner = holder ? *reinterpret_cast<const uintptr_t*>(holder + 0x28) : 0;
    const float anim_len = clip ? *reinterpret_cast<const float*>(clip + 0x14) : 0.f;
    if (!owner || !(anim_len > 0.f)) return;

    const float delta = Guest<float(PS4_SYSV_ABI*)(uintptr_t, int)>(0x17b6d0)(
        owner, *reinterpret_cast<const s16*>(owner + 0x4a));
    const float anim_dt = *reinterpret_cast<const float*>(owner + 0x4c) * delta;
    if (!(anim_dt > 0.f)) return;

    const float anim_t = *reinterpret_cast<const float*>(anim + 0x18);
    const float ratio = *reinterpret_cast<const float*>(state + 0x0c);
    const float desired = std::max(0.f, (ratio * anim_len - anim_t) / anim_dt);
    const float dt_cap = std::max(anim_dt, (4.f / GameFrameRate(60)) * (anim_dt / dt));
    const float safe = std::max(0.f, (anim_len * 0.999f - anim_t) / (anim_dt + dt_cap));
    const float adjusted = std::min(desired, safe);
    *reinterpret_cast<float*>(state + 0x14) = adjusted;
    Guest<void(PS4_SYSV_ABI*)(float, uintptr_t, uintptr_t)>(0x12b1f0)(adjusted, state, actor);
}
// 0109AC00
u64 PS4_SYSV_ABI ResolveLedgeMotion(uintptr_t actor, u32 mode, u32 flags, uintptr_t context, __m128* position) {
    if (Caller(__builtin_return_address(0)) != 0x109d038 || mode != 5 || !position || actor != MainActor())
        return original_mode_query(actor, mode, flags, context, position);
    CornerMotion motion{actor, _mm_setzero_ps()};
    const auto previous = corner_motion;
    corner_motion = &motion;
    const auto result = original_mode_query(actor, mode, flags, context, position);
    corner_motion = previous;
    if (!result && motion.valid)
        _mm_storeu_ps(reinterpret_cast<float*>(position),
                      _mm_add_ps(_mm_loadu_ps(reinterpret_cast<const float*>(position)), motion.offset));
    return result;
}
// 01156D10: ledge support ray. This call site already accepted both lower wall contacts; bridge only a small,
// continuous seam.
u32 PS4_SYSV_ABI QueryLedgeSupport(__m128 start, __m128 end, u64 a, u64 b, u64 c, u64 d, u64 e, u64 f) {
    auto result = original_ray_query(start, end, a, b, c, d, e, f);
    if (result || Caller(__builtin_return_address(0)) != 0x105bfa7) return result;
    auto actor = MainActor();
    if (!actor || *Guest<const uintptr_t*>(0x466300) != *reinterpret_cast<const uintptr_t*>(actor + 8) ||
        !(*reinterpret_cast<const u32*>(actor + 0x1c0) & 0x10) || !(*reinterpret_cast<const u32*>(actor + 0x1c4) & 0x200))
        return result;
    const float span = *reinterpret_cast<const float*>(actor + 0x170) / 60.f;
    const auto offset = _mm_mul_ps(_mm_loadu_ps(reinterpret_cast<const float*>(actor + 0x70)), _mm_set1_ps(span));
    CollisionHit original, first, second;
    std::memcpy(&original, Guest<const void*>(0x466330), sizeof(original));
    const u32 left = original_ray_query(_mm_add_ps(start, offset), _mm_add_ps(end, offset), a, b, c, d, e, f);
    std::memcpy(&first, Guest<const void*>(0x466330), sizeof(first));
    const u32 right = original_ray_query(_mm_sub_ps(start, offset), _mm_sub_ps(end, offset), a, b, c, d, e, f);
    std::memcpy(&second, Guest<const void*>(0x466330), sizeof(second));
    const auto wall_normal = _mm_loadu_ps(reinterpret_cast<const float*>(actor + 0x310));
    const auto residual = _mm_sub_ps(_mm_sub_ps(first.point, second.point), _mm_add_ps(offset, offset));
    const bool bridge = left && right && first.node && second.node &&
        *reinterpret_cast<const uintptr_t*>(first.node + 0x28) == *reinterpret_cast<const uintptr_t*>(second.node + 0x28) &&
        (ContactFlags(first.surface) & 0x80218) && (ContactFlags(second.surface) & 0x80218) &&
        Dot3(first.normal, wall_normal) > 0.995f && Dot3(second.normal, wall_normal) > 0.995f &&
        Dot3(first.normal, second.normal) > 0.995f && Dot3(residual, residual) <= 4.f * span * span;
    if (bridge) {
        first.point = _mm_mul_ps(_mm_add_ps(first.point, second.point), _mm_set1_ps(0.5f));
        first.normal = _mm_add_ps(first.normal, second.normal);
        first.normal = _mm_div_ps(first.normal, _mm_sqrt_ps(_mm_set1_ps(Dot3(first.normal, first.normal))));
        first.distance = (first.distance + second.distance) * 0.5f;
        std::memcpy(Guest<void*>(0x466330), &first, sizeof(first));
        return left;
    }
    std::memcpy(Guest<void*>(0x466330), &original, sizeof(original));
    return result;
}
void GuardPushKickStall(uintptr_t actor, uintptr_t move, u32 hash, uintptr_t controller) {
    static uintptr_t tracked_move{};
    static u32 tracked_hash{};
    static float last_t = -1.f, stalled = 0.f;
    constexpr u32 kPushKick = 0x74698b11u, kPushKickExit = 0x35710e92u;
    const auto reset = [&] { tracked_move = 0; tracked_hash = 0; last_t = -1.f; stalled = 0.f; };

    if (hash != kPushKick && hash != kPushKickExit) return reset();

    const auto anim = controller ? *reinterpret_cast<const uintptr_t*>(controller + 0xe0) : 0;
    const auto clip = anim ? *reinterpret_cast<const uintptr_t*>(anim + 0x40) : 0;
    if (!clip) return reset();

    if (hash == kPushKick) {
        const auto ctrl = (*reinterpret_cast<const u8*>(actor + 0x1c7) & 0x10)
            ? *reinterpret_cast<const uintptr_t*>(actor + 0x238) : 0;
        const auto inner = ctrl ? *reinterpret_cast<const uintptr_t*>(ctrl + 0x10) : 0;
        const auto pad = inner ? *reinterpret_cast<const uintptr_t*>(inner + 8) : 0;
        if (!pad || (*reinterpret_cast<const u32*>(pad + 0x94) & 0x40u)) return reset();
    }

    const float anim_t = *reinterpret_cast<const float*>(anim + 0x18);
    const float anim_len = *reinterpret_cast<const float*>(clip + 0x14);
    if (move != tracked_move || hash != tracked_hash || (std::abs(anim_t - last_t) > 1e-4f && anim_t < anim_len)) {
        tracked_move = move;
        tracked_hash = hash;
        last_t = anim_t;
        stalled = 0.f;
        return;
    }

    stalled += std::clamp(*Guest<const float*>(0x3cdca0), 0.f, 0.1f);
    if (stalled < 0.25f) return;

    // Unstick MOV_PushKick / MOV_PushKickExit if clip progress stalls after X release (#147).
    *reinterpret_cast<u32*>(actor + 0x1c0) &= ~0x2000u;
    *reinterpret_cast<u32*>(anim + 0x38) &= ~0x90u;
    *reinterpret_cast<float*>(anim + 0x20) = 1.f;
    if (hash == kPushKick) *reinterpret_cast<u32*>(move + 0xc4) |= 2u;
    else *reinterpret_cast<u8*>(move + 0xc2) &= ~0x40u;
    stalled = 0.f;
}

void GuardCrankStall(uintptr_t actor, u32 hash, uintptr_t controller) {
    static uintptr_t recent_crank_actor{}, tracked_actor{}, tracked_crank{};
    static float furthest{}, stalled{};
    const auto reset = [&] { tracked_actor = tracked_crank = 0; furthest = stalled = 0.f; };
    if (!controller) {
        recent_crank_actor = 0;
        return reset();
    }

    auto& index = *reinterpret_cast<u16*>(controller + 0x164);
    auto& pending = *reinterpret_cast<u16*>(controller + 0x166);
    auto& threshold = *reinterpret_cast<float*>(controller + 0xd4);
    auto& flags = *reinterpret_cast<u32*>(actor + 0x4a8);
    auto& motion = *reinterpret_cast<u32*>(actor + 0x1c0);
    const u32 interaction = *reinterpret_cast<const u32*>(actor + 0x20c) & 0xff;
    const auto crank = *reinterpret_cast<const uintptr_t*>(actor + 0x1f8);
    constexpr u16 kKickStart = 0xbb, kKickReady = 0xbc, kKick = 0xbd, kNoIndex = 0xffff;
    constexpr u32 kCrankEnd = 0x400, kSyncMotion = 0x2000, kInteractHeld = 0x100;
    const bool attached = interaction == 2 && crank && (*reinterpret_cast<const u8*>(actor + 0x1c4) & 2);
    const bool waiting = attached && (flags & kCrankEnd) && index != kKickReady;
    const bool lost_sync = (attached || (interaction == 0 && actor == recent_crank_actor)) && (motion & kSyncMotion) &&
                           !(*reinterpret_cast<const u32*>(actor + 0x4fc) & kInteractHeld) &&
                           !ActorForHandle(*reinterpret_cast<const u32*>(actor + 0x240));
    recent_crank_actor = (attached || lost_sync) ? actor : 0;
    const bool queued = (interaction == 0 || interaction == 2) && index == kKick && threshold >= 1.f &&
                        pending != kNoIndex && pending != index;
    if (!waiting && !lost_sync && !queued) return reset();

    constexpr u32 crank_moves[]{0xacc19255, 0x51546bac, 0xa1885ad7, 0xa1887271, 0x4ebfed1c, 0x4f4c5b5d, 0x4f4c73fb};
    const bool crank_move = std::ranges::find(crank_moves, hash) != std::ranges::end(crank_moves);
    const bool stale_queue = queued && crank_move;
    if (!waiting && !stale_queue && !lost_sync) return reset();

    if (actor != tracked_actor || crank != tracked_crank) {
        tracked_actor = actor;
        tracked_crank = crank;
        furthest = stalled = 0.f;
    }
    const auto anim = *reinterpret_cast<const uintptr_t*>(controller + 0xe0);
    if (!lost_sync && !crank_move && anim && !(*reinterpret_cast<const u8*>(anim + 0x38) & 1)) {
        const float time = *reinterpret_cast<const float*>(anim + 0x18);
        if (time > furthest + 1e-4f) {
            furthest = time;
            stalled = 0.f;
            return;
        }
    }
    stalled += std::clamp(*Guest<const float*>(0x3cdca0), 0.f, 0.1f);
    if (stalled < 0.25f) return;

    // 012B13E0 skips the normal motion update even when its sync actor no longer resolves.
    if (lost_sync) motion &= ~kSyncMotion;
    // A rejected 0xbb kick can leave the crank loop playing while 01094FB0 waits for 0xbc. The remapped 0xbd kick
    // can also leave a 1.0 gate in front of stand. Drop the stale selection and let the game detach normally (#156).
    if (waiting || stale_queue) {
        if (waiting) flags &= ~kCrankEnd;
        if (pending == kKickStart || pending == kKick) pending = kNoIndex;
        *reinterpret_cast<uintptr_t*>(controller + 0xc8) = 0;
        threshold = 0.f;
        *reinterpret_cast<u16*>(controller + 0x162) = index = kNoIndex;
    }
    reset();
}
} // namespace

void GuardPlayerStalls() {
    const bool gameplay = *Guest<const u32*>(0x44cbb0) == 5 && *Guest<const u32*>(0x420550) == 0;
    const auto actor = gameplay ? MainActor() : 0;
    const auto mc = actor ? *reinterpret_cast<const uintptr_t*>(actor + 0x250) : 0;
    const auto move = mc ? *reinterpret_cast<const uintptr_t*>(mc + 0xd8) : 0;
    const auto md = move ? *reinterpret_cast<const uintptr_t*>(move + 0xa8) : 0;
    const u32 hash = md ? *reinterpret_cast<const u32*>(md + 0xc) : 0;
    const auto controller = actor ? *reinterpret_cast<const uintptr_t*>(actor + 0x508) : 0;
    GuardPushKickStall(actor, move, hash, controller);
    GuardCrankStall(actor, hash, controller);
}

void AddGameplayHooks(Detours& detours, const Config& config) {
    constexpr u8 ray[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54,
                       0x53, 0x48, 0x81, 0xec, 0xb8, 0x00, 0x00, 0x00};
    constexpr u8 hang[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54,
                        0x53, 0x48, 0x81, 0xec, 0x38, 0x03, 0x00, 0x00};
    constexpr u8 mode[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54,
                        0x53, 0x48, 0x83, 0xec, 0x78};
    constexpr u8 physics[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x56, 0x53, 0x48, 0x83, 0xec, 0x10, 0x49, 0x89, 0xf6, 0x48, 0x89, 0xfb};
    constexpr u8 air[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x40};
    original_ray_query = reinterpret_cast<RayQuery>(PrepareTrampoline(0x156d10, ray));
    original_hang_query = reinterpret_cast<ContactQuery>(PrepareTrampoline(0x597a0, hang));
    original_mode_query = reinterpret_cast<ModeQuery>(PrepareTrampoline(0x9ac00, mode));
    original_motion_physics = reinterpret_cast<MotionPhysics>(PrepareTrampoline(0x9fd20, physics));
    original_air_motion = reinterpret_cast<MotionPhysics>(PrepareTrampoline(0x970f0, air));
    constexpr u8 entry_sensor[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x53, 0x48, 0x83, 0xec, 0x18, 0x48, 0x89, 0xfb};
    constexpr u8 charged_press[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54,
                                 0x53, 0x48, 0x83, 0xec, 0x38};
    original_entry_sensor = reinterpret_cast<EntrySensor>(PrepareTrampoline(0x11180, entry_sensor));
    original_charged_press = reinterpret_cast<ChargedPressFn>(PrepareTrampoline(0x12bce0, charged_press));
    constexpr u8 resample_cut[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x10};
    original_resample_cut = reinterpret_cast<ResampleCut>(PrepareTrampoline(0x14f890, resample_cut));
    constexpr u8 bind_sound[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x53, 0x50, 0x49, 0x89, 0xd7, 0x49, 0x89, 0xf6};
    original_bind_sound_definition = reinterpret_cast<BindSoundDefinitionFn>(PrepareTrampoline(0x1db8d0, bind_sound));
    constexpr u8 update_emitter[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54,
                                  0x53, 0x48, 0x81, 0xe4, 0xe0, 0xff, 0xff, 0xff};
    constexpr u8 destroy_emitter[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x56, 0x53, 0x48, 0x89, 0xf3, 0x49, 0x89, 0xfe,
                                   0x48, 0x89, 0xdf};
    original_update_sound_emitter = reinterpret_cast<SoundEmitterFn>(PrepareTrampoline(0x1d8230, update_emitter));
    original_destroy_sound_emitter =
        reinterpret_cast<DestroySoundEmitterFn>(PrepareTrampoline(0x1dbff0, destroy_emitter));
    constexpr u8 music_deck[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x53, 0x48, 0x81, 0xe4, 0xe0, 0xff, 0xff, 0xff};
    original_update_music_deck = reinterpret_cast<UpdateMusicDeckFn>(PrepareTrampoline(0xc8ac0, music_deck));
    original_play_music_deck = reinterpret_cast<PlayMusicDeckFn>(PrepareTrampoline(0xc90f0, update_emitter));
    original_stop_music = reinterpret_cast<UpdateMusicDeckFn>(PrepareTrampoline(0xca220, music_deck));
    detours.insert(detours.end(), {
        {0x156d10, reinterpret_cast<const void*>(QueryLedgeSupport)},
        {0x597a0, reinterpret_cast<const void*>(HangContact)},
        {0x9ac00, reinterpret_cast<const void*>(ResolveLedgeMotion)},
        {0x9fd20, reinterpret_cast<const void*>(ProbeMotionPhysics)},
        {0x970f0, reinterpret_cast<const void*>(ResolveBladeAirMotion)},
        {0x11180, reinterpret_cast<const void*>(EnterHadesRopeZone)},
        {0x12bce0, reinterpret_cast<const void*>(ChargedPressUpdate)},
        {0x14f890, reinterpret_cast<const void*>(ResampleCameraCut)},
        {0x1db8d0, reinterpret_cast<const void*>(BindSoundDefinition)},
        {0x1d8230, reinterpret_cast<const void*>(UpdateSoundEmitter)},
        {0x1dbff0, reinterpret_cast<const void*>(DestroySoundEmitter)},
        {0xc8ac0, reinterpret_cast<const void*>(UpdateMusicDeck)},
        {0xc90f0, reinterpret_cast<const void*>(PlayMusicDeck)},
        {0xca220, reinterpret_cast<const void*>(StopMusic)},
    });
    if (config.fps > 60) {
        constexpr u8 prepare_motion[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54,
                                      0x53, 0x48, 0x81, 0xec, 0x88, 0x00, 0x00, 0x00};
        constexpr u8 rebase_actor[]{0xc5, 0xf8, 0x28, 0x46, 0x30, 0xc5, 0xf8, 0x5c, 0x87, 0xa0, 0x00, 0x00, 0x00,
                                   0xc5, 0xf8, 0x58, 0x8f, 0xe0, 0x02, 0x00, 0x00};
        original_prepare_actor_motion = reinterpret_cast<PrepareActorMotion>(PrepareTrampoline(0x800f0, prepare_motion));
        original_rebase_actor = reinterpret_cast<RebaseActor>(PrepareTrampoline(0x5f920, rebase_actor));
        detours.emplace_back(0x800f0, reinterpret_cast<const void*>(PrepareGrappleRelease));
        detours.emplace_back(0x5f920, reinterpret_cast<const void*>(RebaseGrappleRelease));
    }
}
} // namespace Gow3::Hooks

void Gow3::PatchGameplayAssets(std::string_view path, u64 offset, std::span<u8> bytes) {
    constexpr u64 volume = 0x24aa238, mesh = 0x24aa378, end = 0x24aa4b8;
    if (path != "/app0/EXEC/WAD/PS4_LE/HDS600.WAD" || offset > volume || end - offset > bytes.size()) return;
    const auto at = [&](u64 position) { return bytes.data() + (position - offset); };
    if (std::memcmp(at(volume), "ENV_evtDieGrp", sizeof("ENV_evtDieGrp")) ||
        std::memcmp(at(mesh), "ENZ_evtDieGrp", sizeof("ENZ_evtDieGrp"))) return;

    // ExitSensor1 tracks a bone that dips below the room's floor during the dog's spawn animation (#130).
    // Extend the volume down to -35, including the bounding sphere and the matching big-endian zone mesh.
    struct Field { u64 position; float expected, replacement; bool big_endian = false; };
    constexpr Field fields[]{
        {0x24aa288, -24.f, -25.f}, {0x24aa290, 19.865171f, 20.337772f}, {0x24aa34c, -33.f, -35.f},
        {0x24aa404, -33.f, -35.f, true}, {0x24aa414, -33.f, -35.f, true},
        {0x24aa464, -33.f, -35.f, true}, {0x24aa474, -33.f, -35.f, true}, {0x24aa4b4, -24.f, -25.f, true},
    };
    const auto bits = [](float value, bool big_endian) {
        const auto word = std::bit_cast<u32>(value);
        return big_endian ? std::byteswap(word) : word;
    };
    for (const auto& field : fields) {
        const u32 expected = bits(field.expected, field.big_endian);
        if (std::memcmp(at(field.position), &expected, sizeof(expected))) return;
    }
    for (const auto& field : fields) {
        const u32 replacement = bits(field.replacement, field.big_endian);
        std::memcpy(at(field.position), &replacement, sizeof(replacement));
    }
}
