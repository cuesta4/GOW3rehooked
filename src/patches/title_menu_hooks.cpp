// SPDX-License-Identifier: GPL-2.0-or-later
#include "patches/hooks_internal.h"
#include "gpu/device.h"
#include "gpu/vk_gpu.h"
#include "input/controller.h"
#include "main/cleanup.h"
#include "main/host.h"
#include "main/discord_rpc.h"
#include "orbis/core/emulator_settings.h"
#include "orbis/core/memory.h"
#include "orbis/internals/audio/audioout.h"
#include "orbis/internals/save_data/dialog/savedatadialog.h"
#include "patches/extras.h"
#include "present/splash.h"
#include "present/window.h"
#include "ui/controls_ui.h"
#include "ui/game_language.h"
#include "ui/translation.h"
#include "ui/trophies_ui.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <format>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace Gow3::Hooks {
namespace {
// Title menu: entries added to the `mainShell` script of SHELL.WAD in memory (research/menu-inicial-script.md). The script is a state
// machine run by a bytecode VM. The title menu and Rehooked submenu reuse the ten-row UIVideosSubmenuAG list group.
namespace TitleMenu {
constexpr u32 kQuitTarget = 0xffffff00, kBackTarget = 0xfffffe00, kPageNextTarget = 0xfffffd00, kOpenTabTarget = 0xfffffc00, kSettingTarget = 0xfffe0000,
              kMoveTarget = 0xfffd0000, kFirstItemTarget = 0xfffffb00, kBeforeNewGameTarget = 0xfffffa00, kContinueTarget = 0xfffff900,
              kRefreshContinueTarget = 0xfffff800, kVibrationTarget = 0xfffff700, kRestartClosedTarget = 0xfffff600,
              kBackgroundMuteTarget = 0xfffff500, kOpenTrophiesTarget = 0xfffff400, kBackgroundPadTarget = 0xfffff300,
              kAfterTrophiesTarget = 0xfffff200;
constexpr u32 kVideosRow = 0x484, kCostumesCheck = 0x4b8, kVideoGallery = 0x73c;
constexpr u32 kMainShellSize = 0xc1e0, kRows = 10, kRowSize = 192, kLabelSize = 96;
constexpr u32 kResidentSize = 0x132fe, kBrightnessState = 0x193c;
constexpr u32 kTurnOnState = 0xe4, kMainState = 0xf8, kNewGameState = 0x114, kLoadState = 0x148, kTreasuresState = 0x1c8;
// Load: X requests the load; 0x14b comes with 1 when it starts and 0 when it ends (the body, from the jz on, runs only for 0);
// 0x149 when the loaded game starts.
constexpr u32 kLoadHandler = 0xe6b, kLoadClosedHandler = 0xe9a, kLoadClosedJump = 0xea8, kLoadClosedEnd = 0xece, kGameStartHandler = 0xecf;
constexpr u32 kMainItemSize = 0x34, kRehookedState = kMainShellSize - 4,
              kQuitState = kRehookedState + kMainItemSize, kContinueState = kQuitState + kMainItemSize,
              kContinueLoadState = kContinueState + kMainItemSize,
              kSettingsState = kContinueLoadState + 0x40, kFirstRow = kSettingsState + 0x1c;
// Quit Game asks with the pause's Yes/No dialog (FailSafeDisplay in the resident script) in a mode of its own; the title
// waits in a child of Quit until the dialog's close broadcast.
constexpr u32 kQuitConfirmState = kFirstRow + 0x44 * kRows + 8, kQuitConfirmSize = 0x38, kTitleQuitMode = 5;
// Leaving Rehooked with changes that restart the game asks first, with the same dialog in the same mode: its enter opens it.
constexpr u32 kRestartConfirmState = kQuitConfirmState + kQuitConfirmSize, kRestartConfirmSize = 0x3c;
constexpr u32 kTrophiesRow = kRestartConfirmState + kRestartConfirmSize;
enum MainRow : u32 { ContinueRow, NewGameRow, LoadRow, OptionsRow, TreasuresRow, RehookedRow, QuitRow, kMainRows };
constexpr const char* kMainLabels[kMainRows] = {
    "Continue", "[msg_A[8001]]", "[msg_A[8002]]", "[msg_A[8003]]", "[msg_A[8004]]", "Rehooked", "[msg_A[4012]]",
};
// Rehooked screens added as rows of the pause's Options list (after Display) and of its Controls list (after Flight Control).
enum class ShortcutMenu { Options, Controls };
constexpr struct { const char* label; ControlsUi::Tab tab; ShortcutMenu menu; u32 row; } kOptionsShortcuts[]{
    {"Tools", ControlsUi::Tab::Tools, ShortcutMenu::Options, 4},
    {"Cheats and Patches", ControlsUi::Tab::Cheats, ShortcutMenu::Options, 5},
    {"Help", ControlsUi::Tab::Help, ShortcutMenu::Options, 6},
    {"Remap Controls", ControlsUi::Tab::Controls, ShortcutMenu::Controls, 3},
};
constexpr char kSelectClip[] = "menuItem0Select";
// String pool offsets (from the code base) already in the script.
constexpr u32 kMainGroup = 0x8b5d, kVideosGroup = 0x8bfc, kHelpSelect = 0x973c, kHelpText = 0x974a; // the button help line: Select / Select + Back
// The game's rows are single strings with proportional text and scale as a whole on focus.
constexpr float kSpacePixels = 11.6f, kColumnPixels = 450.f, kMaxValueWidth = 344.f;
constexpr float kSliderFrameRate = 30.f; // Audio passes its 0–100 slider position to PlayClip in seconds.
using InitFn = void(PS4_SYSV_ABI*)(u8*);
using GotoFn = void(PS4_SYSV_ABI*)(u8*, u32);
InitFn original_init;
GotoFn original_goto;
std::vector<u8> patched;
std::vector<u8> patched_options;
u32 videos_enable_at{};
u32 main_labels_at{}, main_clips_at{}, main_initial_target{}, options_label_at{}, trophies_label_at{};
u32 vibration_label_at{}, vibration_frame_at{}, vibration_refresh_state{};
// No/Yes rows: Silence on Background (Audio) and Controller in Background (Game Settings, after Vibration).
constexpr u32 kToggleLabels = 5; // label, then No and Yes with inactive and active arrows
struct ToggleRow {
    const char* label;
    u32 label_at, refresh_state;
    std::array<u32, 2> value_at; // the unfocused and focused value literals' offsets
};
ToggleRow background_mute{"Silence on Background"}, background_pad{"Controller in Background"};
constexpr u32 kResidentCodeBase = 0x1de4, kDialogTextAt = kResidentCodeBase + 0x93a7; // FailSafeDisplay's push.str
constexpr u16 kDialogMessage = 0xe14d; // [msg[FailSafeDisplay:failSafeMsgNum]]
constexpr char kRestartQuestion[] = "Changing settings restarts the game. Proceed?";
u32 restart_label_at{}, restart_return_row{};
bool continue_available{};
UI::GameLanguage menu_language{};

// Msaa and AntiAliasingOption hold the Rendering page's two upscaler rows: with an upscaler selected they show its
// quality mode and its preset (DLSS) or version (FSR) instead (RowOption).
enum Option : u32 { Aspect, Resolution, Fps, DisplayModeOption, Vrr, Vsync, Reflex, Hdr, PaperWhite, Msaa, Filtering, AntiAliasingOption, Scaler,
                    MotionBlur, DepthOfField, Bloom, SkipIntro, SkipVideos, Cinematics4K, Mechanism, Recompilation, LazyAot,
                    DiscordRpc, DiscordImage, DiscordTime, DiscordDifficulty, UpscalerOption, DlssQualityOption, DlssPresetOption, FsrQualityOption, FsrVersionOption, OptionCount, Empty = OptionCount };
enum Upscaler : u32 { kNoUpscaler, kDlss, kFsr };
constexpr Extras::Toggle graphics_toggles[]{Extras::Toggle::MotionBlur, Extras::Toggle::DepthOfField, Extras::Toggle::Bloom};
struct Setting {
    std::string_view label;
    std::span<const std::string_view> values;
    u32 index;
    float width;
};
constexpr auto resolution_names = [] {
    std::array<std::string_view, Resolutions.size()> names{};
    for (size_t i = 0; i < names.size(); ++i)
        names[i] = Resolutions[i].name;
    return names;
}();
constexpr std::string_view frame_rates[]{"30 FPS", "40 FPS", "60 FPS", "120 FPS", "240 FPS", "480 FPS"},
    display_modes[]{"Windowed", "Borderless", "Exclusive"}, vsync_modes[]{"FIFO", "Mailbox", "Off"}, on_off[]{"Off", "On"},
    msaa[]{"Off", "2x", "4x"}, filtering[]{"Trilinear", "4x", "8x", "16x"}, post_aa[]{"Off", "CMAA2", "Fast Adaptive AA", "SMAA", "SMAA + FAAA"},
    upscalers[]{"Off", "DLSS", "FSR"},
    // The first entry is native resolution; the rest follow UpscaleQuality.
    dlss_quality[]{"DLAA", "Quality", "Balanced", "Performance", "Ultra Performance"},
    fsr_quality[]{"Native AA", "Quality", "Balanced", "Performance", "Ultra Performance"},
    dlss_presets[]{"Default", "Preset E (CNN)", "Preset J", "Preset K", "Preset L", "Preset M"}, auto_only[]{"Auto"},
    paper_whites[]{
#ifdef _WIN32
        "Auto",  // Windows' SDR content brightness
#endif
        "80 nits", "100 nits", "120 nits", "140 nits", "160 nits", "180 nits", "200 nits", "220 nits", "240 nits", "260 nits", "280 nits",
        "300 nits", "320 nits", "340 nits", "360 nits", "380 nits", "400 nits", "420 nits", "440 nits", "460 nits", "480 nits", "500 nits"},
    scalers[]{"Bilinear / Bilinear", "FSR 1 / Lanczos 2"},
    compilation[]{"Sync", "Async"}, mechanisms[]{"JIT", "AOT"};
constexpr u32 kPaperWhiteAuto = std::size(paper_whites) - 22;  // 1 with the Auto entry
Setting settings[OptionCount]{
    {"Aspect Ratio", AspectRatioNames, 0, 236}, {"Resolution", {}, 0, 201}, {"Frame Rate", frame_rates, 2, 206},
    {"Display Mode", display_modes, 1, 237},
    {"VRR", on_off, 0, 80}, {"VSync", vsync_modes, 0, 106}, {"NVIDIA Reflex", on_off, 0, 260}, {"HDR10", on_off, 0, 110},
    {"Paper White", paper_whites, 0, 205},
    {"MSAA", msaa, 1, 106}, {"Texture Filtering", filtering, 0, 307}, {"Anti-Aliasing", post_aa, 0, 232},
    {"Scaler", scalers, 0, 116},
    {"Motion Blur", on_off, 1, 217}, {"Depth of Field", on_off, 1, 255}, {"Bloom", on_off, 1, 105},
    {"Skip Opening Logos", on_off, 0, 350}, {"Skip Videos with X", on_off, 0, 330}, {"4K Cinematics", on_off, 0, 260},
    {"Shader Mechanism", mechanisms, 0, 338}, {"Shader Recompilation", compilation, 0, 400}, {"Lazy AOT", on_off, 0, 175},
    {"Discord RPC", on_off, 1, 214}, {"Area Image", on_off, 0, 207}, {"Total Play Time", on_off, 1, 284},
    {"Difficulty", on_off, 0, 185},
    {"Upscaler", upscalers, 0, 156},
    {"Quality Mode", dlss_quality, 1, 236}, {"Preset", dlss_presets, 0, 109}, {"Quality Mode", fsr_quality, 1, 236}, {"Version", auto_only, 0, 130}
};
constexpr Option pages[][kRows - 1]{
    {DisplayModeOption, Hdr, PaperWhite, Fps, Vrr, Vsync, Reflex, Empty, Empty},  // the display, then its timing
    {Aspect, Resolution, UpscalerOption, Msaa, AntiAliasingOption, Filtering, Scaler, Empty, Empty},
    {MotionBlur, DepthOfField, Bloom, Empty, Empty, Empty, Empty, Empty, Empty},  // applied live
    {DiscordRpc, DiscordImage, DiscordTime, DiscordDifficulty, Empty, Empty, Empty, Empty, Empty},
    {SkipIntro, SkipVideos, Mechanism, Recompilation, LazyAot, Empty, Empty, Empty, Empty}
};
constexpr std::string_view page_names[]{"Display", "Rendering", "Effects", "Discord", "Other"};
constexpr float page_widths[]{198.f, 252.f, 196.f, 156.f, 181.f};
constexpr u32 kPageCount = std::size(pages);
static_assert(kPageCount == std::size(page_names) && kPageCount == std::size(page_widths));
u32 row_at[kRows], page{};
std::array<u32, OptionCount> initial_indices{};
std::array<u32, std::size(AspectRatioNames)> resolution_choices{};
u32 first_resolution{};
Config initial_config;

void SetResolutionChoices() {
    const auto index = settings[Aspect].index;
    const auto aspect = AspectRatio(index);
    const auto first = std::ranges::find(Resolutions, aspect, &Gow3::Resolution::aspect);
    const auto last = std::find_if(first, Resolutions.end(), [aspect](const auto& r) { return r.aspect != aspect; });
    first_resolution = u32(first - Resolutions.begin());
    settings[Resolution].values = std::span(resolution_names).subspan(first_resolution, size_t(last - first));
    settings[Resolution].index = resolution_choices[index];
}

Option RowOption(u32 row) {
    const Option option = pages[page][row];
    const u32 upscaler = settings[UpscalerOption].index;
    if (upscaler != kNoUpscaler && option == Msaa) return upscaler == kDlss ? DlssQualityOption : FsrQualityOption;
    if (upscaler != kNoUpscaler && option == AntiAliasingOption) return upscaler == kDlss ? DlssPresetOption : FsrVersionOption;
    return option;
}

// The Version row lists what the FSR SDK offers this GPU (Renderer::FsrVersions, after the Vulkan device): Auto first.
bool fsr_versions_loaded = false;
u32 FsrVersionIndex(std::string_view name) {
    if (!fsr_versions_loaded) return 0;
    const auto& versions = Gpu::Renderer::FsrVersions();
    const auto it = std::ranges::find(versions, name, &Gpu::Renderer::FsrVersion::name);
    return it != versions.end() ? u32(it - versions.begin()) + 1 : 0;
}
void LoadFsrVersions() {
    if (std::exchange(fsr_versions_loaded, true)) return;
    static std::vector<std::string> labels;
    static std::vector<std::string_view> values{auto_only[0]};
    const auto& versions = Gpu::Renderer::FsrVersions();
    labels.reserve(versions.size());  // `values` views them
    for (const auto& v : versions)
        values.push_back(labels.emplace_back(v.name[0] >= '0' && v.name[0] <= '9' ? "FSR " + v.name : v.name));
    settings[FsrVersionOption].values = values;
    settings[FsrVersionOption].index = initial_indices[FsrVersionOption] = FsrVersionIndex(Extras::FsrVersion());
}

bool Selectable(u32 row) {
    if (row == kRows - 1) return true;
    const Option option = RowOption(row);
    return option != Empty && (option != LazyAot || settings[Mechanism].index == u32(ShaderMechanism::Aot)) &&
           (option != Vrr || settings[DisplayModeOption].index != u32(Gow3::DisplayMode::Windowed)) &&
           (option != Reflex || Vulkan::Get().reflex) && (option != PaperWhite || settings[Hdr].index);
}
float ValueWidth(std::string_view value) {
    constexpr std::pair<std::string_view, float> widths[]{
        {"30 FPS", 120}, {"40 FPS", 121}, {"60 FPS", 120}, {"120 FPS", 133}, {"240 FPS", 141}, {"480 FPS", 142},  // digits + an estimated 77 for " FPS"
        {"Windowed", 196}, {"Borderless", 209}, {"Exclusive", 180}, {"FIFO", 84}, {"Mailbox", 153},
        {"Off", 67}, {"On", 57}, {"2x", 42}, {"4x", 43}, {"8x", 43}, {"16x", 57},
        {"Trilinear", 178}, {"CMAA2", 129}, {"Fast Adaptive AA", 324}, {"SMAA", 110}, {"SMAA + FAAA", 270}, {"DLAA", 110}, {"DLSS", 110}, {"FSR", 80}, {"Native AA", 173},
        {"Quality", 135}, {"Balanced", 155}, {"Performance", 210}, {"Ultra Performance", 305}, {"Bilinear / Bilinear", 344}, {"FSR 1 / Lanczos 2", 344},
        // Estimated from the widths above.
        {"Default", 135}, {"Preset E (CNN)", 241}, {"Preset J", 138}, {"Preset K", 147}, {"Preset L", 142}, {"Preset M", 155}, {"Auto", 86},
        {"Sync", 92}, {"Async", 114}, {"JIT", 50}, {"AOT", 77},
    };
    const auto it = std::ranges::find(widths, value, &std::pair<std::string_view, float>::first);
    if (it != std::end(widths)) return it->second;
    if (value.ends_with(" nits")) return 19.f * (value.size() - 5) + 70.f;  // digits + an estimated 70 for " nits"
    if (value.starts_with("FSR ")) return 76.f + 17.f * (value.size() - 4);  // FSR versions: digits and dots
    return value.find_first_not_of("0123456789:x") == std::string_view::npos ? 19.f * value.size() : kMaxValueWidth;
}
float LocalizedWidth(std::string_view localized, std::string_view source, float width) {
    if (localized == source) return width;
    float result{};
    for (unsigned char c : localized) {
        if (c < 0x80) result += c == ' ' ? kSpacePixels : 19.f;
        else if (c >= 0xe0) result += 31.f;
        else if (c >= 0xc0) result += 20.f;
    }
    return result;
}

void WriteText(u8* at, size_t capacity, std::string_view text) {
    size_t length = std::min(text.size(), capacity - 1);
    while (length && length < text.size() && (static_cast<unsigned char>(text[length]) & 0xc0) == 0x80) --length;
    std::memcpy(at, text.data(), length);
    std::memset(at + length, 0, capacity - length);
}

void WriteRow(u32 row) {
    std::string text;
    if (row == kRows - 1) {
        constexpr float page_center = 210.f, arrow_with_space = 45.f;
        const float left_arrow = page ? arrow_with_space : 0.f;
        const std::string_view page_name = UI::Tr(page_names[page].data());
        const float width = LocalizedWidth(page_name, page_names[page], page_widths[page]);
        const int padding = std::max(0, int(std::lround((page_center - width * 0.5f - left_arrow) / kSpacePixels)));
        text = std::format("{:{}}{}{} {}/{}{}", "", padding, page ? "[ArrowSelectionL] " : "", page_name, page + 1, kPageCount,
                           page + 1 < kPageCount ? " [ArrowSelectionR]" : "");
    } else if (const Option option = RowOption(row); option != Empty) {
        if (option == FsrVersionOption) LoadFsrVersions();
        const Setting& setting = settings[option];
        const std::string_view label = UI::Tr(setting.label.data());
        if (!Selectable(row)) {
            const char* reason = option == Reflex ? "Unavailable" : option == Vrr ? "Full Screen only" : option == PaperWhite ? "HDR10 only" : "AOT only";
            text = std::format("{} ({})", label, UI::Tr(reason));
        }
        else {
            const auto value = setting.values[setting.index];
            const std::string_view localized = UI::Tr(value.data());
            const float offset = (kMaxValueWidth - LocalizedWidth(localized, value, ValueWidth(value))) * 0.5f;
            const float width = LocalizedWidth(label, setting.label, setting.width);
            text = std::format("{}{:{}}[ArrowSelectionL] {} [ArrowSelectionR]", label, "",
                std::max(1, int(std::lround((kColumnPixels + offset - width) / kSpacePixels))), localized);
        }
    }
    WriteText(&patched[row_at[row]], kRowSize, text);
}
void WriteRows() { for (u32 row = 0; row < kRows; ++row) WriteRow(row); }
Config SelectedConfig() {
    Config config = initial_config;
    config.resolution = first_resolution + settings[Resolution].index;
    config.fps = FrameRates[settings[Fps].index].nominal;
    config.display_mode = Gow3::DisplayMode(settings[DisplayModeOption].index);
    config.vrr = settings[Vrr].index;
    config.vsync = VSync(settings[Vsync].index);
    config.nvidia_reflex = settings[Reflex].index;
    config.hdr = settings[Hdr].index;
    if (const u32 paper = settings[PaperWhite].index; paper != initial_indices[PaperWhite]) {  // else keep a value the list lacks
        config.hdr_auto_paper_white = paper < kPaperWhiteAuto;
        if (paper >= kPaperWhiteAuto) config.hdr_paper_white = 80 + 20 * (paper - kPaperWhiteAuto);
    }
    config.msaa = MsaaLevels[settings[Msaa].index];
    config.anisotropy = AnisotropyLevels[settings[Filtering].index];
    const u32 dlss_quality = settings[DlssQualityOption].index, fsr_quality = settings[FsrQualityOption].index;
    switch (settings[UpscalerOption].index) {
        case kDlss: config.anti_aliasing = dlss_quality ? AntiAliasing::Dlss : AntiAliasing::Dlaa; break;
        case kFsr: config.anti_aliasing = AntiAliasing::Fsr; break;
        default: config.anti_aliasing = AntiAliasing(settings[AntiAliasingOption].index);
    }
    if (dlss_quality) config.dlss_quality = UpscaleQuality(dlss_quality - 1);  // DLAA keeps the saved DLSS mode
    config.fsr_quality = fsr_quality ? UpscaleQuality(fsr_quality - 1) : UpscaleQuality::NativeAA;
    config.scaling_filter = ScalingFilter(settings[Scaler].index);
    config.skip_intro = settings[SkipIntro].index;
    config.skip_videos = settings[SkipVideos].index;
    config.cinematics_4k = settings[Cinematics4K].index;
    config.shader_recompilation = ShaderRecompilation(settings[Recompilation].index);
    config.shader_mechanism = ShaderMechanism(settings[Mechanism].index);
    config.lazy_aot = settings[LazyAot].index;
    Extras::WriteToConfig(config);
    return config;
}
void Configure(const Config& config) {
    initial_config = config;
    resolution_choices.fill(0);
    resolution_choices[u32(AspectRatio::Wide)] = NativeResolution;
    settings[Aspect].index = u32(Resolutions[config.resolution].aspect);
    SetResolutionChoices();
    settings[Resolution].index = config.resolution - first_resolution;
    resolution_choices[settings[Aspect].index] = settings[Resolution].index;
    settings[Fps].index = u32(std::ranges::find(FrameRates, config.fps, &FrameRate::nominal) - FrameRates.begin());
    settings[DisplayModeOption].index = u32(config.display_mode);
    settings[Vrr].index = config.vrr;
    settings[Vsync].index = u32(config.vsync);
    settings[Reflex].index = config.nvidia_reflex;
    settings[Hdr].index = config.hdr;
    settings[PaperWhite].index = kPaperWhiteAuto && config.hdr_auto_paper_white ? 0 :
        kPaperWhiteAuto + u32(std::clamp((int(config.hdr_paper_white) - 70) / 20, 0, 21));  // nearest
    settings[Msaa].index = u32(std::ranges::find(MsaaLevels, config.msaa) - MsaaLevels.begin());
    settings[Filtering].index = u32(std::ranges::find(AnisotropyLevels, config.anisotropy) - AnisotropyLevels.begin());
    const AntiAliasing aa = config.anti_aliasing;
    const bool dlss = aa == AntiAliasing::Dlaa || aa == AntiAliasing::Dlss, fsr = aa == AntiAliasing::Fsr;
    settings[UpscalerOption].index = dlss ? kDlss : fsr && std::size(upscalers) > kFsr ? kFsr : kNoUpscaler;
    settings[AntiAliasingOption].index = dlss || fsr ? 0 : u32(aa);
    settings[DlssQualityOption].index = aa == AntiAliasing::Dlaa ? 0 : u32(config.dlss_quality) + 1;
    settings[FsrQualityOption].index = config.fsr_quality == UpscaleQuality::NativeAA ? 0 : u32(config.fsr_quality) + 1;
    settings[DlssPresetOption].index = u32(config.dlss_preset);
    settings[FsrVersionOption].index = FsrVersionIndex(config.fsr_version);
    settings[Scaler].index = u32(config.scaling_filter);
    settings[MotionBlur].index = config.motion_blur;
    settings[DepthOfField].index = config.depth_of_field;
    settings[Bloom].index = config.bloom;
    settings[SkipIntro].index = config.skip_intro;
    settings[SkipVideos].index = config.skip_videos;
    settings[Cinematics4K].index = config.cinematics_4k;
    settings[Recompilation].index = u32(config.shader_recompilation);
    settings[Mechanism].index = u32(config.shader_mechanism);
    settings[LazyAot].index = config.lazy_aot;
    settings[DiscordRpc].index = config.discord_rpc_enabled;
    settings[DiscordImage].index = config.discord_area_image;
    settings[DiscordTime].index = config.discord_play_time;
    settings[DiscordDifficulty].index = config.discord_difficulty;
    for (u32 i = 0; i < OptionCount; ++i) initial_indices[i] = settings[i].index;
}

[[gnu::always_inline]] inline u32 SwapBytes(u32 value) {
#ifdef _WIN32
    return _byteswap_ulong(value);
#else
    return std::byteswap(value);
#endif
}
u32 Be32(const u8* p) {
    u32 v;
    std::memcpy(&v, p, sizeof(v));
    return SwapBytes(v);
}
void PutBe32(u8* p, u32 v) {
    v = SwapBytes(v);
    std::memcpy(p, &v, sizeof(v));
}

void WriteMainRows(bool available) {
    continue_available = available;
    const u32 skip = available ? 0 : 1;
    auto* const labels = patched.data() + main_labels_at;
    for (u32 i = 0; i < kMainRows; ++i) {
        const u32 item = i + skip;
        const char* label = item < kMainRows ? UI::Tr(kMainLabels[item]) : "";
        WriteText(labels + i * kLabelSize, kLabelSize, label);
    }
    for (u32 i = NewGameRow; i < kMainRows; ++i)
        patched[main_clips_at + i * sizeof(kSelectClip) + sizeof("menuItem") - 1] = u8('0' + i - skip);
    PutBe32(patched.data() + main_initial_target, available ? kContinueState : kNewGameState);
}

void WriteOptionsLabels(u8* labels) {
    for (const auto& shortcut : kOptionsShortcuts) {
        WriteText(labels, kLabelSize, UI::Tr(shortcut.label));
        labels += kLabelSize;
    }
}

void WriteToggleLabels(u8* blob, const ToggleRow& row) {
    u8* labels = blob + row.label_at;
    WriteText(labels, kLabelSize, UI::Tr(row.label));
    for (const char* value : {UI::Tr("No"), UI::Tr("Yes")}) {
        labels += kLabelSize;
        WriteText(labels, kLabelSize, std::format("[ArrowSpacer]{}[ArrowSpacer]", value));
        labels += kLabelSize;
        WriteText(labels, kLabelSize, std::format("[ArrowSelectionL]{}[ArrowSelectionR]", value));
    }
}

void WriteToggleValue(std::vector<u8>& blob, const ToggleRow& row, bool enabled) {
    for (u32 i = 0; i < row.value_at.size(); ++i) {
        const u32 text = row.label_at - kResidentCodeBase + (1 + 2 * u32(enabled) + i) * kLabelSize;
        blob[row.value_at[i]] = u8(text >> 8);
        blob[row.value_at[i] + 1] = u8(text);
    }
}

bool RefreshLanguage() {
    const auto current = UI::TextLanguage();
    if (current == menu_language) return false;
    menu_language = current;
    if (!patched.empty()) {
        WriteMainRows(continue_available);
        WriteRows();
        WriteText(patched.data() + trophies_label_at, kLabelSize, UI::Tr("Trophies"));
    }
    if (!patched_options.empty()) {
        WriteOptionsLabels(patched_options.data() + options_label_at);
        WriteText(patched_options.data() + vibration_label_at, kLabelSize, UI::Tr("Vibration"));
        WriteText(patched_options.data() + restart_label_at, kLabelSize, UI::Tr(kRestartQuestion));
        for (const auto* row : {&background_mute, &background_pad}) WriteToggleLabels(patched_options.data(), *row);
    }
    return !patched.empty() || !patched_options.empty();
}

bool RefreshContinue(u8* script, bool in_main_menu) {
    const bool available = Libraries::SaveData::Dialog::HasContinueSave();
    if (available == continue_available) return false;
    // Exit with the old clip names before assigning the rows their new positions.
    if (in_main_menu) original_goto(script, kTurnOnState);
    WriteMainRows(available);
    if (in_main_menu) original_goto(script, kMainState);
    return in_main_menu;
}

struct Code {
    std::vector<u8> bytes;
    Code& Raw(std::initializer_list<u8> v) { bytes.insert(bytes.end(), v); return *this; }
    Code& Str(u32 pool) { return Raw({0x16, u8(pool >> 8), u8(pool)}); }
    Code& Int(u32 v) { return Raw({0x01, u8(v >> 24), u8(v >> 16), u8(v >> 8), u8(v)}); }
    Code& Float(float v) { u32 b; std::memcpy(&b, &v, 4); return Raw({0x00, u8(b >> 24), u8(b >> 16), u8(b >> 8), u8(b)}); }
    Code& Native(u32 index) { return Raw({0x13, u8(index >> 8 & 15), u8(index)}); }
    Code& Pop() { return Raw({0x43}); }
    Code& End() { return Raw({0x49}); }
    Code& Goto(u32 state) { return Raw({0x47, u8(state >> 24), u8(state >> 16), u8(state >> 8), u8(state)}); }
    Code& Call(u32 at, u32 target) {
        const u32 relative = target - (at + 5);
        return Raw({0x4a, u8(relative >> 24), u8(relative >> 16), u8(relative >> 8), u8(relative)});
    }
};

// The script blob (big-endian records after a little-endian header) plus the new states; empty when the script is not the one
// this was written against.
std::vector<u8> Build(const u8* blob) {
    if (*reinterpret_cast<const u32*>(blob + 8) != kMainShellSize) return {};
    const u32 base = *reinterpret_cast<const u32*>(blob + 0x10), code_base = 4 + *reinterpret_cast<const u32*>(blob + 0xC);
    if (std::strcmp(reinterpret_cast<const char*>(blob + 4 + base + Be32(blob + 8 + base + Be32(blob + 0xC + 0x20))), "mainShell") ||
        std::strcmp(reinterpret_cast<const char*>(blob + code_base + kMainGroup), "UIMainMenuAG") ||
        std::strcmp(reinterpret_cast<const char*>(blob + code_base + kVideosGroup), "UIVideosSubmenuAG") ||
        std::strcmp(reinterpret_cast<const char*>(blob + code_base + kHelpSelect), "[msg_B[4000]]") ||
        std::strcmp(reinterpret_cast<const char*>(blob + code_base + kHelpText), "[msg_B[4000]] [msg_D[4000]]") ||
        Be32(blob + 4 + kLoadState + 0x2c) != (0x03000000 | kLoadHandler) ||
        Be32(blob + 4 + kLoadState + 0x34) != (0x03000000 | kLoadClosedHandler) ||
        Be32(blob + 4 + kLoadState + 0x3c) != (0x03000000 | kGameStartHandler) || blob[code_base + kLoadClosedEnd] != 0x49 ||
        !std::equal(blob + code_base + kLoadClosedJump, blob + code_base + kLoadClosedJump + 3,
                    std::array<u8, 3>{0x17, 0, kLoadClosedEnd - kLoadClosedJump - 3}.begin()))
        return {};
    // State offsets are relative to blob + 4. The last settings row has an extra handler.
    constexpr u32 records_end = kTrophiesRow + 4 + kMainItemSize;
    std::vector<u8> out(blob, blob + kMainShellSize);
    out.resize(records_end);
    const auto string = [&](const std::string& s) {
        const u32 at = u32(out.size()) - code_base;
        out.insert(out.end(), s.c_str(), s.c_str() + s.size() + 1);
        return at;
    };
    const u32 empty = string(""), pause_cam = string("HUDPauseCam");
    trophies_label_at = u32(out.size());
    out.resize(out.size() + kLabelSize);
    WriteText(out.data() + trophies_label_at, kLabelSize, UI::Tr("Trophies"));
    main_labels_at = u32(out.size());
    out.resize(out.size() + kMainRows * kLabelSize);
    main_clips_at = u32(out.size());
    for (u32 i = 0; i < kMainRows; ++i) string(kSelectClip);
    const auto main_select = [&](u32 row) { return main_clips_at - code_base + row * u32(sizeof(kSelectClip)); };
    u32 enable[kRows], select[kRows], row_text[kRows];
    for (u32 i = 0; i < kRows; ++i) enable[i] = string(std::format("menuItem{}Enable", i)), select[i] = string(std::format("menuItem{}Select", i));
    for (u32 i = 0; i < kRows; ++i) { // row text buffers the host rewrites in place
        row_text[i] = u32(out.size()) - code_base;
        row_at[i] = u32(out.size());
        out.resize(out.size() + kRowSize);
    }
    out.resize((out.size() + 3) & ~3);
    const auto block = [&](const Code& c) {
        const u32 at = u32(out.size()) - code_base;
        out.insert(out.end(), c.bytes.begin(), c.bytes.end());
        return at;
    };
    const auto here = [&] { return u32(out.size()) - code_base; };
    // Row `i` of the list group: Enable shows it unfocused (red), Select plays the focus clip forward (mode 8) or backward (mode 9).
    const auto clip = [](Code& c, u32 mode, u32 name, float speed) {
        c.Str(kVideosGroup).Int(mode).Str(name).Float(1).Float(speed).Int(5).Native(0x5a).Pop();
    };
    const auto slot = [](Code& c, u32 text, u32 row) { c.Str(text).Int(row).Raw({0x11, 0xe0, 0xf0}).Pop(); }; // menuSlots[row] = text
    // Main menu enter (sub): fill menuSlots, enable the rows and focus the first entry.
    Code show;
    show.Raw({0x1a, 0x08, 0xe1, 0x41}).Pop();
    for (u32 i = 0; i < kRows; ++i)
        slot(show, i < kMainRows ? main_labels_at - code_base + i * kLabelSize : empty, i);
    for (u32 i = 0; i < kMainRows; ++i) clip(show, 8, enable[i], 1);
    main_initial_target = u32(out.size() + show.bytes.size() + 1);
    show.Goto(kNewGameState).Raw({0x4b});
    const u32 show_sub = block(show);
    // A row state focuses its list row on enter and releases it on exit.
    const auto focus = [&](u32 name, u32& on_enter, u32& on_leave) {
        Code enter, leave;
        clip(enter, 8, name, 0);
        clip(leave, 9, name, 0);
        on_enter = block(enter.End());
        on_leave = block(leave.End());
    };
    // Handlers: a sound sub (nav 0x1bb, select 0x1ab, back 0x1b3) then a goto.
    const auto go = [&](u32 sound, u32 target) { return block(Code().Call(here(), sound).Goto(target).End()); };
    // As the native Load handlers: nothing while the load they requested is pending (this[0x140]).
    const auto idle_go = [&](u32 sound, u32 target) {
        Code c;
        c.Raw({0x04, 0xe1, 0x40, 0x2f, 0x17, 0x00, u8(sound ? 10 : 5)});
        if (sound) c.Call(here() + 7, sound);
        c.Goto(target).End();
        return block(c);
    };
    const auto handler = [](std::vector<u32>& entries, u32 code, std::initializer_list<u32> events) {
        entries.push_back(0x03000000 | code);
        entries.insert(entries.end(), events);
    };
    const std::initializer_list<u32> up{0x800000e0, 0xec}, down{0x800000e4, 0xf0}, left{0x800000e6, 0xf2}, right{0x800000e2, 0xee};
    const auto record = [&](u32 state, u32 parent, const std::vector<u32>& entries) {
        u8* const at = &out[state + 4];
        PutBe32(at, 0x04000000 | (0xc + 4 * u32(entries.size())));
        PutBe32(at + 4, parent);
        PutBe32(at + 8, 0x28c);
        for (u32 i = 0; i < entries.size(); ++i) PutBe32(at + 0xc + 4 * i, entries[i]);
    };
    // X on Quit: open the dialog (event 0x4b to every script: open, mode) and wait for its answer. Its items sit in front of the
    // title camera's near plane: push the pause camera as EnterPause does (native 0x67), popped (0x68) when it closes.
    // The music volume (ctx0[0xb4], the Audio slider's) waits in the last VM global while the dialog is open.
    const auto ask = [&](u32 then) {
        Code c;
        c.Call(here(), 0x1ab).Str(pause_cam).Native(0x67).Pop()
            .Raw({0x03, 0x00, 0xb4, 0x07, 0xf0, 0xff, 0x43}).Float(0).Raw({0x07, 0x00, 0xb4, 0x43})
            .Str(empty).Int(0x4b).Int(1).Int(kTitleQuitMode).Int(4).Native(0x5e).Pop();
        return block((then ? c.Goto(then) : c).End());
    };
    const u32 ask_quit = ask(kQuitConfirmState);
    for (const auto& [state, parent, enter, after] : {std::tuple{kQuitConfirmState, kQuitState, 0u, kQuitState},
                                                     std::tuple{kRestartConfirmState, kSettingsState, ask(0), kRestartClosedTarget}}) {
        const u32 swallow = block(Code().End());
        // 0x4b with 0 first (native 0x47 reads the event's arguments) is the dialog closing.
        const u32 closed = block(Code().Int(0).Native(0x47).Int(0).Raw({0x3f, 0x17, 0, 24})
                                     .Str(pause_cam).Int(1).Native(0x68).Pop().Raw({0x03, 0xf0, 0xff, 0x07, 0x00, 0xb4, 0x43})
                                     .Goto(after).End());
        std::vector<u32> entries;
        if (enter) entries.push_back(0x01000000 | enter);
        handler(entries, swallow, up);
        handler(entries, swallow, down);
        handler(entries, swallow, {0xe9, 0xeb});
        handler(entries, closed, {0x4b});
        record(state, parent, entries);
    }
    struct Item { u32 row, state, up, down, select; };
    for (const Item& item : {Item{RehookedRow, kRehookedState, kTreasuresState, kQuitState, kSettingsState},
                             Item{QuitRow, kQuitState, kRehookedState, kFirstItemTarget, kQuitTarget},
                             Item{ContinueRow, kContinueState, kQuitState, kNewGameState, kContinueTarget}}) {
        u32 on_enter, on_leave;
        focus(main_select(item.row), on_enter, on_leave);
        std::vector<u32> entries{0x01000000 | on_enter, 0x02000000 | on_leave};
        handler(entries, go(0x1bb, item.up), up);
        handler(entries, go(0x1bb, item.down), down);
        // The native Load handler plays its own confirmation sound.
        handler(entries, item.select == kContinueTarget ? block(Code().Goto(kContinueTarget).End())
                         : item.select == kQuitTarget   ? ask_quit
                                                        : go(0x1ab, item.select), {0xe9});
        record(item.state, kMainState, entries);
    }
    // Load's end refreshes Continue: the jz now also skips the goto, which the start of the load used to reach and clear Continue's request.
    Code load_closed;
    load_closed.bytes.assign(blob + code_base + kLoadClosedHandler, blob + code_base + kLoadClosedEnd);
    load_closed.bytes[kLoadClosedJump - kLoadClosedHandler + 2] += 5;
    const u32 load_closed_code = block(load_closed.Goto(kRefreshContinueTarget).End());
    PutBe32(out.data() + 4 + kLoadState + 0x34, 0x03000000 | load_closed_code);
    // Continue's load enters through the native Load X code, under Continue so the row keeps its focus, with Load's other events.
    {
        std::vector<u32> entries{0x01000000 | kLoadHandler};
        handler(entries, idle_go(0x1bb, kQuitState), up);
        handler(entries, idle_go(0x1bb, kNewGameState), down);
        handler(entries, idle_go(0, kContinueTarget), {0xe9});
        handler(entries, load_closed_code, {0x14b});
        handler(entries, kGameStartHandler, {0x149});
        record(kContinueLoadState, kContinueState, entries);
    }
    // Submenu (child of turnOn, so MainMenu's exit hides the main group): fills the rows, enables them all, focuses row 0; Circle goes back.
    Code enter_menu, leave_menu;
    enter_menu.Str(kHelpText).Raw({0x09, 0xe0, 0x20}).Pop();
    for (u32 i = 0; i < kRows; ++i) slot(enter_menu, row_text[i], i);
    for (u32 i = 0; i < kRows; ++i) clip(enter_menu, 8, enable[i], 1);
    enter_menu.Str(kVideosGroup).Int(1).Native(0x58).Pop().Goto(kFirstRow).End();
    leave_menu.Str(kVideosGroup).Int(1).Native(0x59).Pop().Str(kHelpSelect).Raw({0x09, 0xe0, 0x20}).Pop().End();
    {
        const u32 on_enter = block(enter_menu), on_leave = block(leave_menu);
        std::vector<u32> entries{0x01000000 | on_enter, 0x02000000 | on_leave};
        handler(entries, go(0x1b3, kBackTarget), {0xeb});
        record(kSettingsState, kTurnOnState, entries);
    }
    for (u32 i = 0; i < kRows; ++i) {
        u32 on_enter, on_leave;
        focus(select[i], on_enter, on_leave);
        std::vector<u32> entries{0x01000000 | on_enter, 0x02000000 | on_leave};
        handler(entries, go(0x1bb, kMoveTarget | i << 4), up);
        handler(entries, go(0x1bb, kMoveTarget | i << 4 | 1), down);
        handler(entries, go(0x1bb, kSettingTarget | i << 4), left);
        handler(entries, go(0x1bb, kSettingTarget | i << 4 | 1), right);
        if (i == kRows - 1) handler(entries, go(0x1ab, kPageNextTarget), {0xe9});
        record(kFirstRow + 0x44 * i, kSettingsState, entries);
    }
    // Keep the native handlers and replace just the two edges of the original navigation cycle.
    for (const auto& [at, old, target] : {std::tuple{0xdee + 6, kTreasuresState, kBeforeNewGameTarget}, std::tuple{0xf81 + 6, kNewGameState, kRehookedState}}) {
        if (Be32(&out[code_base + at]) != u32(old)) return {};
        PutBe32(&out[code_base + at], target);
    }
    const auto replace = [&](u32 at, std::initializer_list<u8> original, const Code& with) {
        if (!std::equal(original.begin(), original.end(), &out[code_base + at])) return false;
        std::copy(with.bytes.begin(), with.bytes.end(), &out[code_base + at]);
        return true;
    };
    const auto use_list_group = [&](u32 at) { return replace(at, {0x16, u8(kMainGroup >> 8), u8(kMainGroup)}, Code().Str(kVideosGroup)); };
    // Show, hide and focus the title rows through the reusable list, preserving the native animation calls.
    if (!replace(0xd6e, {0x47, 0, 0, 1, 0x14}, Code().Call(0xd6e, show_sub)) ||
        !use_list_group(0xd55) || !use_list_group(0xd96))
        return {};
    constexpr std::tuple<MainRow, u32, u32, u32> native_focus[]{
        {NewGameRow, 0xda9, 0xdcf, 0x9b82}, {LoadRow, 0xe14, 0xe32, 0x9c5d},
        {OptionsRow, 0xee3, 0xf01, 0x9cc1}, {TreasuresRow, 0xf43, 0xf61, 0x9d03},
    };
    for (const auto& [row, enter, leave, name] : native_focus) {
        for (const u32 at : {enter, leave})
            if (!use_list_group(at) || !replace(at + 8, {0x16, u8(name >> 8), u8(name)}, Code().Str(main_select(row))))
                return {};
    }

    // Treasures uses the same ten-row group so its original four rows can move down together.
    constexpr u32 treasures_menu = 0x468, challenges_check = 0x690;
    constexpr u32 treasures_group = 0x8bb0, treasures_enter = 0x1a2f, treasures_show = 0x1bbc;
    constexpr u32 treasures_confirm = kTreasuresState + 4 + 0x2c, treasures_entry = treasures_menu + 4 + 0xc;
    if (Be32(blob + treasures_confirm) != 0x03000f8c || Be32(blob + treasures_entry) != (0x01000000 | treasures_enter) ||
        !replace(0x1bf9, {0x47, 0, 0, 4, 0x84}, Code().Goto(kTrophiesRow))) return {};
    constexpr u32 treasure_clip_sites[]{0x1a83, 0x1aad, 0x1ace, 0x1af4, 0x1b28, 0x1b49, 0x1b7d, 0x1b9e,
        0x1c21, 0x1c36, 0x1c90, 0x1ca5, 0x1d66, 0x1d7b, 0x1dbf, 0x1e25, 0x1e3a, 0x1ef5, 0x1f0a, 0x1f36,
        0x1f4b, 0x1fa5, 0x1fc3, 0x20c9, 0x20e7};
    u32 disabled[5]{};
    for (u32 row = 1; row < std::size(disabled); ++row) disabled[row] = string(std::format("menuItem{}SelectD", row));
    const auto replace_treasures_group = [&](u32 at) {
        return replace(at, {0x16, u8(treasures_group >> 8), u8(treasures_group)}, Code().Str(kVideosGroup));
    };
    for (const u32 at : treasure_clip_sites) {
        const auto* op = blob + code_base + at + 8;
        const u32 literal = u32(op[1]) << 8 | op[2];
        if (op[0] != 0x16 || literal >= kMainShellSize - code_base || !replace_treasures_group(at)) return {};
        const auto* start = reinterpret_cast<const char*>(blob + code_base + literal);
        const auto* end = static_cast<const char*>(std::memchr(start, 0, kMainShellSize - code_base - literal));
        if (!end) return {};
        const std::string_view name(start, end);
        if (!name.starts_with("menuItem") || name.size() < 10 || name[8] < '0' || name[8] > '3') return {};
        const u32 row = u32(name[8] - '0') + 1;
        const auto suffix = name.substr(9);
        const u32 ref = suffix == "Enable" ? enable[row] : suffix == "Select" ? select[row] : suffix == "SelectD" ? disabled[row] : 0;
        if (!ref || !replace(at + 8, {0x16, op[1], op[2]}, Code().Str(ref))) return {};
    }
    if (!replace_treasures_group(0x1bea) || !replace_treasures_group(0x1c06) ||
        !replace(0x1c50, {0x47, 0, 0, 6, 0x90}, Code().Goto(kTrophiesRow)) ||
        !replace(0x1fe8, {0x47, 0, 0, 4, 0x84}, Code().Goto(kTrophiesRow)) ||
        !replace(0x210c, {0x47, 0, 0, 4, 0x84}, Code().Goto(kTrophiesRow))) return {};

    Code available;
    constexpr const char* labels[]{"[msg_A[8016]]", "[msg_A[8017]]", "[msg_A[8019]]", "[msg_A[8018]]"};
    for (u32 i = 0; i < std::size(labels); ++i) slot(available, string(labels[i]), i + 1);
    // Mode 0 keeps the row at the locked frame of its Enable clip.
    // Skip the group string and the integer opcode to reach the mode operand.
    videos_enable_at = u32(out.size() + available.bytes.size()) + 4;
    clip(available, 8, enable[1], 1);
    available.Call(here() + u32(available.bytes.size()), treasures_enter).End();
    const u32 show_available = block(available);
    Code enter;
    for (u32 i = 0; i < kRows; ++i) slot(enter, i == 0 ? trophies_label_at - code_base : empty, i);
    clip(enter, 8, enable[0], 1);
    enter.Raw({0x04, 0x01, 0x17, 0x17, 0, 6}); // original Treasures availability flag
    enter.Call(here() + u32(enter.bytes.size()), show_available).End();
    enter.Call(here() + u32(enter.bytes.size()), treasures_show).End();
    PutBe32(out.data() + treasures_entry, 0x01000000 | block(enter));
    PutBe32(out.data() + treasures_confirm, 0x03000000 | go(0x1ab, treasures_menu));

    u32 trophy_enter, trophy_leave;
    focus(select[0], trophy_enter, trophy_leave);
    const auto move_from_trophies = [&](u32 target) {
        return block(Code().Raw({0x04, 0x01, 0x17, 0x17, 0, 10}).Call(here() + 6, 0x1bb).Goto(target).End());
    };
    std::vector<u32> entries{0x01000000 | trophy_enter, 0x02000000 | trophy_leave};
    handler(entries, move_from_trophies(challenges_check), up);
    handler(entries, move_from_trophies(kAfterTrophiesTarget), down);
    handler(entries, go(0x1ab, kOpenTrophiesTarget), {0xe9});
    record(kTrophiesRow, treasures_menu, entries);
    out.resize((out.size() + 3) & ~3u);
    *reinterpret_cast<u32*>(&out[8]) = u32(out.size());
    return out;
}

bool IsResident(const u8* blob) {
    return blob && *reinterpret_cast<const u32*>(blob + 8) == kResidentSize &&
           std::memcmp(blob + 0xe94d, "BrightnessSetting", sizeof("BrightnessSetting")) == 0;
}

// R_UI.WAD's SMI_R_UI. Both the title and the in-game pause enter PauseOptions.
std::vector<u8> BuildPauseOptions(const u8* blob) {
    constexpr u32 code_base = kResidentCodeBase, symbols = 0x11028;
    constexpr u32 options = 0x1424, controls = 0x1448, game_settings = 0x147c, audio = 0x14b0, display = 0x14e4;
    // PauseControls: Controller Display, Free Camera and Flight Control; its slot 4 text, the first's Up and the last's Down.
    constexpr u32 controls_page = 0x1518, controller_display = 0x1534, flight_control = 0x15a8;
    constexpr u32 controls_slot4 = 0xa555, controller_display_up = 0xa680, flight_control_down = 0xa7b4;
    constexpr u32 select_back_help = 0xe53e;
    constexpr u32 game_page = 0x1604, tutorials = 0x161c, subtitles = 0x165c, language = 0x169c, movie_volume = 0x17c8;
    constexpr u32 game_enter_tail = 0xaa26, game_label4 = 0xa92b, tutorials_up = tutorials + 4 + 0x28;
    constexpr u32 audio_page = 0x16e0, sfx = 0x16fc, audio_language = 0x180c;
    constexpr u32 audio_enter_call = 0xaecf, audio_exit = 0xaf11, show_page = 0x4c;
    constexpr u32 pad_row = 4, mute_row = 5; // PauseText slots: label row + 1, value row + 9
    constexpr u32 slider = 0xf181, lr_sound = 0xd62a;
    constexpr u32 options_exit = 0xa396;
    constexpr u32 pause_text = 0xd52f, select_sound = 0xd688, nav_sound = 0x2a, row_size = 0x34;
    constexpr u32 label_ref = symbols + 1 - code_base;
    constexpr u32 label_bytes = (1 + (std::size(kOptionsShortcuts) + 2 + 2 * kToggleLabels) * kLabelSize + 3) & ~3u;
    constexpr u32 empty = 0xc959, game_settings_text = 0xe568, audio_text = 0xe781, display_text = 0xe805;
    constexpr auto select_clip = [](u32 row) { return 0xee76 + row * 0x10; };
    // PauseOptions uses this flag on Back to choose between PauseMain and the title.
    constexpr u8 title_flag[]{0x04, 0xe0, 0x21, 0x2f};
    // FailSafeDisplay (the Yes/No dialog): its enter fills message and action per mode, index 5 unused (0, 0); Yes's X (0x955b)
    // runs the action of the open mode.
    constexpr u32 fail_safe_message5 = 0x92a9, fail_safe_action5 = 0x92fd, fail_safe_yes = 0x10f4, yes_code = 0x955b,
                  quit_sound = 0xd665;
    constexpr u8 message5[]{0x01, 0, 0, 0, 0, 0x01, 0, 0, 0, 5, 0x0f, 0xe0, 0x0c}, action5[]{0x01, 0, 0, 0, 0, 0x01, 0, 0, 0, 5, 0x0f, 0xe0, 0x02};
    const u8* const code = blob + code_base;
    if (*reinterpret_cast<const u32*>(blob + 0xc) != code_base - 4 ||
        *reinterpret_cast<const u32*>(blob + 0x10) != symbols || blob[symbols] != 0 ||
        Be32(blob + options + 4) != 0x040000f4 || Be32(blob + display + 8) != options ||
        Be32(blob + options + 0x14) != (0x02000000 | options_exit) ||
        Be32(blob + game_page + 4) != 0x040000dc || Be32(blob + game_page + 0x14) != 0x0300aa2c ||
        Be32(blob + tutorials_up) != 0x0300aab1 || Be32(blob + movie_volume + 0x10) != 0x0100b26f ||
        Be32(blob + movie_volume + 0x14) != 0x0200b29d ||
        Be32(blob + audio_page + 0x14) != (0x02000000 | audio_exit) || code[audio_enter_call] != 0x4a ||
        Be32(code + audio_enter_call + 1) != show_page - (audio_enter_call + 5) ||
        std::memcmp(code + slider, "sliderBar3", sizeof("sliderBar3")) != 0 ||
        std::memcmp(code + lr_sound, "SND_MM_NAV_LR", sizeof("SND_MM_NAV_LR")) != 0 ||
        std::memcmp(code + 0xa3d9, title_flag, sizeof(title_flag)) != 0 ||
        std::memcmp(code + pause_text, "PauseText", sizeof("PauseText")) != 0 ||
        std::memcmp(code + select_back_help, "[msg_B[4000]] [msg_D[4000]]", sizeof("[msg_B[4000]] [msg_D[4000]]")) != 0 ||
        std::memcmp(code + select_sound, "SND_MM_SELECT", sizeof("SND_MM_SELECT")) != 0 ||
        std::memcmp(code + fail_safe_message5, message5, sizeof(message5)) != 0 ||
        std::memcmp(code + fail_safe_action5, action5, sizeof(action5)) != 0 ||
        std::memcmp(code + quit_sound, "SND_MM_QUIT_YES", sizeof("SND_MM_QUIT_YES")) != 0 ||
        Be32(blob + 4 + fail_safe_yes) != 0x04000030 || Be32(blob + 4 + fail_safe_yes + 0x28) != (0x03000000 | yes_code))
        return {};

    // Literals have 16-bit offsets. Insert before the symbols, keeping the last original literal's NUL.
    static_assert(symbols + label_bytes - code_base <= 0x10000);
    std::vector<u8> out(blob, blob + symbols);
    out.resize(symbols + label_bytes);
    options_label_at = symbols + 1;
    WriteOptionsLabels(out.data() + options_label_at);
    vibration_label_at = options_label_at + std::size(kOptionsShortcuts) * kLabelSize;
    WriteText(out.data() + vibration_label_at, kLabelSize, UI::Tr("Vibration"));
    restart_label_at = vibration_label_at + kLabelSize;
    WriteText(out.data() + restart_label_at, kLabelSize, UI::Tr(kRestartQuestion));
    background_mute.label_at = restart_label_at + kLabelSize;
    background_pad.label_at = background_mute.label_at + kToggleLabels * kLabelSize;
    for (const auto* row : {&background_mute, &background_pad}) WriteToggleLabels(out.data(), *row);
    if ((Be32(blob + kDialogTextAt) >> 8) != (0x160000u | kDialogMessage)) return {};
    out.insert(out.end(), blob + symbols, blob + 4 + kResidentSize);
    out.resize((out.size() + 3) & ~3u);
    const u32 first_shortcut = u32(out.size()) - 4;
    out.resize(out.size() + std::size(kOptionsShortcuts) * row_size);
    const auto shortcut_state = [&](u32 i) { return first_shortcut + i * row_size; };
    // The Options rows: the native four, then the Options shortcuts (the first three).
    const u32 states[]{controls, game_settings, audio, display, shortcut_state(0), shortcut_state(1), shortcut_state(2)};

    const auto replace_literal = [&](u32 at, u32 before, u32 after) {
        if ((Be32(code + at) >> 8) != (0x160000u | before)) return false;
        out[code_base + at + 1] = u8(after >> 8);
        out[code_base + at + 2] = u8(after);
        return true;
    };
    constexpr u32 original_text[]{game_settings_text, audio_text, display_text, empty, empty, empty};
    constexpr u32 new_text[]{game_settings_text, audio_text, display_text, label_ref, label_ref + kLabelSize, label_ref + 2 * kLabelSize};
    for (u32 i = 0; i < std::size(new_text); ++i) {
        const u32 at = 0xa2ea + 7 * i;
        if (Be32(code + at + 3) != (0x09e00043u | (i + 2) << 8) || !replace_literal(at, original_text[i], new_text[i]))
            return {};
    }
    for (u32 i = 1; i < std::size(states); ++i) {
        auto name = std::to_array(kSelectClip);
        name[sizeof("menuItem") - 1] = u8('0' + i);
        if (std::memcmp(code + select_clip(i), name.data(), name.size()) != 0) return {};
    }
    // Controls' slot 4 shows the Controls shortcut (the fourth label).
    if (Be32(code + controls_slot4 + 3) != 0x09e00443u || !replace_literal(controls_slot4, empty, label_ref + 3 * kLabelSize)) return {};

    const auto replace_target = [&](u32 at, u32 before, u32 after) {
        if (code[at] != 0x47 || Be32(code + at + 1) != before) return false;
        PutBe32(out.data() + code_base + at + 1, after);
        return true;
    };
    // Options wraps through the shortcuts (Controls' Up, Display's Down); Controls through its new last row.
    for (const auto& [at, before, after] : {std::tuple{0xa428u, display, states[6]}, std::tuple{0xa526u, controls, states[4]},
                                           std::tuple{controller_display_up, flight_control, shortcut_state(3)},
                                           std::tuple{flight_control_down, controller_display, shortcut_state(3)}}) {
        if (!replace_target(at, before, after)) return {};
    }

    const auto block = [&](const Code& c) {
        const u32 at = u32(out.size()) - code_base;
        out.insert(out.end(), c.bytes.begin(), c.bytes.end());
        return at;
    };
    const auto here = [&] { return u32(out.size()) - code_base; };
    // Submenus reuse PauseText. Audio only overwrites rows occupied by its own settings.
    Code leave_options;
    for (const auto& shortcut : kOptionsShortcuts)
        if (shortcut.menu == ShortcutMenu::Options) leave_options.Str(empty).Raw({0x09, 0xe0, u8(shortcut.row + 1)}).Pop();
    leave_options.Call(here() + u32(leave_options.bytes.size()), options_exit).End();
    PutBe32(out.data() + options + 0x14, 0x02000000 | block(leave_options));
    const auto focus = [&](u32 row, bool entering, bool in_controls, u32 update_text = 0) {
        Code c;
        if (entering) c.Native(0x6b).Pop();
        if (entering && in_controls) c.Str(select_back_help).Raw({0x09, 0xe0, 0x1d}).Pop();
        if (update_text) c.Call(here() + u32(c.bytes.size()), update_text);
        return block(c.Str(pause_text).Int(entering ? 8 : 9).Str(select_clip(row)).Int(3).Native(0x5a).Pop().End());
    };
    const auto navigate = [&](u32 target) {
        return block(Code().Call(u32(out.size()) - code_base, nav_sound).Goto(target).End());
    };
    for (u32 i = 0; i < std::size(kOptionsShortcuts); ++i) {
        const u32 row = kOptionsShortcuts[i].row;
        const bool in_options = kOptionsShortcuts[i].menu == ShortcutMenu::Options;
        const u32 target = kOpenTabTarget + i * 2;
        const u32 on_select = block(Code().Str(select_sound).Native(0x5c).Pop()
            .Raw({title_flag[0], title_flag[1], title_flag[2], title_flag[3], 0x17, 0, 6})
            .Goto(target).End().Goto(target + 1).End());
        // The parent reference is enough for Goto to enter an appended row. The reserved target keeps it focused.
        const u32 up = in_options ? states[row - 1] : flight_control,
                  down = in_options ? states[(row + 1) % std::size(states)] : controller_display;
        const u32 record[]{0x04000000 | row_size, in_options ? options : controls_page,
                           Be32(blob + (in_options ? display : flight_control) + 0xc),
                           0x01000000 | focus(row, true, !in_options), 0x02000000 | focus(row, false, !in_options),
                           0x03000000 | navigate(up), 0x800000e0, 0xec, 0x03000000 | navigate(down), 0x800000e4, 0xf0,
                           0x03000000 | on_select, 0xe9};
        for (u32 j = 0; j < std::size(record); ++j) PutBe32(out.data() + shortcut_state(i) + 4 + j * 4, record[j]);
    }

    const auto set_text = [](u32 literal, u8 slot) { return Code().Str(literal).Raw({0x09, 0xe0, slot}).Pop(); };
    const auto write_record = [&](u32 state, std::span<const u32> record) {
        for (u32 i = 0; i < record.size(); ++i) PutBe32(out.data() + state + 4 + i * 4, record[i]);
    };
    // A No/Yes row and its refresh child; WriteToggleValue patches the literals of its unfocused and focused values.
    struct ToggleState { u32 state, normal, selected; };
    const auto add_toggle = [&](ToggleRow& row, u32 index, bool enabled) {
        out.resize((out.size() + 3) & ~3u);
        const u32 state = u32(out.size()) - 4;
        row.refresh_state = state + 0x44;
        out.resize(out.size() + 0x44 + 0x10);
        const u32 normal = block(set_text(0, u8(index + 9)).Raw({0x4b}));
        const u32 selected = block(set_text(0, u8(index + 9)).Raw({0x4b}));
        row.value_at = {code_base + normal + 1, code_base + selected + 1};
        WriteToggleValue(out, row, enabled);
        return ToggleState{state, normal, selected};
    };
    const auto write_toggle = [&](const ToggleRow& row, const ToggleState& t, u32 index, u32 parent, u32 kind, u32 target, u32 up, u32 down) {
        const u32 adjust = block(Code().Call(here(), 0x39).Str(lr_sound).Native(0x5c).Pop().Goto(target).End());
        const u32 refresh = block(Code().Call(here(), t.selected).Goto(t.state).End());
        const u32 record[]{0x04000044, parent, kind, 0x01000000 | focus(index, true, false, t.selected),
                           0x02000000 | focus(index, false, false, t.normal),
                           0x03000000 | adjust, 0x800000e6, 0x800000e2, 0x800000ee, 0x800000f2, 0xe9,
                           0x03000000 | up, 0x800000e0, 0xec, 0x03000000 | down, 0x800000e4, 0xf0};
        const u32 refresh_record[]{0x04000010, t.state, kind, 0x01000000 | refresh};
        write_record(t.state, record);
        write_record(row.refresh_state, refresh_record);
    };

    // Reuse Audio's fourth slider and row focus, then the Controller in Background toggle. Give Game Settings an exit
    // handler to hide the bar and clear the toggle's texts on every exit.
    out.resize((out.size() + 3) & ~3u);
    const u32 page_state = u32(out.size()) - 4, vibration_state = page_state + 0x1c;
    vibration_refresh_state = vibration_state + 0x44;
    out.resize(out.size() + 0x1c + 0x44 + 0x10);
    if (!replace_target(0xa491, game_page, page_state) ||
        !replace_target(0xab77, tutorials, vibration_state) ||
        !replace_target(0xac98, tutorials, vibration_state) ||
        !replace_literal(game_label4, empty, vibration_label_at - code_base) ||
        code[game_enter_tail] != 0x47 || Be32(code + game_enter_tail + 1) != tutorials)
        return {};
    for (u32 state : {tutorials, subtitles, language}) {
        if (Be32(blob + state + 8) != game_page) return {};
        PutBe32(out.data() + state + 8, page_state);
    }
    const ToggleState pad = add_toggle(background_pad, pad_row, Extras::ControllerInBackground());
    PutBe32(out.data() + tutorials_up, 0x03000000 | navigate(pad.state));

    Code set_frame;
    set_frame.Str(slider).Int(64).Str(empty).Float(0);
    vibration_frame_at = u32(out.size() + set_frame.bytes.size() + 1);
    set_frame.Float(float(Extras::Vibration()) / kSliderFrameRate).Int(5).Native(0x5a).Pop().Raw({0x4b});
    const u32 set_slider = block(set_frame);
    Code show = set_text(background_pad.label_at - code_base, pad_row + 1);
    show.Call(here() + u32(show.bytes.size()), pad.normal);
    show.Call(here() + u32(show.bytes.size()), set_slider).Str(slider).Int(1).Native(0x58).Pop().Goto(tutorials).Raw({0x4b});
    const u32 show_slider = block(show);
    const Code enter_tail = Code().Call(game_enter_tail, show_slider);
    std::ranges::copy(enter_tail.bytes, out.data() + code_base + game_enter_tail);
    const u32 hide_slider = block(set_text(empty, pad_row + 1).Str(empty).Raw({0x09, 0xe0, pad_row + 9}).Pop()
                                      .Str(slider).Int(1).Native(0x59).Pop().End());
    const u32 adjust_left = block(Code().Goto(kVibrationTarget).End());
    const u32 adjust_right = block(Code().Goto(kVibrationTarget + 1).End());
    const u32 up_from_slider = block(Code().Call(here(), nav_sound).Raw({0x03, 0x00, 0xbb}).Int(1).Raw({0x39, 0x17, 0, 6})
                                        .Goto(language).End().Goto(subtitles).End());
    Code refresh;
    refresh.Str(lr_sound).Native(0x5c).Pop();
    refresh.Call(here() + u32(refresh.bytes.size()), set_slider).Goto(vibration_state).End();
    const u32 refresh_slider = block(refresh);
    const u32 row_kind = Be32(blob + movie_volume + 0xc);
    const u32 game_record[]{0x0400001c, Be32(blob + game_page + 8), Be32(blob + game_page + 0xc),
                            0x0100a916, 0x02000000 | hide_slider, 0x0300aa2c, 0xeb};
    const u32 row_record[]{0x04000044, page_state, row_kind, 0x0100b26f, 0x0200b29d,
                           0x03000000 | adjust_left, 0x800000e6, 0xf2, 0x03000000 | adjust_right, 0x800000e2, 0xee,
                           0x03000000 | up_from_slider, 0x800000e0, 0xec, 0x03000000 | navigate(pad.state), 0x800000e4, 0xf0};
    const u32 refresh_record[]{0x04000010, vibration_state, row_kind, 0x01000000 | refresh_slider};
    write_record(page_state, game_record);
    write_record(vibration_state, row_record);
    write_record(vibration_refresh_state, refresh_record);
    write_toggle(background_pad, pad, pad_row, page_state, row_kind, kBackgroundPadTarget, navigate(vibration_state), navigate(tutorials));

    // Audio has four sliders and an optional language row. Append the toggle after them.
    if (std::memcmp(code + select_clip(mute_row), "menuItem5Select", sizeof("menuItem5Select")) != 0) return {};
    const ToggleState mute = add_toggle(background_mute, mute_row, Libraries::AudioOut::MuteInBackground());
    for (const auto& [at, before] : {std::pair{0xb03cu, audio_language}, std::pair{0xb044u, movie_volume},
                                    std::pair{0xb38au, sfx}, std::pair{0xb4a4u, sfx}}) {
        if (!replace_target(at, before, mute.state)) return {};
    }
    Code enter_audio = set_text(background_mute.label_at - code_base, mute_row + 1);
    enter_audio.Call(here() + u32(enter_audio.bytes.size()), mute.normal);
    enter_audio.Call(here() + u32(enter_audio.bytes.size()), show_page).Raw({0x4b});
    const Code enter_audio_call = Code().Call(audio_enter_call, block(enter_audio));
    std::ranges::copy(enter_audio_call.bytes, out.data() + code_base + audio_enter_call);
    Code leave_audio = set_text(empty, mute_row + 1).Str(empty).Raw({0x09, 0xe0, mute_row + 9}).Pop();
    leave_audio.Call(here() + u32(leave_audio.bytes.size()), audio_exit).End();
    PutBe32(out.data() + audio_page + 0x14, 0x02000000 | block(leave_audio));

    const u32 up_from_mute = block(Code().Call(here(), nav_sound).Raw({0x03, 0x00, 0xbe}).Int(1).Raw({0x39, 0x17, 0, 6})
                                       .Goto(audio_language).End().Goto(movie_volume).End());
    write_toggle(background_mute, mute, mute_row, audio_page, Be32(blob + audio_language + 0xc), kBackgroundMuteTarget,
                 up_from_mute, navigate(sfx));

    // The title's mode: the pause's quit message; Yes quits the application (the reserved Quit target), other modes as before.
    PutBe32(out.data() + code_base + fail_safe_message5 + 1, 0x1177);
    PutBe32(out.data() + code_base + fail_safe_action5 + 1, kTitleQuitMode);
    Code yes;
    yes.Raw({0x03, 0xe0, 0x01, 0x0b, 0xe0, 0x02}).Int(kTitleQuitMode).Raw({0x3f, 0x17, 0, 13}) // this[2][this[1]] == mode
        .Str(quit_sound).Native(0x5c).Pop().Goto(kQuitTarget).End();
    yes.Call(u32(out.size()) - code_base + u32(yes.bytes.size()), yes_code); // its END ends the run
    PutBe32(out.data() + 4 + fail_safe_yes + 0x28, 0x03000000 | block(yes));
    *reinterpret_cast<u32*>(out.data() + 8) = u32(out.size()) - 4;
    *reinterpret_cast<u32*>(out.data() + 0x10) = symbols + label_bytes;
    return out;
}

// 01154C40(script): first-time init copies the template's blob pointer (template + 0x38 -> +8) into script + 0x50.
void PS4_SYSV_ABI Init(u8* script) {
    u8** const slot = reinterpret_cast<u8**>(*reinterpret_cast<u8**>(script + 0x38) + 8);
    u8* const original = *slot;
    u8* replacement = nullptr;
    if (!*reinterpret_cast<u8**>(script + 0x50) && original && *reinterpret_cast<const u32*>(original + 8) == kMainShellSize) {
        if (patched.empty()) {
            patched = Build(original);
            if (!patched.empty()) {
                Cleanup::DetectPlaceholders(PortDirectory().parent_path());
                Cleanup::menu_ready = true;
                WriteRows();
            }
            if (DebugEnabled()) Log(patched.empty() ? "Title menu: script not recognized" : "Title menu: Rehooked and Quit entries added");
        }
        if (!patched.empty()) {
            WriteMainRows(Libraries::SaveData::Dialog::HasContinueSave());
            replacement = patched.data();
        }
    } else if (!*reinterpret_cast<u8**>(script + 0x50) && IsResident(original)) {
        // All resident instances must use the same blob pointer: the VM keys shared variables by it.
        static const bool ready = [original] {
            patched_options = BuildPauseOptions(original);
            if (DebugEnabled()) Log(patched_options.empty() ? "Options menu: script not recognized" : "Options menu: Tools, Cheats and Patches, Help and Remap Controls added");
            return !patched_options.empty();
        }();
        if (ready) replacement = patched_options.data();
    }
    if (replacement) *slot = replacement;
    original_init(script);
    if (replacement) *slot = original; // the template keeps owning its own blob
}
// 01154970(script, state): goes to a state; the reserved targets of the handlers above are host actions instead.
void PS4_SYSV_ABI Goto(u8* script, u32 state) {
    const auto* blob = *reinterpret_cast<const u8* const*>(script + 0x50);
    const bool title_script = blob && blob == patched.data();
    const bool options_script = blob && blob == patched_options.data();
    if (title_script) {
        const bool disabled = Cleanup::videos_disabled.load();
        PutBe32(patched.data() + videos_enable_at, disabled ? 0 : 8);
        if (state == kAfterTrophiesTarget) state = disabled ? kCostumesCheck : kVideosRow;
        if (disabled && (state == kVideosRow || state == kVideoGallery)) state = kTrophiesRow;
    }
    if (title_script && state == kOpenTrophiesTarget) {
        TrophiesUi::Open();
        return;
    }
    if (title_script) {
        if (state == kMainState || state == kLoadState)
            Libraries::SaveData::Dialog::RequestContinue(false);
        if (state == kMainState) {
            const auto depth = *reinterpret_cast<const s8*>(script + 0xb0);
            const auto* state_stack = reinterpret_cast<const u32*>(script + 0x70);
            const bool in_main_menu = depth >= 0 && depth < 16 &&
                std::find(state_stack, state_stack + depth + 1, kMainState) != state_stack + depth + 1;
            if (RefreshContinue(script, in_main_menu)) return;
        }
    }
    if (state == kBrightnessState && (options_script || IsResident(blob))) {
        original_goto(script, state);
        Splash::Reveal();
        return;
    }
    // The Yes/No dialog shows the restart question while one is pending, its own message otherwise.
    const auto set_dialog_message = [](u32 literal) {
        patched_options[kDialogTextAt + 1] = u8(literal >> 8);
        patched_options[kDialogTextAt + 2] = u8(literal);
    };
    if (state == kBackTarget) {
        bool changed = false;
        for (u32 i = 0; i < OptionCount; ++i) changed |= settings[i].index != initial_indices[i];
        if (changed && !patched_options.empty()) {
            const auto depth = *reinterpret_cast<const u8*>(script + 0xb0);
            const auto* stack = reinterpret_cast<const u32*>(script + 0x70);
            restart_return_row = depth < 16 ? stack[depth] : kFirstRow;
            set_dialog_message(restart_label_at - kResidentCodeBase);
            original_goto(script, kRestartConfirmState);
            return;
        }
        if (changed) {
            Config active = initial_config;
            Extras::WriteToConfig(active);
            Configure(active);
            Log("Settings requiring a restart discarded: confirmation dialog unavailable");
        }
        page = 0;
        WriteRows();
        RefreshContinue(script, false);
        original_goto(script, kMainState);
        return;
    }
    if (options_script && state >= kOpenTabTarget && state < kOpenTabTarget + 2 * std::size(kOptionsShortcuts)) {
        const u32 shortcut = state - kOpenTabTarget;
        ControlsUi::Open(kOptionsShortcuts[shortcut / 2].tab, shortcut & 1);
        return;
    }
    if (options_script && (state == kVibrationTarget || state == kVibrationTarget + 1)) {
        const int current = int(Extras::Vibration());
        const int next = std::clamp(current + (state == kVibrationTarget ? -10 : 10), 0, 100);
        if (next != current) {
            Extras::SetVibration(u32(next));
            auto& controllers = *Common::Singleton<Input::GameControllers>::Instance();
            controllers[0]->PreviewVibration();
            PutBe32(patched_options.data() + vibration_frame_at, std::bit_cast<u32>(float(next) / kSliderFrameRate));
            original_goto(script, vibration_refresh_state);
            Extras::Save();
        }
        return;
    }
    if (options_script && (state == kBackgroundMuteTarget || state == kBackgroundPadTarget)) {
        const bool mute = state == kBackgroundMuteTarget;
        const bool enabled = !(mute ? Libraries::AudioOut::MuteInBackground() : Extras::ControllerInBackground());
        if (mute) Libraries::AudioOut::SetMuteInBackground(enabled);
        else Extras::SetControllerInBackground(enabled);
        const ToggleRow& row = mute ? background_mute : background_pad;
        WriteToggleValue(patched_options, row, enabled);
        original_goto(script, row.refresh_state);
        Extras::Save();
        return;
    }
    if (title_script && state == kRestartClosedTarget && restart_return_row) {
        set_dialog_message(kDialogMessage);
        const u32 row = restart_return_row;
        restart_return_row = 0;
        original_goto(script, row);
        return;
    }
    if (options_script && state == kQuitTarget && restart_return_row) {
        if (!Window::RequestSettingsRestart(SelectedConfig())) Log("Cannot request settings restart");
        return;
    }
    if (state == kQuitTarget) {
        // After the confirmation sound.
        SDL_AddTimer(600, [](void*, SDL_TimerID, u32) -> u32 {
            SDL_Event quit{};
            quit.type = SDL_EVENT_QUIT;
            SDL_PushEvent(&quit);
            return 0;
        }, nullptr);
        return;
    }
    if (state == kFirstItemTarget || state == kBeforeNewGameTarget) {
        original_goto(script, continue_available ? kContinueState : state == kFirstItemTarget ? kNewGameState : kQuitState);
        return;
    }
    if (state == kContinueTarget) {
        if (RefreshContinue(script, true)) return;
        Libraries::SaveData::Dialog::RequestContinue(true);
        original_goto(script, kContinueState); // leaves a finished attempt: a goto to the current state enters nothing
        original_goto(script, kContinueLoadState);
        return;
    }
    if (state == kRefreshContinueTarget) {
        Libraries::SaveData::Dialog::RequestContinue(false);
        RefreshContinue(script, true);
        return;
    }
    if (state >> 16 == kMoveTarget >> 16) {
        u32 row = state >> 4 & 15;
        do row = (row + (state & 1 ? 1 : kRows - 1)) % kRows; while (!Selectable(row));
        original_goto(script, kFirstRow + 0x44 * row);
        return;
    }
    if (state == kPageNextTarget || state >> 16 == kSettingTarget >> 16) {
        const u32 row = state == kPageNextTarget ? kRows - 1 : state >> 4 & 15;
        const bool forward = state == kPageNextTarget || (state & 1);
        if (row == kRows - 1) {
            if (forward && page + 1 < kPageCount) ++page;
            else if (!forward && page > 0) --page;
            WriteRows();
        } else if (row < kRows - 1 && Selectable(row)) {
            const Option option = RowOption(row);
            Setting& setting = settings[option];
            setting.index = (setting.index + (forward ? 1 : u32(setting.values.size()) - 1)) % u32(setting.values.size());
            if (option == DiscordRpc) {
                if (Discord::SetEnabled(setting.index != 0))
                    EmulatorSettings.SetDiscordRPCEnabled(setting.index != 0);
                else
                    setting.index = initial_indices[option];
            }
            if (option >= DiscordImage && option <= DiscordDifficulty)
                Discord::SetDisplay(settings[DiscordImage].index != 0, settings[DiscordTime].index != 0,
                                    settings[DiscordDifficulty].index != 0);
            if (option == Aspect) SetResolutionChoices();
            if (option == Resolution) resolution_choices[settings[Aspect].index] = setting.index;
            // Resolution follows Aspect; Lazy AOT, VRR and Paper White grey out; the upscaler swaps its two rows.
            if (option == Aspect || option == Mechanism || option == DisplayModeOption || option == Hdr || option == UpscalerOption) WriteRows();
            else WriteRow(row);
            // Applied live: no restart.
            const bool toggle = option >= MotionBlur && option <= Bloom;
            if (toggle) Extras::SetEnabled(graphics_toggles[option - MotionBlur], setting.index != 0);
            if (option == DlssPresetOption) Extras::SetPreset(DlssPreset(setting.index));
            if (option == FsrVersionOption) Extras::SetFsrVersion(setting.index ? Gpu::Renderer::FsrVersions()[setting.index - 1].name : "auto");
            if (toggle || (option >= DiscordRpc && option <= DiscordDifficulty) || option == DlssPresetOption || option == FsrVersionOption) {
                initial_indices[option] = setting.index;
                Extras::Save();
            }
            if (DebugEnabled()) Log(std::format("Title menu: {} = {}", setting.label, setting.values[setting.index]));
        }
        return;
    }
    original_goto(script, state);
}
} // namespace TitleMenu

bool IsDumpingOrbs(const u8* script) {
    const u8 depth = script[0xb0];
    return depth < 16 && reinterpret_cast<const u32*>(script + 0x70)[depth] == 0x4e4;
}

// R_UI.WAD's PandoraMenu transfers orbs in DumpOrbs on event 0x64, broadcast once per frame.
void PS4_SYSV_ABI DispatchPowerUpEvent(const u8* script, const u16* event) {
    const auto dispatch = Guest<void(PS4_SYSV_ABI*)(const u8*, const u16*)>(0x154150);
    if (*event != 0x64 || *reinterpret_cast<const u32*>(script + 0x58) != 0x138)
        return dispatch(script, event);

    using Clock = std::chrono::steady_clock;
    static thread_local Clock::time_point previous;
    static thread_local s64 remainder;
    static thread_local const u8* owner;
    const auto* blob = *reinterpret_cast<const u8* const*>(script + 0x50);
    constexpr u32 handler = TitleMenu::kResidentCodeBase + 0x44ce;
    constexpr u8 dump_orbs_tick[]{0x03, 0xe0, 0x56, 0x0b, 0xe0, 0x26, 0x0b, 0x00, 0x94};
    if (!IsDumpingOrbs(script) || !blob || *reinterpret_cast<const u32*>(blob + 8) < handler + sizeof(dump_orbs_tick) ||
        *reinterpret_cast<const u32*>(blob + 0xc) != TitleMenu::kResidentCodeBase - 4 ||
        std::memcmp(blob + handler, dump_orbs_tick, sizeof(dump_orbs_tick))) {
        previous = {};
        return dispatch(script, event);
    }

    constexpr s64 ticks_per_second = 120, ns_per_second = std::nano::den;
    const auto now = Clock::now();
    u32 ticks = 1;
    if (owner == script && previous != Clock::time_point{}) {
        // Keep the fractional tick and cap catch-up at one second after a stall.
        const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(now - previous).count();
        const s64 scaled = remainder + std::clamp<s64>(elapsed, 0, ns_per_second) * ticks_per_second;
        ticks = u32(scaled / ns_per_second);
        remainder = scaled % ns_per_second;
    } else {
        remainder = 0;
    }
    owner = script;
    previous = now;
    for (; ticks != 0; --ticks) {
        dispatch(script, event);
        if (!IsDumpingOrbs(script)) {
            previous = {};
            break;
        }
    }
}
} // namespace

bool RefreshMenuLanguage() { return TitleMenu::RefreshLanguage(); }

void AddTitleMenuHooks(Detours& detours, const Config& config) {
    TitleMenu::Configure(config);
    constexpr u8 shell_init[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x28, 0x49, 0x89, 0xfe};
    constexpr u8 shell_goto[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x68, 0x48, 0x89, 0xfb};
    TitleMenu::original_init = reinterpret_cast<TitleMenu::InitFn>(PrepareTrampoline(0x154c40, shell_init));
    TitleMenu::original_goto = reinterpret_cast<TitleMenu::GotoFn>(PrepareTrampoline(0x154970, shell_goto));
    detours.insert(detours.end(), {{0x154c40, reinterpret_cast<const void*>(TitleMenu::Init)},
                                   {0x154970, reinterpret_cast<const void*>(TitleMenu::Goto)}});
}

void AddPowerUpMenuPatches(Core::Module& eboot, std::vector<MemoryPatch>& patches) {
    // Replace only the call inside BroadcastScriptEvent. Other callers use the original dispatcher.
    constexpr u64 site = 0x15598d, page_size = 0x4000;
    void* page{};
    if (eboot.memory->MapMemory(&page, guest_base, page_size, Core::MemoryProt::CpuReadWrite,
                                Core::MemoryMapFlags::NoFlags, Core::VMAType::System, "gow3 power-up menu"))
        throw std::runtime_error("Map power-up menu stub");
    const auto stub = reinterpret_cast<uintptr_t>(page);
    const s64 distance = s64(stub) - s64(guest_base + site + 5);
    if (!std::in_range<s32>(distance)) throw std::runtime_error("Power-up menu stub out of rel32 range");

    u8 jump[14]{0xff, 0x25}; // jmp [rip+0]
    const auto hook = reinterpret_cast<uintptr_t>(DispatchPowerUpEvent);
    std::memcpy(jump + 6, &hook, sizeof(hook));
    std::memcpy(page, jump, sizeof(jump));
    if (eboot.memory->Protect(stub, page_size, Core::MemoryProt::CpuRead | Core::MemoryProt::CpuExec))
        throw std::runtime_error("Protect power-up menu stub");

    std::vector<u8> call{0xe8, 0, 0, 0, 0};
    const s32 relative = s32(distance);
    std::memcpy(call.data() + 1, &relative, sizeof(relative));
    patches.push_back({site, {0xe8, 0xbe, 0xe7, 0xff, 0xff}, std::move(call)});
}
} // namespace Gow3::Hooks
