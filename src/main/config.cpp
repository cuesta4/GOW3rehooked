// SPDX-License-Identifier: GPL-2.0-or-later
#include "main/config.h"
#include "main/host.h"
#include <algorithm>
#include <charconv>
#include <format>
#include <fstream>
#include <set>
#include <span>
#include <stdexcept>

namespace Gow3 {
namespace {
std::string Trim(std::string_view text) {
    const auto start = text.find_first_not_of(" \t\r\n");
    if (start == text.npos) return {};
    return std::string(text.substr(start, text.find_last_not_of(" \t\r\n") - start + 1));
}

bool Boolean(std::string_view value, bool& out, bool invert = false) {
    if (value != "true" && value != "false") return false;
    out = (value == "true") != invert;
    return true;
}

bool Nits(std::string_view value, unsigned min, unsigned max, unsigned& out) {
    unsigned parsed{};
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), parsed);
    if (error != std::errc{} || end != value.data() + value.size() || parsed < min || parsed > max) return false;
    out = parsed;
    return true;
}

constexpr std::array<std::string_view, 3> DisplayModes{"windowed", "borderless", "fullscreen"};
constexpr std::array<std::string_view, 3> VSyncModes{"fifo", "mailbox", "off"};
constexpr std::array<std::string_view, 8> AntiAliasingModes{"none", "cmaa2", "faaa", "smaa", "smaa_faaa", "dlaa", "dlss", "fsr"};
constexpr std::array<std::string_view, 4> DlssQualityModes{"quality", "balanced", "performance", "ultra_performance"};
constexpr std::array<std::string_view, 5> FsrQualityModes{"quality", "balanced", "performance", "ultra_performance", "native_aa"};
constexpr std::array<std::string_view, 6> DlssPresets{"default", "e", "j", "k", "l", "m"};
constexpr std::array<std::string_view, 2> ScalingFilters{"bilinear", "fsr1"};
constexpr std::array<std::string_view, 2> ShaderModes{"sync", "async"};
constexpr std::array<std::string_view, 2> ShaderMechanisms{"jit", "aot"};
constexpr std::array<std::string_view, 4> PromptStyles{"auto", "playstation", "xbox", "pc"};

template <typename Enum, size_t N>
bool Choice(std::string_view value, Enum& out, const std::array<std::string_view, N>& choices) {
    const auto it = std::ranges::find(choices, value);
    if (it == choices.end()) return false;
    out = static_cast<Enum>(it - choices.begin());
    return true;
}
}

Config LoadConfig(const std::filesystem::path& path) {
    Config config;
    if (!std::filesystem::exists(path)) return config;
    std::ifstream file(path);
    if (!file) { Log("Cannot read config.cfg; using defaults"); return config; }
    std::set<std::string> seen;
    std::string line;
    unsigned number{};
    while (std::getline(file, line)) {
        ++number;
        if (number == 1 && line.starts_with("\xEF\xBB\xBF")) line.erase(0, 3);
        line = Trim(line.substr(0, line.find_first_of("#;")));
        if (line.empty()) continue;
        auto equals = line.find('=');
        if (equals == line.npos) { Log("Invalid config line " + std::to_string(number)); continue; }
        const auto key = Trim(line.substr(0, equals));
        const auto value = Trim(line.substr(equals + 1));
        bool valid{};
        if (!seen.insert(key).second) Log("Duplicate config option: " + key);
        if (key == "resolution") {
            // Retire the two test modes while preserving the selected aspect.
            std::string_view preset = value;
            if (preset == "1904x816") preset = "2560x1080";
            if (preset == "1728x1080") preset = "1920x1200";
            // The 16:9 presets were named by their height.
            constexpr std::pair<std::string_view, std::string_view> renamed[]{
                {"480p", "854x480"}, {"720p", "1280x720"}, {"900p", "1600x900"}, {"1080p", "1920x1080"},
                {"1440p", "2560x1440"}, {"1800p", "3200x1800"}, {"2160p", "3840x2160"}};
            if (const auto old = std::ranges::find(renamed, preset, &std::pair<std::string_view, std::string_view>::first);
                old != std::end(renamed))
                preset = old->second;
            const auto it = std::ranges::find(Resolutions, preset, &Resolution::name);
            if ((valid = it != Resolutions.end())) config.resolution = unsigned(it - Resolutions.begin());
        } else if (key == "fps") {
            const auto it = std::ranges::find_if(FrameRates, [&](const auto& rate) {
                return value == rate.name || value == std::to_string(rate.nominal);
            });
            if ((valid = it != FrameRates.end())) config.fps = it->nominal;
        } else if (key == "anisotropy") {
            unsigned parsed{};
            const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), parsed);
            if ((valid = error == std::errc{} && end == value.data() + value.size() &&
                         std::ranges::find(AnisotropyLevels, parsed) != AnisotropyLevels.end())) config.anisotropy = parsed;
        } else if (key == "msaa") {
            unsigned parsed{};
            const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), parsed);
            if ((valid = error == std::errc{} && end == value.data() + value.size() &&
                         std::ranges::find(MsaaLevels, parsed) != MsaaLevels.end())) config.msaa = parsed;
        } else if (key == "skip_intro") {
            valid = Boolean(value, config.skip_intro);
        } else if (key == "skip_videos") {
            valid = Boolean(value, config.skip_videos);
        } else if (key == "cinematics_4k") {
            valid = Boolean(value, config.cinematics_4k);
        } else if (key == "display_mode") {
            valid = Choice(value, config.display_mode, DisplayModes);
        } else if (key == "vsync") {
            valid = Choice(value, config.vsync, VSyncModes);
        } else if (key == "vrr") {
            valid = Boolean(value, config.vrr);
        } else if (key == "vrr_pacing") {
            bool ignored{};
            valid = Boolean(value, ignored); // compatibility with older config files
        } else if (key == "nvidia_reflex") {
            valid = Boolean(value, config.nvidia_reflex);
        } else if (key == "hdr") {
            valid = Boolean(value, config.hdr);
        } else if (key == "hdr_auto") {
            valid = Boolean(value, config.hdr_auto);
        } else if (key == "hdr_auto_paper_white") {
            valid = Boolean(value, config.hdr_auto_paper_white);
        } else if (key == "hdr_paper_white") {
            valid = Nits(value, 80, 500, config.hdr_paper_white);
        } else if (key == "hdr_peak") {
            valid = Nits(value, 400, 10000, config.hdr_peak);
        } else if (key == "anti_aliasing") {
            valid = Choice(value, config.anti_aliasing, AntiAliasingModes);
        } else if (key == "dlss_quality") {
            valid = Choice(value, config.dlss_quality, DlssQualityModes);
        } else if (key == "fsr_quality") {
            valid = Choice(value, config.fsr_quality, FsrQualityModes);
        } else if (key == "dlss_preset") {
            valid = Choice(value, config.dlss_preset, DlssPresets);
        } else if (key == "fsr_version") {
            if ((valid = !value.empty())) config.fsr_version = value;
        } else if (key == "sharpness") {
            unsigned parsed{};
            const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), parsed);
            if ((valid = error == std::errc{} && end == value.data() + value.size() &&
                         std::ranges::find(SharpnessLevels, parsed) != SharpnessLevels.end())) config.sharpness = parsed;
        } else if (key == "balanced_rage") {
            valid = Boolean(value, config.balanced_rage);
        } else if (key == "cut_combos") {
            valid = Boolean(value, config.cut_combos);
        } else if (key == "cut_specials") {
            valid = Boolean(value, config.cut_specials);
        } else if (key == "cut_blast") {
            valid = Boolean(value, config.cut_blast);
        } else if (key == "cheat_damage_dealt" || key == "cheat_damage_taken") {
            unsigned parsed{};
            const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), parsed);
            if ((valid = error == std::errc{} && end == value.data() + value.size() &&
                         std::ranges::find(DamageScales, parsed) != DamageScales.end()))
                (key == "cheat_damage_dealt" ? config.cheat_damage_dealt : config.cheat_damage_taken) = parsed;
        } else if (key == "scaling_filter") {
            if (value == "none" || value == "nearest") config.scaling_filter = ScalingFilter::Bilinear, valid = true;
            else valid = Choice(value, config.scaling_filter, ScalingFilters);
        } else if (key == "sharpening" || key == "rcas_attenuation" || key == "language") {
            valid = true; // options of the removed launcher, still present in older config files
        } else if (key == "shader_recompilation") {
            valid = Choice(value, config.shader_recompilation, ShaderModes);
        } else if (key == "shader_mechanism") {
            valid = Choice(value, config.shader_mechanism, ShaderMechanisms);
        } else if (key == "lazy_aot") {
            valid = Boolean(value, config.lazy_aot);
        } else if (key == "controller_prompts") {
            valid = Choice(value, config.controller_prompts, PromptStyles);
        } else if (key == "keep_mouse_cursor_hidden") {
            valid = Boolean(value, config.keep_mouse_cursor_hidden);
        } else if (key == "vibration") {
            unsigned parsed{};
            const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), parsed);
            if ((valid = error == std::errc{} && end == value.data() + value.size() && parsed <= 100)) config.vibration = parsed;
        } else if (key == "mute_in_background") {
            valid = Boolean(value, config.mute_in_background);
        } else if (key == "controller_in_background") {
            valid = Boolean(value, config.controller_in_background);
        } else if (key == "cheat_infinite_health") {
            valid = Boolean(value, config.cheat_infinite_health);
        } else if (key == "cheat_infinite_magic") {
            valid = Boolean(value, config.cheat_infinite_magic);
        } else if (key == "cheat_infinite_item") {
            valid = Boolean(value, config.cheat_infinite_item);
        } else if (key == "cheat_infinite_rage") {
            valid = Boolean(value, config.cheat_infinite_rage);
        } else if (key == "cheat_max_red_orbs") {
            valid = Boolean(value, config.cheat_max_red_orbs);
        } else if (key == "cheat_infinite_double_jumps") {
            valid = Boolean(value, config.cheat_infinite_double_jumps);
        } else if (key == "cheat_unlock_chaos") {
            valid = Boolean(value, config.cheat_unlock_chaos);
        } else if (key == "cheat_auto_qte") {
            valid = Boolean(value, config.cheat_auto_qte);
        } else if (key == "motion_blur" || key == "remove_motion_blur") {
            const bool legacy = key == "remove_motion_blur";
            valid = (legacy && seen.contains("motion_blur")) || Boolean(value, config.motion_blur, legacy);
        } else if (key == "depth_of_field" || key == "remove_dof_spartan") {
            const bool legacy = key == "remove_dof_spartan";
            valid = (legacy && seen.contains("depth_of_field")) || Boolean(value, config.depth_of_field, legacy);
        } else if (key == "bloom") {
            valid = Boolean(value, config.bloom);
        } else if (key == "lighter_particles") {
            valid = Boolean(value, config.lighter_particles);
        }
        if (!valid) Log(std::format("Invalid or unsupported config option: {}={}; using default", key, value));
    }
    if (file.bad()) Log("Error reading config.cfg; unspecified options use defaults");
    return config;
}

namespace {
void WriteConfigValues(const std::filesystem::path& path,
                       std::span<const std::pair<std::string_view, std::string>> values) {
    std::string content;
    if (std::filesystem::exists(path)) {
        std::ifstream file(path, std::ios::binary);
        if (!file) throw std::runtime_error("Cannot read config.cfg");
        content.assign(std::istreambuf_iterator<char>(file), {});
        if (file.bad()) throw std::runtime_error("Cannot read config.cfg");
    }
    std::string output;
    std::vector<bool> found(values.size());
    for (size_t start = 0; start < content.size();) {
        const size_t end = content.find('\n', start), next = end == content.npos ? content.size() : end + 1;
        std::string line = content.substr(start, next - start);
        const size_t prefix = start == 0 && line.starts_with("\xEF\xBB\xBF") ? 3 : 0;
        const auto equals = line.find('=', prefix), comment = line.find_first_of("#;", prefix);
        const auto key = equals != line.npos && (comment == line.npos || equals < comment) ? Trim(line.substr(prefix, equals - prefix)) : "";
        const auto it = std::ranges::find(values, key, &std::pair<std::string_view, std::string>::first);
        if (prefix) output.append(line, 0, prefix);
        if (it != values.end()) {
            output += std::string(it->first) + "=" + it->second;
            if (line.ends_with("\r\n")) output += "\r\n";
            else if (line.ends_with('\n')) output += '\n';
            found[size_t(it - values.begin())] = true;
        } else if (key != "remove_motion_blur" && key != "remove_dof_spartan") output.append(line, prefix);
        start = next;
    }
    for (size_t i = 0; i < values.size(); ++i) if (!found[i]) {
        if (!output.empty() && output.back() != '\n') output += '\n';
        output += std::string(values[i].first) + "=" + values[i].second + "\n";
    }
    auto temporary = path;
#ifdef _WIN32
    temporary += L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
#else
    temporary += "." + std::to_string(getpid()) + ".tmp";
#endif
    try {
        std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
        file.write(output.data(), std::streamsize(output.size()));
        file.flush();
        if (!file) throw std::runtime_error("Cannot save config.cfg");
        file.close();
        if (!ReplaceFile(temporary, path))
            throw std::runtime_error(HostError("Save config.cfg"));
    } catch (...) { std::filesystem::remove(temporary); throw; }
}

auto ExtrasValues(const Config& config) {
    const auto flag = [](bool value) { return value ? "true" : "false"; };
    return std::to_array<std::pair<std::string_view, std::string>>({
        {"controller_prompts", std::string(PromptStyles[size_t(config.controller_prompts)])},
        {"keep_mouse_cursor_hidden", flag(config.keep_mouse_cursor_hidden)},
        {"vibration", std::to_string(config.vibration)},
        {"mute_in_background", flag(config.mute_in_background)},
        {"controller_in_background", flag(config.controller_in_background)},
        {"dlss_preset", std::string(DlssPresets[size_t(config.dlss_preset)])},
        {"fsr_version", config.fsr_version},
        {"sharpness", std::to_string(config.sharpness)},
        {"motion_blur", flag(config.motion_blur)},
        {"depth_of_field", flag(config.depth_of_field)},
        {"bloom", flag(config.bloom)},
        {"lighter_particles", flag(config.lighter_particles)},
        {"cheat_infinite_health", flag(config.cheat_infinite_health)},
        {"cheat_infinite_magic", flag(config.cheat_infinite_magic)},
        {"cheat_infinite_item", flag(config.cheat_infinite_item)},
        {"cheat_infinite_rage", flag(config.cheat_infinite_rage)},
        {"cheat_max_red_orbs", flag(config.cheat_max_red_orbs)},
        {"cheat_infinite_double_jumps", flag(config.cheat_infinite_double_jumps)},
        {"cheat_unlock_chaos", flag(config.cheat_unlock_chaos)},
        {"cheat_auto_qte", flag(config.cheat_auto_qte)},
        {"balanced_rage", flag(config.balanced_rage)},
        {"cut_combos", flag(config.cut_combos)},
        {"cut_specials", flag(config.cut_specials)},
        {"cut_blast", flag(config.cut_blast)},
        {"cheat_damage_dealt", std::to_string(config.cheat_damage_dealt)},
        {"cheat_damage_taken", std::to_string(config.cheat_damage_taken)},
    });
}
} // namespace

void SaveMenuConfig(const std::filesystem::path& path, const Config& config) {
    const auto rate = std::ranges::find(FrameRates, config.fps, &FrameRate::nominal);
    if (config.resolution >= Resolutions.size() || rate == FrameRates.end() ||
        std::ranges::find(AnisotropyLevels, config.anisotropy) == AnisotropyLevels.end() ||
        std::ranges::find(MsaaLevels, config.msaa) == MsaaLevels.end() ||
        unsigned(config.display_mode) >= DisplayModes.size() || unsigned(config.vsync) >= VSyncModes.size() ||
        unsigned(config.scaling_filter) >= ScalingFilters.size() || unsigned(config.anti_aliasing) >= AntiAliasingModes.size() ||
        unsigned(config.dlss_quality) >= DlssQualityModes.size() || unsigned(config.fsr_quality) >= FsrQualityModes.size() ||
        unsigned(config.shader_recompilation) >= ShaderModes.size() ||
        unsigned(config.shader_mechanism) >= ShaderMechanisms.size() ||
        unsigned(config.controller_prompts) >= PromptStyles.size() || unsigned(config.dlss_preset) >= DlssPresets.size() ||
        config.vibration > 100 || std::ranges::find(SharpnessLevels, config.sharpness) == SharpnessLevels.end())
        throw std::runtime_error("Invalid menu configuration");
    const auto flag = [](bool value) { return value ? "true" : "false"; };
    std::vector<std::pair<std::string_view, std::string>> values{
        {"resolution", std::string(Resolutions[config.resolution].name)}, {"fps", std::string(rate->name)},
        {"display_mode", std::string(DisplayModes[size_t(config.display_mode)])}, {"vrr", flag(config.vrr)},
        {"vsync", std::string(VSyncModes[size_t(config.vsync)])},
        {"nvidia_reflex", flag(config.nvidia_reflex)}, {"hdr", flag(config.hdr)}, {"hdr_auto", flag(config.hdr_auto)},
        {"hdr_auto_paper_white", flag(config.hdr_auto_paper_white)}, {"hdr_paper_white", std::to_string(config.hdr_paper_white)}, {"hdr_peak", std::to_string(config.hdr_peak)},
        {"msaa", std::to_string(config.msaa)}, {"anisotropy", std::to_string(config.anisotropy)},
        {"anti_aliasing", std::string(AntiAliasingModes[size_t(config.anti_aliasing)])},
        {"dlss_quality", std::string(DlssQualityModes[size_t(config.dlss_quality)])},
        {"fsr_quality", std::string(FsrQualityModes[size_t(config.fsr_quality)])}, {"scaling_filter", std::string(ScalingFilters[size_t(config.scaling_filter)])},
        {"skip_intro", flag(config.skip_intro)},
        {"skip_videos", flag(config.skip_videos)}, {"cinematics_4k", flag(config.cinematics_4k)},
        {"shader_recompilation", std::string(ShaderModes[size_t(config.shader_recompilation)])},
        {"shader_mechanism", std::string(ShaderMechanisms[size_t(config.shader_mechanism)])}, {"lazy_aot", flag(config.lazy_aot)},
    };
    const auto extras = ExtrasValues(config);
    values.insert(values.end(), extras.begin(), extras.end());
    WriteConfigValues(path, values);
}

void SaveExtrasConfig(const std::filesystem::path& path, const Config& config) {
    if (config.vibration > 100 || unsigned(config.controller_prompts) >= PromptStyles.size() || unsigned(config.dlss_preset) >= DlssPresets.size() ||
        std::ranges::find(SharpnessLevels, config.sharpness) == SharpnessLevels.end())
        throw std::runtime_error("Invalid extras configuration");
    const auto values = ExtrasValues(config);
    WriteConfigValues(path, values);
}
}
