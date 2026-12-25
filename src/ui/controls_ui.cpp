// SPDX-License-Identifier: GPL-2.0-or-later
#include "controls_ui.h"

#include <imgui.h>
#include <imgui_internal.h>
#include <fmt/format.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

#include "ui/gow3_ui_theme.h"
#include "ui/imgui_core.h"
#include "ui/imgui_layer.h"
#include "ui/imgui_std.h"
#include "ui/translation.h"
#include "input/input_handler.h"
#include "main/host.h"
#include "patches/extras.h"
#include "present/window.h"

namespace Gow3::ControlsUi {
namespace {
using Glyph = UI::PadGlyph;
using UI::Fade;
using UI::Tr;
namespace Theme = UI::Theme;
using namespace ImGui;

// The name of a resting row: under the focused card's white and the gold titles, over the muted reading text.
constexpr ImU32 RestText = IM_COL32(190, 181, 163, 255);

// What the game reads: each action is a PlayStation output of the input config. `fallback` is the controller input bound to
// it by default (empty for the analog directions, which the stick itself drives). The keyboard keys of an output are its
// lines of the config.
struct Action { const char* name; const char* output; const char* fallback; Glyph glyph; const char* section = nullptr; };
constexpr int prompt_selector = 0, dodge_toggle = 1, cursor_toggle = 2, first_binding = 3;
constexpr const char* prompt_names[]{"AUTO", "PLAYSTATION", "XBOX", "PC"};
constexpr Action actions[]{
    {"Controller Prompts", "", "", {}},
    {"SINGLE BUTTON DODGE", "", "", {}},
    {"KEEP MOUSE CURSOR HIDDEN", "", "", {}},
    {"Light Attack", "square", "square", Glyph::Square, "Combat"},
    {"Heavy Attack", "triangle", "triangle", Glyph::Triangle},
    {"Jump", "cross", "cross", Glyph::Cross},
    {"Grab", "circle", "circle", Glyph::Circle},
    {"Block", "l1", "l1", Glyph::L1},
    {"Interact", "r1", "r1", Glyph::R1},
    {"Prepare Item", "l2", "l2", Glyph::L2},
    {"Magic", "r2", "r2", Glyph::R2},
    {"L3", "l3", "l3", Glyph::L3},
    {"R3", "r3", "r3", Glyph::R3},
    {"Pause", "touchpad_right", "back", Glyph::Touchpad, "Menus"},
    {"Power Up Menu", "options", "options", Glyph::Options},
    {"Photo Mode", "touchpad_left", "", {}},
    {"Left Analog Up", "axis_left_y_minus", "", Glyph::StickUp, "Movement"},
    {"Left Analog Down", "axis_left_y_plus", "", Glyph::StickDown},
    {"Left Analog Left", "axis_left_x_minus", "", Glyph::StickLeft},
    {"Left Analog Right", "axis_left_x_plus", "", Glyph::StickRight},
    {"Dodge", "dodge", "", {}, "Dodge"},
    {"Right Analog Up", "axis_right_y_minus", "", Glyph::StickUp},
    {"Right Analog Down", "axis_right_y_plus", "", Glyph::StickDown},
    {"Right Analog Left", "axis_right_x_minus", "", Glyph::StickLeft},
    {"Right Analog Right", "axis_right_x_plus", "", Glyph::StickRight},
    {"D-Pad Up", "pad_up", "pad_up", Glyph::DpadUp, "D-Pad"},
    {"D-Pad Down", "pad_down", "pad_down", Glyph::DpadDown},
    {"D-Pad Left", "pad_left", "pad_left", Glyph::DpadLeft},
    {"D-Pad Right", "pad_right", "pad_right", Glyph::DpadRight},
};
constexpr int action_count = int(std::size(actions));
constexpr int dodge_action = int(std::ranges::find_if(actions, [](const Action& a) {
    return std::string_view(a.output) == "dodge";
}) - actions);

constexpr int photo_action = int(std::ranges::find_if(actions, [](const Action& a) {
    return std::string_view(a.output) == "touchpad_left";
}) - actions);
// Dodge and the photo mode take an input without taking it from the action that has it (most gamepads lack spare buttons).
bool SharesInput(int index) { return index == dodge_action || index == photo_action; }

// The controller inputs a binding can take, by their name in the input config, and the key ImGui reports them as. Xbox and
// PlayStation controllers both arrive as these PlayStation buttons.
struct PadInput { std::string_view token; Glyph glyph; ImGuiKey key; };
constexpr PadInput pad_inputs[]{
    {"cross", Glyph::Cross, ImGuiKey_GamepadFaceDown}, {"circle", Glyph::Circle, ImGuiKey_GamepadFaceRight},
    {"square", Glyph::Square, ImGuiKey_GamepadFaceLeft}, {"triangle", Glyph::Triangle, ImGuiKey_GamepadFaceUp},
    {"l1", Glyph::L1, ImGuiKey_GamepadL1}, {"r1", Glyph::R1, ImGuiKey_GamepadR1},
    {"l2", Glyph::L2, ImGuiKey_GamepadL2}, {"r2", Glyph::R2, ImGuiKey_GamepadR2},
    {"l3", Glyph::L3, ImGuiKey_GamepadL3}, {"r3", Glyph::R3, ImGuiKey_GamepadR3},
    {"options", Glyph::Options, ImGuiKey_GamepadStart}, {"back", Glyph::Touchpad, ImGuiKey_GamepadBack},
    {"pad_up", Glyph::DpadUp, ImGuiKey_GamepadDpadUp}, {"pad_down", Glyph::DpadDown, ImGuiKey_GamepadDpadDown},
    {"pad_left", Glyph::DpadLeft, ImGuiKey_GamepadDpadLeft}, {"pad_right", Glyph::DpadRight, ImGuiKey_GamepadDpadRight},
    {"guide", Glyph::Guide, ImGuiKey_GamepadGuide},
};

// The keyboard keys and mouse buttons a binding can take, by their name in the input config, the key (or mouse button, when
// there is no key) ImGui reports them as and the label of their cap.
struct KeyInput { std::string token; ImGuiKey key; std::string label; int mouse = -1; };
const std::vector<KeyInput>& KeyInputs() {
    static const std::vector<KeyInput> keys = [] {
        std::vector<KeyInput> list;
        list.reserve(106);
        for (int i = 0; i < 26; ++i) list.push_back({std::string(1, char('a' + i)), ImGuiKey(ImGuiKey_A + i), std::string(1, char('A' + i))});
        for (int i = 0; i < 10; ++i) {
            list.push_back({std::to_string(i), ImGuiKey(ImGuiKey_0 + i), std::to_string(i)});
            list.push_back({"kp" + std::to_string(i), ImGuiKey(ImGuiKey_Keypad0 + i), "NUM " + std::to_string(i)});
        }
        for (int i = 1; i <= 12; ++i) list.push_back({"f" + std::to_string(i), ImGuiKey(ImGuiKey_F1 + i - 1), "F" + std::to_string(i)});
        list.insert(list.end(), {
            {"space", ImGuiKey_Space, "SPACE"}, {"enter", ImGuiKey_Enter, "ENTER"}, {"tab", ImGuiKey_Tab, "TAB"},
            {"backspace", ImGuiKey_Backspace, "BACKSPACE"}, {"delete", ImGuiKey_Delete, "DELETE"}, {"insert", ImGuiKey_Insert, "INSERT"},
            {"home", ImGuiKey_Home, "HOME"}, {"end", ImGuiKey_End, "END"}, {"pgup", ImGuiKey_PageUp, "PAGE UP"}, {"pgdown", ImGuiKey_PageDown, "PAGE DOWN"},
            {"up", ImGuiKey_UpArrow, "UP"}, {"down", ImGuiKey_DownArrow, "DOWN"}, {"left", ImGuiKey_LeftArrow, "LEFT"}, {"right", ImGuiKey_RightArrow, "RIGHT"},
            {"lshift", ImGuiKey_LeftShift, "L SHIFT"}, {"rshift", ImGuiKey_RightShift, "R SHIFT"}, {"lctrl", ImGuiKey_LeftCtrl, "L CTRL"},
            {"rctrl", ImGuiKey_RightCtrl, "R CTRL"}, {"lalt", ImGuiKey_LeftAlt, "L ALT"}, {"ralt", ImGuiKey_RightAlt, "R ALT"},
            {"lwin", ImGuiKey_LeftSuper, "L WIN"}, {"rwin", ImGuiKey_RightSuper, "R WIN"}, {"capslock", ImGuiKey_CapsLock, "CAPS LOCK"},
            {"printscreen", ImGuiKey_PrintScreen, "PRINT SCR"}, {"scrolllock", ImGuiKey_ScrollLock, "SCROLL LOCK"}, {"pausebreak", ImGuiKey_Pause, "PAUSE"},
            {"grave", ImGuiKey_GraveAccent, "`"}, {"minus", ImGuiKey_Minus, "-"}, {"equals", ImGuiKey_Equal, "="}, {"lbracket", ImGuiKey_LeftBracket, "["},
            {"rbracket", ImGuiKey_RightBracket, "]"}, {"backslash", ImGuiKey_Backslash, "\\"}, {"semicolon", ImGuiKey_Semicolon, ";"},
            {"apostrophe", ImGuiKey_Apostrophe, "'"}, {"comma", ImGuiKey_Comma, ","}, {"period", ImGuiKey_Period, "."}, {"slash", ImGuiKey_Slash, "/"},
            {"kpperiod", ImGuiKey_KeypadDecimal, "NUM ."}, {"kpslash", ImGuiKey_KeypadDivide, "NUM /"}, {"kpasterisk", ImGuiKey_KeypadMultiply, "NUM *"},
            {"kpminus", ImGuiKey_KeypadSubtract, "NUM -"}, {"kpplus", ImGuiKey_KeypadAdd, "NUM +"}, {"kpenter", ImGuiKey_KeypadEnter, "NUM ENTER"},
            {"kpequals", ImGuiKey_KeypadEqual, "NUM ="},
            {"leftbutton", ImGuiKey_None, "MOUSE 1", ImGuiMouseButton_Left}, {"rightbutton", ImGuiKey_None, "MOUSE 2", ImGuiMouseButton_Right},
            {"middlebutton", ImGuiKey_None, "MOUSE 3", ImGuiMouseButton_Middle}, {"sidebuttonback", ImGuiKey_None, "MOUSE 4", 3}});
        return list;
    }();
    return keys;
}

// The options of the Rehooked menu, by page.
struct Help { const char* section; const char* name; const char* text; bool restart = false; };  // restart: applied by one
constexpr Help help[]{
    {"Display", "Display Mode", "Windowed: a resizable window, opened maximized. Borderless: full screen at the desktop's current resolution and refresh rate. Exclusive: full screen, switching the display to the closest mode that holds the game's resolution, up to the desktop's, at the refresh rate closest to the chosen FPS; with VRR, the highest.", true},
    {"Display", "HDR10", "Maps the game's SDR picture to HDR10 and uses the brightness Windows reports for the display. Needs HDR on for the display.", true},
    {"Display", "Paper White", "How bright the game's white is in HDR10. Auto follows the SDR content brightness set in Windows. Higher values make the whole picture brighter; highlights still stop at the display's peak.", true},
    {"Display", "Frame Rate", "The game runs at 30, 40, 60, 120, 144, 180, 240 or 480 FPS with deltatime. Higher FPS needs more CPU and GPU power.", true},
    {"Display", "VRR", "For G-SYNC and FreeSync displays, in full screen. The display runs at its highest refresh rate and follows the game FPS.", true},
    {"Display", "VSync", "FIFO waits for the display: no tearing, the most input lag. Mailbox also waits, with less lag and extra GPU work. Off does not wait: the least lag, and the picture may tear. A mode your driver lacks falls back to FIFO. Mailbox presents through the desktop, so on Windows it runs Exclusive as borderless.", true},
    {"Display", "NVIDIA Reflex", "Lowers input lag when the GPU is the limit, at a small cost in frame rate and frame pacing. Needs an NVIDIA GPU and driver that support Reflex.", true},
    {"Rendering", "Aspect Ratio", "The shape of the picture.", true},
    {"Rendering", "Resolution", "The output resolution. 1080p is the original. Higher looks sharper and needs more GPU power and video memory. With an upscaler, the 3D scene renders below it and is reconstructed up to it.", true},
    {"Rendering", "Upscaler", "Replaces MSAA and Anti-Aliasing with temporal reconstruction of the 3D scene. DLSS needs an NVIDIA RTX GPU; its library ships in _rehooked_/dlls and without it DLSS turns off. FSR works on most GPUs: on Windows it uses the AMD library in _rehooked_/dlls, on Linux the FSR 3.1 built into the game.", true},
    {"Rendering", "Quality Mode", "How far below the selected resolution the upscaler renders the 3D scene. DLAA and Native AA keep the selected resolution and only anti-alias. Quality renders at two thirds, Balanced at about 58%, Performance at half and Ultra Performance at one third, so each step costs sharpness for frame rate.", true},
    {"Rendering", "Preset", "With DLSS: the NVIDIA model, applied immediately. M and L are the newest and the most stable, and cost much more GPU time on RTX 20 and 30 series cards. K is lighter and sharp, but can show a faint grid in dark areas. J is like K with a little less ghosting and more shimmer. E (CNN) is the older model: the lightest and the softest. Default lets nvngx_dlss.dll choose per quality mode."},
    {"Rendering", "Version", "With FSR: the AMD upscaler version, applied immediately. Auto lets the SDK pick the best your GPU supports. The list shows the versions the SDK offers your GPU."},
    {"Rendering", "Sharpening", "Sharpens the 3D scene before the HUD is drawn, with or without an upscaler; applied immediately. Off keeps the picture as it is. High values can bring out noise and light outlines around edges."},
    {"Rendering", "MSAA", "Smooths jagged edges in the game's own rendering. 2x is the original. 4x is smoother and needs more GPU power and video memory.", true},
    {"Rendering", "Anti-Aliasing", "Smooths jagged edges at different stages. SMAA filters the 3D scene. CMAA2 and Fast Adaptive AA filter the finished image before scaling. SMAA + FAAA combines both stages.", true},
    {"Rendering", "Texture Filtering", "Trilinear is the original. 4x to 16x anisotropic filtering replaces it, keeping textures sharp at steep angles for a small GPU cost.", true},
    {"Rendering", "Scaler", "How the picture is resized when its resolution and the display's differ. Bilinear / Bilinear uses bilinear both ways, the fastest. FSR 1 / Lanczos 2 uses FSR 1 to enlarge and Lanczos 2 to shrink, keeping more detail.", true},
    {"Effects", "Motion Blur", "The game's motion blur while the camera turns. Off keeps the picture sharp and costs a little less GPU."},
    {"Effects", "Depth of Field", "Blurs what is out of focus in cutscenes and close-ups. Off keeps the whole picture sharp and costs a little less GPU."},
    {"Effects", "Bloom", "Adds a glow around bright areas. Off costs a little less GPU. The game's menus keep bloom so their text stays legible."},
    {"Effects", "Lighter Particles", "Renders some particles at half the internal resolution to reduce GPU load. They may look softer, especially with DLSS or FSR."},
    {"Other", "Skip Opening Logos", "Skips the opening logos.", true},
    {"Other", "Skip Videos with X", "Skips any game cutscene when pressing Cross, A or the equivalent keyboard key.", true},
    {"Other", "Shader Mechanism", "AOT prepares the shaders before you play, so stutter is rare; JIT translates each shader the first time it is used, which can stutter. With AOT, JIT still covers what the preparation missed. On the preparation screen, hold Esc or Circle to skip compilation.", true},
    {"Other", "Shader Recompilation", "How shaders are translated during gameplay. Async: no stutter, but an object can appear a moment late. Sync: nothing appears late, but a hitch is possible.", true},
    {"Other", "Lazy AOT", "On: each launch prepares a quarter of the game's shaders, so the first launch is short and all are ready after four. Off: one launch prepares them all. The EBOOT's shaders and the packaged recipes are always prepared in full.", true},
    {"Game Settings", "Vibration", "The strength of the controller's vibration, from 0% (off) to 100% (default)."},
    {"Game Settings", "Controller in Background", "Keeps the controller working while the game's window is in the background."},
    {"Audio", "Silence on Background", "Mutes the game while its window is in the background."},
    {"Controls", "Controller Prompts", "AUTO follows your input method. PlayStation, Xbox and PC force that specific style."},
    {"Controls", "SINGLE BUTTON DODGE", "Adds a Dodge action: press it while moving to evade that way, or at rest to evade backward, instead of flicking the right stick."},
    {"Controls", "KEEP MOUSE CURSOR HIDDEN", "Keeps the cursor hidden in the game window, even while the mouse moves."},
    {"Controls", "Remap Controls", "Two actions cannot be mapped to the same button, except for dodge and Photo Mode."},
    {"Controls", "Screenshot", "Press F12 to save the picture as shown, menus included, as a PNG in _rehooked_/screenshots. With HDR10 on, it is saved in SDR."},
    {"Tools", "Compile shaders", "Schedules an AOT shader preparation for the next launch."},
    {"Tools", "Import saves", "Imports saves from shadPS4 or SpartanPort."},
    {"Tools", "Reset settings", "Restarts with the default Rehooked settings. Saves are kept."},
#ifdef _WIN32
    {"Tools", "Compress game files", "Compresses the game files to free up disk space. You can restore them at any time."},
#endif
    {"Cut Content", "Rage of Sparta cut Moveset", "Restores unused Blade of Olympus moves to the Rage of Sparta: new Square and Triangle strings, flurries when held, L1 guard (cancels normal attacks) with L1+Square/Triangle/Circle/Cross specials, an R2 energy bolt (ground and air), and the R1 Combo Blast finisher at 10+ hits. You must restart the game once after enabling this option to load the new moves.", true},
};
constexpr int help_count = int(std::size(help));

struct ExtraItem {
    const char* name;
    Extras::Toggle toggle;
    const char* meta_key;
    const char* meta_val;
    const char* p1;
    const char* note;
    int damage = -1; // a damage multiplier row (Extras::Damage) instead of a toggle
    const char* section = nullptr; // the heading above the row, when it starts a section
};
constexpr const char* cut_note = "You must restart the game once after enabling this option to load the new moves.";
constexpr ExtraItem extras[]{
    {
        "Rage of Sparta cut Moveset", Extras::Toggle::CutRage, nullptr, nullptr,
        "Restores unused Blade of Olympus moves to the Rage of Sparta: new Square and Triangle strings, flurries when held, L1 guard (cancels normal attacks) with L1+Square/Triangle/Circle/Cross specials, an R2 energy bolt (ground and air), and the R1 Combo Blast finisher at 10+ hits. You must restart the game once after enabling this option to load the new moves.",
        cut_note, -1, "Cut Content",
    },
    {
        "Infinite Health", Extras::Toggle::InfiniteHealth, "Author", "Celogamez",
        "Kratos's health stays full, whatever hits him. Enemies are not affected.",
        "Turning it off does not take back health that was already refilled.",
        -1, "Cheats",
    },
    {
        "Infinite Magic", Extras::Toggle::InfiniteMagic, "Author", "Celogamez",
        "The magic meter stays full, so magic attacks can be used back to back.",
        nullptr,
    },
    {
        "Infinite Item Meter", Extras::Toggle::InfiniteItem, "Author", "Celogamez",
        "The item meter stays full: the Bow of Apollo, the Head of Helios and the Boots of Hermes never run dry.",
        nullptr,
    },
    {
        "Infinite Rage of Sparta", Extras::Toggle::InfiniteRage, "Author", "Celogamez",
        "The Rage of Sparta meter stays full, so the Blade of Olympus can be drawn at any time.",
        nullptr,
    },
    {
        "Max Red Orbs", Extras::Toggle::MaxRedOrbs, "Author", "Celogamez",
        "Red orbs stay at the maximum, so every weapon and magic upgrade can be bought.",
        "Turning it off keeps the orbs you have at that moment.",
    },
    {
        "Infinite Double Jumps", Extras::Toggle::InfiniteDoubleJumps, "Author", "SpartanPort",
        "Kratos can jump again in the air as many times as you like, without landing.",
        "Some gaps can be flown over. Turn it off if a scripted jump behaves oddly.",
    },
    {
        "Unlock Chaos Difficulty", Extras::Toggle::UnlockChaos, "Author", "SpartanPort",
        "Chaos, the hardest difficulty, can be chosen in New Game without finishing the game first.",
        "Turn it on before New Game. It does not change the difficulty of an existing save.",
    },
    {
        "Automatic QTE", Extras::Toggle::AutoQte, "Author", "SpartanPort",
        "Quick-time prompts answer themselves: single presses, repeated presses, holds and stick rotations.",
        nullptr,
    },
    {
        "Balanced Rage of Sparta", Extras::Toggle::BalancedRage, nullptr, nullptr,
        "The Blade of Olympus hits harder than any weapon: its damage multiplier grows from 2.4x to 3.2x with your highest weapon level.",
        "Off keeps the original 1.0x to 1.8x.",
    },
    {
        "Damage Dealt", Extras::Toggle::Count, nullptr, nullptr,
        "Multiplies the damage that enemies take. Off keeps the original damage.",
        "Raised damage can end bosses and scripted fights sooner than the game expects.",
        int(Extras::Damage::Dealt),
    },
    {
        "Damage Taken", Extras::Toggle::Count, nullptr, nullptr,
        "Multiplies the damage that Kratos takes. Off keeps the original damage.",
        "Infinite Health still protects Kratos at any value.",
        int(Extras::Damage::Taken),
    },
};
constexpr int extra_count = int(std::size(extras));
constexpr const char* damage_names[]{"1/4x", "1/2x", "Off", "2x", "5x", "10x"};
static_assert(std::size(damage_names) == DamageScales.size());

int DamageIndex(const ExtraItem& item) {
    return int(std::ranges::find(DamageScales, Extras::DamageScale(Extras::Damage(item.damage))) - DamageScales.begin());
}
bool ItemAvailable(const ExtraItem& item) {
    return item.damage < 0 ? Extras::Available(item.toggle) : Extras::DamageAvailable();
}
bool ItemActive(const ExtraItem& item) {
    return ItemAvailable(item) && (item.damage < 0 ? Extras::Enabled(item.toggle) : Extras::DamageScale(Extras::Damage(item.damage)) != 100);
}
// Left/right steps a multiplier and stops at its ends (wrap: confirm goes round); a toggle goes Off/On.
bool StepItem(const ExtraItem& item, int step, bool wrap = false) {
    if (!ItemAvailable(item)) return false;
    if (item.damage < 0) {
        const bool target = wrap ? !Extras::Enabled(item.toggle) : step > 0;
        if (Extras::Enabled(item.toggle) == target) return false;
        Extras::SetEnabled(item.toggle, target);
        return true;
    }
    const int count = int(DamageScales.size()), from = DamageIndex(item);
    const int to = wrap ? (from + step + count) % count : std::clamp(from + step, 0, count - 1);
    Extras::SetDamageScale(Extras::Damage(item.damage), DamageScales[to]);
    return to != from;
}

std::string Upper(std::string_view text) {
    std::string upper(text);
    for (char& c : upper) c = char(std::toupper(static_cast<unsigned char>(c)));
    return upper;
}

constexpr float kCard = 50.0f; // a card's height at 1080p, before the focus grows it

// Text with the soft shadow of the titles.
void ShadowText(ImDrawList* list, ImFont* font, float size, ImVec2 pos, ImU32 color, const char* text) {
    list->AddText(font, size, pos + ImVec2{1.5f, 1.5f}, IM_COL32(0, 0, 0, 220), text);
    list->AddText(font, size, pos, color, text);
}

// Draws the text wrapped to the width from `pos` down; returns the y below the last line.
float WrapText(ImDrawList* list, ImFont* font, float size, ImVec2 pos, float width, ImU32 color, const char* text) {
    const char* end = text + std::strlen(text);
    for (const char* s = text; s < end;) {
        const char* next = font->CalcWordWrapPosition(size, s, end, width);
        if (next <= s) next = s + 1;
        const char* trim = next;
        while (trim > s && (trim[-1] == ' ' || trim[-1] == '\n')) --trim;
        list->AddText(font, size, pos, color, s, trim);
        pos.y += size * 1.4f;
        for (s = next; s < end && (*s == ' ' || *s == '\n'); ++s) {}
    }
    return pos.y;
}

// A key's cap centered at c, the arrow keys with arrows, at most `max_w` wide; a mouse button as the mouse with it lit; an
// empty token is "none".
void DrawKey(ImDrawList* list, ImVec2 c, float h, float max_w, const std::string& token, ImFont* font) {
    const auto& keys = KeyInputs();
    const auto key = std::ranges::find(keys, token, &KeyInput::token);
    if (key != keys.end() && key->mouse >= 0) return UI::DrawMouseGlyph(list, c, h * 1.1f, key->mouse);
    if (token.empty()) {
        const auto* none = Tr("None");
        const ImVec2 extent = font->CalcTextSizeA(h * 0.5f, FLT_MAX, 0.0f, none);
        return list->AddText(font, h * 0.5f, c - extent * 0.5f, Theme::TextMuted, none);
    }
    const ImVec2 dir = token == "up" ? ImVec2{0, -1} : token == "down" ? ImVec2{0, 1} : token == "left" ? ImVec2{-1, 0} : token == "right" ? ImVec2{1, 0} : ImVec2{0, 0};
    const auto unknown = key == keys.end() ? Upper(token) : std::string{};
    UI::DrawKeyCap(list, c, h, key != keys.end() ? Tr(key->label.c_str()) : unknown.c_str(), font, max_w, dir);
}

bool AnyPadButtonHeld() {
    for (const PadInput& input : pad_inputs)
        if (IsKeyDown(input.key)) return true;
    return false;
}

// Whether a pad button, a key the list navigates with or a mouse button is down.
bool AnyInputHeld() {
    for (const ImGuiKey key : {ImGuiKey_UpArrow, ImGuiKey_DownArrow, ImGuiKey_LeftArrow, ImGuiKey_RightArrow, ImGuiKey_Enter, ImGuiKey_KeypadEnter,
                               ImGuiKey_W, ImGuiKey_A, ImGuiKey_S, ImGuiKey_D, ImGuiKey_Space, ImGuiKey_Escape, ImGuiKey_Tab})
        if (IsKeyDown(key)) return true;
    for (int button = 0; button < 5; ++button)
        if (IsMouseDown(button)) return true;
    return AnyPadButtonHeld();
}

class Screen final : public ImGui::Layer {
public:
    void Open(Tab initial_tab, bool from_title) {
        if (shown.exchange(true)) return;
        opening_tab = initial_tab;
        import_available = from_title;
        ImGui::Core::AcquireGamepadInputCapture(); // the game does not see the pad while this is up
        restart = true;
        AddLayer(this);
    }
    void Draw() override;

private:
    static constexpr int ToolsTab = int(Tab::Tools), ControlsTab = int(Tab::Controls), CheatsTab = int(Tab::Cheats),
                         HelpTab = int(Tab::Help), TabCount = int(Tab::Count);
    enum class Act { None, Close, PrevTab, NextTab, Reassign, Reset, PrevPrompt, NextPrompt, ToggleDodge, ToggleCursor, ToggleExtra, ResetExtras, Compile, Import, ResetSettings, Compress };
    struct Tool { const char* name; const char* text; const char* button; Act action; };
    static constexpr Tool tools[]{
        {"Compile shaders", "Forces shader precompilation on the next restart to prevent stutters.", "Schedule compilation", Act::Compile},
        {"Import saves", "Import saves from SpartanPort or shadPS4 to continue playing here.", "Choose source", Act::Import},
        {"Reset settings", "Resets Rehooked settings. Saves are preserved.", "Reset to defaults", Act::ResetSettings},
#ifdef _WIN32
        {"Compress game files", "Compresses the game files to free up disk space. You can restore them at any time.", "Compress or restore", Act::Compress},
#endif
    };
    struct Layout { float cqw, pad_x, right_edge, pad_y, grid_top, grid_h, left_w, right_x, right_w, footer_y; };
    struct Hint { UI::PS4Symbol symbol; const char* label; Act act; };

    void Start();
    void MoveListFocus();
    void DrawHeader(const Layout& L, ImDrawList* list, ImFont* font);
    Act DrawTools(const Layout& L, ImDrawList* list, ImFont* font);
    Act DrawControls(const Layout& L, ImDrawList* list, ImFont* font);
    void DrawCheats(const Layout& L, ImDrawList* list, ImFont* font);
    void DrawHelp(const Layout& L, ImDrawList* list, ImFont* font);
    void BeginList(const char* id, const Layout& L);
    void EndList();
    float BeginRow(int id, float height, ImRect& bb, bool activate_on_first_click = false);
    ImRect Heading(const char* text, ImFont* font, bool spaced, const char* badge = nullptr);
    void ControlRow(int index, ImFont* font);
    Act PromptStyleRow(ImFont* font);
    void ToggleRow(int index, bool enabled, ImFont* font);
    void CheatsRow(int index, ImFont* font);
    void HelpRow(int index, ImFont* font);
    void DrawCard(ImFont* font, const ImRect& bb, float right, float t, const std::string& name, bool disabled = false);
    ImRect DrawSelectorBox(ImFont* font, const ImRect& bb, float t, const std::string& label, bool available);
    float DrawPaneTitle(const Layout& L, ImDrawList* list, ImFont* font, const char* title);
    Act DrawFooter(const Layout& L, ImDrawList* list, ImFont* font);
    void Bind(int index, std::string_view token);
    void BindKey(int index, const std::string& token);
    void Reset(int index);
    void SetPromptStyle(PromptStyle style);
    void SetDodgeMode(bool enabled);
    void SetKeepMouseCursorHidden(bool enabled);
    bool ControlVisible(int index) const;
    bool ToolAvailable(Act action) const;

    // Where a row puts its card, arrow and the two input boxes (gamepad, then keyboard), from the row's right edge.
    struct Columns { float card_right, pad_min, pad_max, key_min, key_max, glyph_h; };
    Columns ColumnsOf(const ImRect& bb) const {
        Columns c;
        c.glyph_h = kCard * S * 0.52f;
        const float pad_w = UI::PadGlyphWidth(Glyph::Touchpad, c.glyph_h) + 22.0f * S, key_w = pad_w * 1.15f;
        c.key_max = bb.Max.x, c.key_min = c.key_max - key_w, c.pad_max = c.key_min - 10.0f * S, c.pad_min = c.pad_max - pad_w;
        c.card_right = c.pad_min - 36.0f * S; // the arrow sits between the card and the gamepad box
        return c;
    }

    std::atomic<bool> shown{}, restart{};
    Tab opening_tab{Tab::Tools};
    bool import_available{}; // set before publishing the layer
    // Only the drawing thread from here on.
    bool closing{}, armed{}, first{}, pin{}, swallow{}, settings_dirty{}; // swallow: the input that ended a capture is still held
    bool compile_scheduled{};
    bool single_dodge{};
    Act tool_error{Act::None};
    int tab{ToolsTab}, focus[TabCount]{}, scroll_to{-1}, activated{-1}, capturing{-1};
    float S{1.0f};
    ImRect tab_rects[TabCount]{};
    std::string bound[action_count];            // the controller input of each action; empty is the default
    std::vector<std::string> keys[action_count]; // its keyboard keys, in the order of the config
};
Screen screen;

void Screen::Start() {
    closing = false, armed = false, first = true, pin = true, swallow = false, settings_dirty = false;
    tab = int(opening_tab), scroll_to = -1, activated = -1, capturing = -1;
    std::ranges::fill(focus, 0);
    tool_error = Act::None;
    single_dodge = Input::SingleButtonDodge();
    for (int i = first_binding; i < action_count; ++i) {
        bound[i] = Input::ControllerBinding(actions[i].output);
        keys[i] = Input::KeyboardBindings(actions[i].output);
    }
    // Older configs put the keyboard's pause on the touchpad's left half, which the game does not read: it moves to the right.
    const auto pause = std::ranges::find_if(actions, [](const Action& a) { return !std::strcmp(a.output, "touchpad_right"); });
    if (const auto old = Input::KeyboardBindings("touchpad_left"); keys[pause - std::begin(actions)].empty() && !old.empty()) {
        keys[pause - std::begin(actions)] = old;
        Input::SetKeyboardBindings("touchpad_right", old);
        Input::SetKeyboardBindings("touchpad_left", {});
    }
}

void Screen::Bind(int index, std::string_view token) {
    bound[index] = token;
    Input::SetControllerBinding(actions[index].output, token);
}

// A key another action has goes to it from this one's first key (or it is left without), so the two never fire together.
// Dodge and the photo mode share their keys with the other actions.
void Screen::BindKey(int index, const std::string& token) {
    const std::string previous = keys[index].empty() ? std::string{} : keys[index].front();
    for (int k = first_binding; k < action_count && !SharesInput(index); ++k) {
        if (SharesInput(k)) continue;
        const auto at = std::ranges::find(keys[k], token);
        if (k == index || at == keys[k].end()) continue;
        if (previous.empty() || std::ranges::find(keys[k], previous) != keys[k].end()) keys[k].erase(at);
        else *at = previous;
        Input::SetKeyboardBindings(actions[k].output, keys[k]);
    }
    keys[index] = {token};
    Input::SetKeyboardBindings(actions[index].output, keys[index]);
}

// Both columns of the action go back to what a fresh config has.
void Screen::Reset(int index) {
    if (index == prompt_selector) return SetPromptStyle(PromptStyle::Auto);
    if (index == dodge_toggle) return SetDodgeMode(false);
    if (index == cursor_toggle) return SetKeepMouseCursorHidden(false);
    Bind(index, actions[index].fallback);
    auto defaults = Input::DefaultKeyboardBindings(actions[index].output);
    if (index == dodge_action && !defaults.empty()) return BindKey(index, defaults.front());
    keys[index] = std::move(defaults);
    Input::SetKeyboardBindings(actions[index].output, keys[index]);
}

bool Screen::ControlVisible(int index) const {
    return index != dodge_action || single_dodge;
}

void Screen::SetPromptStyle(PromptStyle style) {
    if (style == ImGui::Core::ControllerPrompts()) return;
    ImGui::Core::SetControllerPrompts(style);
    settings_dirty = true;
}

void Screen::SetDodgeMode(bool enabled) {
    if (enabled == single_dodge) return;
    std::string default_key;
    if (enabled && keys[dodge_action].empty() && (bound[dodge_action].empty() || bound[dodge_action] == "unmapped")) {
        const auto defaults = Input::DefaultKeyboardBindings(actions[dodge_action].output);
        // Older configs have no dodge line. Use the default when it is free.
        if (!defaults.empty() && std::ranges::none_of(keys, [&](const auto& row) {
                return std::ranges::find(row, defaults.front()) != row.end();
            }))
            default_key = defaults.front();
    }
    if (!Input::SetSingleButtonDodge(enabled, default_key)) return;
    if (!default_key.empty()) keys[dodge_action] = {std::move(default_key)};
    single_dodge = enabled;
}

void Screen::SetKeepMouseCursorHidden(bool enabled) {
    if (enabled == ImGui::Core::KeepMouseCursorHidden()) return;
    ImGui::Core::SetKeepMouseCursorHidden(enabled);
    settings_dirty = true;
}

void Screen::MoveListFocus() {
    if (!armed || capturing >= 0 || swallow) return;
    const ImGuiIO& io = GetIO();
    if (io.KeyCtrl || io.KeyAlt || io.KeySuper || !IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows)) return;
    const int step = ListNavigationStep();
    if (!step) return;
    constexpr int row_counts[]{int(std::size(tools)), action_count, extra_count, help_count};
    int next = focus[tab];
    do { next = std::clamp(next + step, 0, row_counts[tab] - 1); }
    while (tab == ControlsTab && !ControlVisible(next));
    if (next != focus[tab]) focus[tab] = next, pin = true;
}

// The scroll area of a list: the rows stop short of its scrollbar.
void Screen::BeginList(const char* id, const Layout& L) {
    SetCursorPos({L.pad_x, L.grid_top});
    PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2{16.0f * S, 8.0f * S});
    PushStyleVar(ImGuiStyleVar_ScrollbarSize, std::max(10.0f, 0.85f * L.cqw));
    PushStyleVar(ImGuiStyleVar_ScrollbarRounding, 2.0f);
    PushStyleColor(ImGuiCol_ScrollbarBg, IM_COL32(20, 12, 10, 200));
    PushStyleColor(ImGuiCol_ScrollbarGrab, IM_COL32(131, 102, 57, 230));
    PushStyleColor(ImGuiCol_ScrollbarGrabHovered, IM_COL32(177, 140, 73, 245));
    PushStyleColor(ImGuiCol_ScrollbarGrabActive, Theme::GoldBronze);
    BeginChild(id, {L.left_w, L.grid_h}, ImGuiChildFlags_NavFlattened, ImGuiWindowFlags_NoBackground);
    // The rows' ids belong to this child. While a button is being captured the focus stays where it was, whatever the pad does.
    if (pin || capturing >= 0 || swallow) {
        SetItemCurrentNavFocus(GetID(focus[tab]));
        if (pin) scroll_to = focus[tab];
        pin = false;
    } else if ((tab == CheatsTab || (tab == ControlsTab && focus[tab] < first_binding)) &&
               (IsKeyDown(ImGuiKey_LeftArrow) || IsKeyDown(ImGuiKey_RightArrow) ||
                IsKeyDown(ImGuiKey_GamepadDpadLeft) || IsKeyDown(ImGuiKey_GamepadDpadRight))) {
        NavMoveRequestCancel();
    }
}

void Screen::EndList() {
    EndChild();
    PopStyleColor(4);
    PopStyleVar(3);
}

// Takes the room of a row; returns how much the focus has grown it (0 to 1), or -1 when it is out of sight.
float Screen::BeginRow(int id, float height, ImRect& bb, bool activate_on_first_click) {
    auto& ctx = *GetCurrentContext();
    auto& window = *ctx.CurrentWindow;
    const ImGuiID item = GetID(id);
    bb = ImRect{window.DC.CursorPos, window.DC.CursorPos + ImVec2{GetContentRegionAvail().x - 16.0f * S, height}};
    ItemSize(bb.GetSize());
    if (scroll_to == id) {
        ScrollToRect(&window, bb, ImGuiScrollFlags_KeepVisibleEdgeY | ImGuiScrollFlags_NoScrollParent);
        scroll_to = -1;
    }
    if (!ItemAdd(bb, item)) return -1.0f;

    bool hovered = false, held = false;
    const bool pressed = ButtonBehavior(bb, item, &hovered, &held), free = capturing < 0 && !swallow, nav_here = ctx.NavId == item;
    // The pointer takes the focus only when it moves, and the gamepad's focus follows it, so neither fights the other.
    if (free && hovered && (ctx.IO.MouseDelta.x != 0.0f || ctx.IO.MouseDelta.y != 0.0f)) {
        if (!nav_here) SetFocusID(item, &window);
        focus[tab] = id;
    } else if (free && nav_here) {
        focus[tab] = id;
    }
    if (pressed && free) {
        if (activate_on_first_click || nav_here || focus[tab] == id) activated = id;
        focus[tab] = id;
    }
    const float target = focus[tab] == id ? 1.0f : 0.0f;
    float& amount = *GetStateStorage()->GetFloatRef(item, target);
    amount += (target - amount) * std::min(1.0f, ctx.IO.DeltaTime * 16.0f);
    if (std::abs(target - amount) < 0.01f) amount = target;
    return amount;
}

// Draws the group title and returns the heading's text area across the row.
ImRect Screen::Heading(const char* text, ImFont* font, bool spaced, const char* badge) {
    const ImVec2 pos = GetCurrentWindow()->DC.CursorPos;
    const float width = GetContentRegionAvail().x - 16.0f * S, size = 19.0f * S, top = spaced ? 41.0f * S : 10.0f * S;
    ItemSize(ImVec2{width, top + size * 1.25f + 1.0f * S});
    auto* draw = GetWindowDrawList();
    draw->AddText(font, size, {pos.x + 8.0f * S, pos.y + top}, Theme::GoldBronze, text);
    if (badge && *badge) {
        const float badge_size = 14.0f * S;
        const ImVec2 ext = font->CalcTextSizeA(badge_size, FLT_MAX, 0.0f, badge);
        draw->AddText(font, badge_size, {pos.x + width - 8.0f * S - ext.x, pos.y + top + size * 1.25f - ext.y - 2.0f * S},
                      Theme::GoldMuted, badge);
    }
    return {{pos.x, pos.y + top}, {pos.x + width, pos.y + top + size}};
}

// A row's card, which the focus t grows, from the row's left to `right`, with the name centered in it.
void Screen::DrawCard(ImFont* font, const ImRect& bb, float right, float t, const std::string& name, bool disabled) {
    const float rest = 1.0f - t;
    const ImVec2 min{bb.Min.x + rest * 8.0f * S, bb.Min.y + (6.0f - 4.0f * t) * S};
    const ImVec2 max{right - rest * 8.0f * S, min.y + (kCard + 8.0f * t) * S};
    auto* draw = GetWindowDrawList();
    UI::DrawFocusCard(draw, min, max, t, S);
    float size = (21.0f + 3.0f * t) * S;
    ImVec2 extent = font->CalcTextSizeA(size, FLT_MAX, 0.0f, name.c_str());
    const float max_w = std::max(40.0f * S, (max.x - min.x) - 24.0f * S);
    if (extent.x > max_w) {
        size *= max_w / extent.x;
        extent = font->CalcTextSizeA(size, FLT_MAX, 0.0f, name.c_str());
    }
    const ImVec2 at{(min.x + max.x - extent.x) * 0.5f, (min.y + max.y - extent.y) * 0.5f};
    if (t > 0.0f) draw->AddText(font, size, at + ImVec2{1.0f, 1.0f}, Fade(IM_COL32(0, 0, 0, 200), t), name.c_str());
    const ImU32 base_col = disabled ? IM_COL32(109, 101, 90, 255) : RestText;
    const ImVec4 focus_col = disabled ? ColorConvertU32ToFloat4(IM_COL32(158, 148, 134, 255)) : ImVec4{1, 1, 1, 1};
    draw->AddText(font, size, at, ColorConvertFloat4ToU32(ImLerp(ColorConvertU32ToFloat4(base_col), focus_col, t)), name.c_str());
}

// The pane at the right: its title over a gold line; returns where its text starts.
float Screen::DrawPaneTitle(const Layout& L, ImDrawList* list, ImFont* font, const char* title) {
    const float base_size = std::max(18.0f, 1.45f * L.cqw);
    float size = base_size;
    if (const ImVec2 extent = font->CalcTextSizeA(size, FLT_MAX, 0.0f, title); extent.x > L.right_w) {
        size *= L.right_w / extent.x;
    }
    const float line = L.grid_top + base_size + 0.8f * L.cqw;
    ShadowText(list, font, size, {L.right_x, L.grid_top + (base_size - size) * 0.5f}, Theme::GoldLight, title);
    list->AddLine({L.right_x, line}, {L.right_x + L.right_w, line}, IM_COL32(201, 158, 75, 55), 1.0f);
    return line + 1.2f * L.cqw;
}

// An action, its arrow and the two boxes of the inputs it takes: the gamepad's and the keyboard's, each its own column.
void Screen::ControlRow(int index, ImFont* font) {
    const float base = kCard * S;
    ImRect bb;
    const float t = BeginRow(index, base + 12.0f * S, bb);
    if (t < 0.0f) return;
    auto* draw = GetWindowDrawList();

    const Columns c = ColumnsOf(bb);
    DrawCard(font, bb, c.card_right, t, Tr(actions[index].name));

    // The arrow stays centered between the card's edge and the gamepad box; the focus grows the card and pushes it to the right.
    const float top = bb.Min.y + 6.0f * S, mid_y = top + base * 0.5f, edge = c.card_right - (1.0f - t) * 8.0f * S;
    const float len = 18.0f * S, head = 8.0f * S, x1 = (edge + c.pad_min + len) * 0.5f, x0 = x1 - len;
    for (const auto [color, alpha] : {std::pair{Theme::GoldMuted, 1.0f - t}, std::pair{Theme::GoldLight, t}}) {
        draw->AddLine({x0, mid_y}, {x1 - head * 0.5f, mid_y}, Fade(color, alpha), 2.2f * S);
        draw->AddTriangleFilled({x1, mid_y}, {x1 - head, mid_y - head * 0.62f}, {x1 - head, mid_y + head * 0.62f}, Fade(color, alpha));
    }

    const float pulse = 0.5f + 0.5f * std::sin(static_cast<float>(GetTime()) * 7.5f);
    for (const bool pad : {true, false}) { // waiting for an input, both boxes pulse
        const ImVec2 box_min{pad ? c.pad_min : c.key_min, top}, box_max{pad ? c.pad_max : c.key_max, top + base}, center = (box_min + box_max) * 0.5f;
        if (capturing == index) {
            draw->AddRectFilled(box_min, box_max, Fade(Theme::GoldBronze, 0.10f + 0.28f * pulse), 3.0f * S);
            draw->AddRect(box_min, box_max, Fade(Theme::GoldLight, 0.35f + 0.65f * pulse), 3.0f * S, 0, 2.0f);
            continue;
        }
        draw->AddRectFilled(box_min, box_max, IM_COL32(18, 5, 5, 255), 3.0f * S);
        draw->AddRect(box_min, box_max, Fade(Theme::GoldBronze, 0.35f + 0.4f * t), 3.0f * S, 0, 1.2f);
        if (!pad) {
            DrawKey(draw, center, c.glyph_h, box_max.x - box_min.x - 12.0f * S, keys[index].empty() ? std::string{} : keys[index].front(), font);
            continue;
        }
        const std::string_view token = bound[index].empty() ? std::string_view(actions[index].fallback) : std::string_view(bound[index]);
        if (const auto input = std::ranges::find(pad_inputs, token, &PadInput::token); input != std::end(pad_inputs)) {
            UI::DrawPadGlyph(draw, center, c.glyph_h, input->glyph);
        } else if (token.empty() && !SharesInput(index)) { // the analog directions the stick drives
            UI::DrawPadGlyph(draw, center, c.glyph_h, actions[index].glyph);
        } else { // an input that has no picture
            const std::string name = token.empty() || token == "unmapped" ? "—" : Upper(token);
            const ImVec2 extent = font->CalcTextSizeA(15.0f * S, FLT_MAX, 0.0f, name.c_str());
            draw->AddText(font, 15.0f * S, center - extent * 0.5f, Theme::GoldLight, name.c_str());
        }
    }
}

ImRect Screen::DrawSelectorBox(ImFont* font, const ImRect& bb, float t, const std::string& label, bool available) {
    const ImVec2 min{bb.Max.x - 214.0f * S, bb.Min.y + 6.0f * S}, max{bb.Max.x, min.y + kCard * S};
    auto* draw = GetWindowDrawList();
    DrawCard(font, bb, min.x - 22.0f * S, t, label, !available);
    draw->AddRectFilled(min, max, IM_COL32(18, 5, 5, 255), 3.0f * S);
    draw->AddRect(min, max, Fade(Theme::GoldBronze, available ? 0.35f + 0.40f * t : 0.18f), 3.0f * S, 0, 1.2f);
    return {min, max};
}

Screen::Act Screen::PromptStyleRow(ImFont* font) {
    ImRect bb;
    const float t = BeginRow(prompt_selector, (kCard + 12.0f) * S, bb, true);
    if (t < 0.0f) return Act::None;
    const ImRect box = DrawSelectorBox(font, bb, t, Tr(actions[prompt_selector].name), true);
    const auto style = ImGui::Core::ControllerPrompts();
    const auto hits = UI::DrawChoiceSelector(GetWindowDrawList(), box.Min, box.Max, S, t, Tr(prompt_names[int(style)]),
                                              style != PromptStyle::Auto, true, font);
    if (activated == prompt_selector && IsMouseReleased(ImGuiMouseButton_Left) &&
        ImRect{hits.left_min, hits.left_max}.Contains(GetIO().MousePos)) return Act::PrevPrompt;
    return Act::None;
}

void Screen::ToggleRow(int index, bool enabled, ImFont* font) {
    ImRect bb;
    const float t = BeginRow(index, (kCard + 12.0f) * S, bb, true);
    if (t < 0.0f) return;
    const ImRect box = DrawSelectorBox(font, bb, t, Tr(actions[index].name), true);
    UI::DrawToggleSelector(GetWindowDrawList(), box.Min, box.Max, S, t, enabled, true, font);
}

void Screen::CheatsRow(int index, ImFont* font) {
    ImRect bb;
    const float t = BeginRow(index, (kCard + 12.0f) * S, bb);
    if (t < 0.0f) return;
    auto* draw = GetWindowDrawList();
    const ExtraItem& item = extras[index];
    const bool avail = ItemAvailable(item);

    std::string label = Tr(item.name);
    if (!avail) label += fmt::format(" ({})", Tr("Unavailable"));
    const auto [box_min, box_max] = DrawSelectorBox(font, bb, t, label, avail);

    UI::SelectorHits hits;
    if (item.damage < 0) {
        hits = UI::DrawToggleSelector(draw, box_min, box_max, S, t, ItemActive(item), avail, font);
    } else {
        const char* value = damage_names[DamageIndex(item)];
        hits = UI::DrawChoiceSelector(draw, box_min, box_max, S, t, Tr(value), ItemActive(item), avail, font);
    }
    if (armed && avail && IsMouseClicked(ImGuiMouseButton_Left) && ImRect{box_min, box_max}.Contains(GetIO().MousePos)) {
        focus[tab] = index;
        const bool left = ImRect{hits.left_min, hits.left_max}.Contains(GetIO().MousePos);
        if (StepItem(item, left ? -1 : 1, true)) settings_dirty = true;
        activated = -1;
    }
}

void Screen::DrawCheats(const Layout& L, ImDrawList* list, ImFont* font) {
    BeginList("##CheatsList", L);
    const auto active = std::ranges::count_if(extras, ItemActive);
    const std::string badge = active > 0 ? fmt::format(fmt::runtime(Tr("Active: {}")), active) : std::string{};
    for (int i = 0; i < extra_count; ++i) {
        if (extras[i].section) Heading(Tr(extras[i].section), font, i > 0, i == 0 && !badge.empty() ? badge.c_str() : nullptr);
        CheatsRow(i, font);
    }
    EndList();

    const ExtraItem& entry = extras[std::clamp(focus[CheatsTab], 0, extra_count - 1)];
    float y = DrawPaneTitle(L, list, font, Tr(entry.name));
    const float body = std::max(17.0f, 1.24f * L.cqw);
    auto* text_font = UI::g_font_body ? UI::g_font_body : font;
    y = WrapText(list, text_font, body, {L.right_x, y}, L.right_w, Theme::TextMuted, Tr(entry.p1));
    if (entry.meta_key && entry.meta_val) {
        y += body * 0.55f;
        const float key_size = std::max(12.0f, 0.8f * L.cqw);
        const float val_size = std::max(14.0f, 1.05f * L.cqw);
        const float row_pad = std::max(6.0f, 0.46f * L.cqw);
        const ImU32 sep_col = IM_COL32(201, 158, 75, 31);
        list->AddLine({L.right_x, y}, {L.right_x + L.right_w, y}, sep_col, 1.0f);
        y += row_pad;
        list->AddText(font, key_size, {L.right_x, y + (val_size * 1.2f - key_size) * 0.5f}, Theme::GoldBronze, Tr(entry.meta_key));
        const float val_x = L.right_x + 9.6f * L.cqw;
        const float val_end = WrapText(list, text_font, val_size, {val_x, y}, std::max(60.0f, L.right_w - 9.6f * L.cqw),
                                       IM_COL32(207, 196, 176, 255), entry.meta_val);
        y = std::max(y + key_size * 1.4f, val_end - val_size * 0.25f) + row_pad;
        list->AddLine({L.right_x, y}, {L.right_x + L.right_w, y}, sep_col, 1.0f);
    }
    if (entry.note) {
        y += body * 0.65f;
        const float label_size = std::max(12.0f, 0.8f * L.cqw);
        const float note_size = std::max(15.0f, 1.1f * L.cqw);
        const float indent = 0.9f * L.cqw;
        const float note_top = y;
        list->AddText(font, label_size, {L.right_x + indent, y}, Theme::GoldBronze, Tr("Note"));
        y += label_size * 1.35f;
        y = WrapText(list, text_font, note_size, {L.right_x + indent, y}, std::max(60.0f, L.right_w - indent),
                     IM_COL32(180, 168, 146, 255), Tr(entry.note));
        list->AddLine({L.right_x, note_top}, {L.right_x, y - note_size * 0.35f}, Fade(Theme::GoldBronze, 0.55f),
                      std::max(1.8f, 0.12f * L.cqw));
    }
    y += body * 0.6f;
    WrapText(list, text_font, body, {L.right_x, y}, L.right_w, Theme::TextMuted,
             Tr("Cheats and patches apply as soon as you change them, and stay as you left them for the next launch."));
}

void Screen::HelpRow(int index, ImFont* font) {
    ImRect bb;
    const float t = BeginRow(index, (kCard + 12.0f) * S, bb);
    if (t >= 0.0f) DrawCard(font, bb, bb.Max.x, t, Tr(help[index].name));
}

bool Screen::ToolAvailable(Act action) const {
    return (action != Act::Import || import_available) && (action != Act::Compile || !compile_scheduled);
}

Screen::Act Screen::DrawTools(const Layout& L, ImDrawList* list, ImFont* font) {
    BeginList("##ToolsList", L);
    for (int i = 0; i < int(std::size(tools)); ++i) {
        ImRect row;
        const float t = BeginRow(i, (kCard + 12.0f) * S, row);
        if (t >= 0.0f) DrawCard(font, row, row.Max.x, t, Tr(tools[i].name));
    }
    EndList();

    const Tool& tool = tools[focus[ToolsTab]];
    const bool available = ToolAvailable(tool.action);
    auto* text_font = UI::g_font_body ? UI::g_font_body : font;
    const float body = std::max(17.0f, 1.24f * L.cqw);
    float y = DrawPaneTitle(L, list, font, Tr(tool.name));
    y = WrapText(list, text_font, body, {L.right_x, y}, L.right_w, Theme::TextMuted, Tr(tool.text));

    const float gap = body * 0.8f;
    y += gap;
    list->AddLine({L.right_x, y}, {L.right_edge, y}, Fade(Theme::GoldBronze, 0.23f), S);
    y += gap;

    const char* label = Tr(tool.action == Act::Compile && compile_scheduled ? "Compilation scheduled" : tool.button);
    float size = std::max(16.0f, 1.15f * L.cqw);
    const float padding = 13.0f * S, height = 2.3f * size;
    const float width = font->CalcTextSizeA(size, FLT_MAX, 0.0f, label).x;
    const ImRect button{{L.right_x, y}, {L.right_x + std::min(L.right_w, width + padding * 2.0f), y + height}};
    const ImGuiID id = GetID("##ToolAction");
    bool hovered = false, held = false, pressed = false;
    if (available && ItemAdd(button, id, nullptr, ImGuiItemFlags_NoNav))
        pressed = ButtonBehavior(button, id, &hovered, &held, ImGuiButtonFlags_NoNavFocus);
    list->AddRectFilled(button.Min, button.Max, available ? (hovered || held ? Theme::BloodMid : Theme::BloodDeep) : Theme::BloodTrenchMid, 2.0f * S);
    list->AddRect(button.Min, button.Max, Fade(Theme::GoldBronze, available ? 0.75f : 0.32f), 2.0f * S);
    if (width > button.GetWidth() - padding * 2.0f) size *= std::max(1.0f, button.GetWidth() - padding * 2.0f) / width;
    list->AddText(font, size, {button.Min.x + padding, button.Min.y + (height - size) * 0.5f},
                  available ? Theme::GoldLight : Theme::TextMuted, label);

    const char* note = tool.action == Act::Import && !available ? "Available from the title menu." :
                       tool_error == tool.action ? "Could not complete the action. Try again." : nullptr;
    if (note) WrapText(list, text_font, body, {L.right_x, button.Max.y + gap}, L.right_w, Theme::TextMuted, Tr(note));
    return pressed && armed ? tool.action : Act::None;
}

Screen::Act Screen::DrawControls(const Layout& L, ImDrawList* list, ImFont* font) {
    BeginList("##ControlsList", L);
    Heading(Tr("Controls"), font, false);
    const auto act = PromptStyleRow(font);
    ToggleRow(dodge_toggle, single_dodge, font);
    ToggleRow(cursor_toggle, ImGui::Core::KeepMouseCursorHidden(), font);
    { // the titles of the two columns, over their boxes
        const ImRect heading = Heading(Tr(actions[first_binding].section), font, true);
        const Columns c = ColumnsOf(heading);
        const float base_size = heading.GetHeight();
        auto* draw = GetWindowDrawList();
        struct { const char* name; float min, max, width; } columns[]{
            {Tr("Gamepad"), c.pad_min, c.pad_max, 0.0f}, {Tr("M&K"), c.key_min, c.key_max, 0.0f},
        };
        float fit = 1.0f;
        for (auto& [name, min, max, width] : columns) {
            width = font->CalcTextSizeA(base_size, FLT_MAX, 0.0f, name).x;
            fit = std::min(fit, (max - min - 4.0f * S) / width);
        }
        const float size = base_size * fit;
        const float y = heading.Min.y + (fit < 1.0f ? font->GetFontBaked(base_size)->Ascent - font->GetFontBaked(size)->Ascent : 0.0f);
        for (const auto& [name, min, max, width] : columns) {
            draw->AddText(font, size, {(min + max - width * fit) * 0.5f, y}, Theme::GoldBronze, name);
        }
    }
    for (int i = first_binding; i < action_count; ++i) {
        if (i != first_binding && actions[i].section) Heading(Tr(actions[i].section), font, true);
        if (ControlVisible(i)) ControlRow(i, font);
    }
    EndList();

    const float body = std::max(17.0f, 1.24f * L.cqw);
    auto* text_font = UI::g_font_body ? UI::g_font_body : font;
    const int index = focus[ControlsTab];
    const float y = DrawPaneTitle(L, list, font, Tr(index < first_binding ? actions[index].name : "Remap Controls"));
    const char* detail = index == prompt_selector ? "AUTO follows your input. Select a style to keep showing its prompts."
        : index == dodge_toggle ? "Press Dodge while moving to evade in that direction. At rest, Dodge evades backward."
        : index == cursor_toggle ? "Keeps the cursor hidden in the game window, even while using the mouse. For keyboard and mouse play."
        : "Select an action, then press the controller/keyboard/mouse key you want to map.";
    WrapText(list, text_font, body, {L.right_x, y}, L.right_w, Theme::TextMuted, Tr(detail));
    return act;
}

void Screen::DrawHelp(const Layout& L, ImDrawList* list, ImFont* font) {
    BeginList("##HelpList", L);
    const char* section = nullptr;
    for (int i = 0; i < help_count; ++i) {
        if (!section || std::strcmp(section, help[i].section)) Heading(Tr(help[i].section), font, section != nullptr);
        section = help[i].section;
        HelpRow(i, font);
    }
    EndList();

    const Help& entry = help[std::clamp(focus[HelpTab], 0, help_count - 1)];
    float y = DrawPaneTitle(L, list, font, Tr(entry.name));
    const float body = std::max(17.0f, 1.24f * L.cqw);
    auto* text_font = UI::g_font_body ? UI::g_font_body : font;
    y = WrapText(list, text_font, body, {L.right_x, y}, L.right_w, Theme::TextMuted, Tr(entry.text)) + body * 0.6f;
    if (entry.restart) WrapText(list, text_font, body, {L.right_x, y}, L.right_w, Theme::TextMuted, Tr("Applied when you leave the menu and confirm the restart."));
}

// Omega, title and tabs, with shoulder buttons or Page Up and Page Down.
void Screen::DrawHeader(const Layout& L, ImDrawList* list, ImFont* font) {
    const float omega_r = std::max(16.0f, 1.4f * L.cqw), cy = L.pad_y + omega_r;
    const float pulse = 0.5f + 0.5f * std::sin(static_cast<float>(GetTime()) * 2.1f);
    UI::DrawOmegaSymbol(list, {L.pad_x + omega_r, cy}, omega_r, Theme::GoldBronze, pulse, true);

    const float size = std::max(22.0f, 2.0f * L.cqw), x = L.pad_x + omega_r * 2.0f + 1.2f * L.cqw;
    const auto* title = Tr("Controls and Extras");

    const char* names[TabCount]{Tr("Tools"), Tr("Controls"), Tr("Cheats and Patches"), Tr("Help")};
    const float base_tab_size = std::max(16.0f, 1.5f * L.cqw);
    const float base_glyph_h = base_tab_size * 1.3f, base_cap_h = base_glyph_h * 0.85f;
    // The shoulder buttons that switch the tabs, or Page Up and Page Down.
    const bool pad = ImGui::Core::GamepadPrompts();
    const char* page_up = Tr("PG UP");
    const char* page_down = Tr("PG DN");
    const float base_shoulder = pad ? UI::PadGlyphWidth(Glyph::L1, base_glyph_h)
        : std::max(UI::KeyCapWidth(page_up, base_cap_h, font), UI::KeyCapWidth(page_down, base_cap_h, font));
    float widths[TabCount]{};
    const float base_gap = base_tab_size * 0.75f, base_between = base_tab_size * 1.2f;
    float nav_width = base_shoulder * 2.0f + base_gap * 2.0f + base_between * (TabCount - 1);
    for (int i = 0; i < TabCount; ++i) {
        widths[i] = font->CalcTextSizeA(base_tab_size, FLT_MAX, 0.0f, names[i]).x;
        nav_width += widths[i];
    }
    const float title_width = font->CalcTextSizeA(size, FLT_MAX, 0.0f, title).x;
    const float scale = std::min(1.0f, std::max(1.0f, L.right_edge - x) / (title_width + base_gap + nav_width));
    const float tab_size = base_tab_size * scale, glyph_h = base_glyph_h * scale, cap_h = base_cap_h * scale;
    const float gap = base_gap * scale, between = base_between * scale, shoulder = base_shoulder * scale;
    const auto shoulder_glyph = [&](float x, bool next) {
        if (pad) UI::DrawPadGlyph(list, {x, cy}, glyph_h, next ? Glyph::R1 : Glyph::L1);
        else UI::DrawKeyCap(list, {x, cy}, cap_h, next ? page_down : page_up, font);
    };
    float at = L.right_edge - nav_width * scale;
    const float fitted = size * scale;
    ShadowText(list, font, fitted, {x, cy - fitted * 0.5f}, Theme::GoldLight, title);
    shoulder_glyph(at + shoulder * 0.5f, false);
    at += shoulder + gap;
    for (int i = 0; i < TabCount; ++i) {
        const bool active = tab == i;
        if (active) ShadowText(list, font, tab_size, {at, cy - tab_size * 0.5f}, Theme::GoldLight, names[i]);
        else list->AddText(font, tab_size, {at, cy - tab_size * 0.5f}, Theme::TextMuted, names[i]);
        const float width = widths[i] * scale;
        if (active) list->AddLine({at, cy + tab_size * 0.62f}, {at + width, cy + tab_size * 0.62f}, Theme::GoldBronze, 2.0f);
        tab_rects[i] = ImRect{{at, cy - tab_size * 0.7f}, {at + width, cy + tab_size * 0.8f}};
        at += width + between;
    }
    shoulder_glyph(at - between + gap + shoulder * 0.5f, true);

    const float meander_y = L.pad_y + 3.4f * L.cqw;
    UI::DrawGreekMeander(list, {L.pad_x, meander_y}, L.right_edge - L.pad_x, std::max(10.0f, 1.15f * L.cqw), Theme::GoldBronze, 1.8f);
}

// The buttons that work now, from the right edge inwards; while a button is awaited, what to press instead. Returns the
// action of the one clicked.
Screen::Act Screen::DrawFooter(const Layout& L, ImDrawList* list, ImFont* font) {
    const float radius = std::max(11.0f, 0.95f * L.cqw), size = std::max(15.0f, 1.06f * L.cqw);
    if (capturing >= 0) {
        const float pulse = 0.5f + 0.5f * std::sin(static_cast<float>(GetTime()) * 7.5f);
        const std::string message = fmt::format(fmt::runtime(Tr("Press a button or key for {} · Esc cancels")), Tr(actions[capturing].name));
        list->AddText(font, size, {L.pad_x, L.footer_y - size * 0.55f}, Fade(Theme::GoldLight, 0.55f + 0.45f * pulse), message.c_str());
        return Act::None;
    }
    Hint hints[3];
    int count = 0;
    if (tab == ControlsTab) {
        if (focus[ControlsTab] == prompt_selector) hints[count++] = {UI::PS4Symbol::Cross, Tr("Adjust"), Act::NextPrompt};
        else if (focus[ControlsTab] == dodge_toggle) hints[count++] = {UI::PS4Symbol::Cross, Tr("Toggle"), Act::ToggleDodge};
        else if (focus[ControlsTab] == cursor_toggle) hints[count++] = {UI::PS4Symbol::Cross, Tr("Toggle"), Act::ToggleCursor};
        else hints[count++] = {UI::PS4Symbol::Cross, Tr("Reassign"), Act::Reassign};
        hints[count++] = {UI::PS4Symbol::Triangle, Tr("Reset to defaults"), Act::Reset};
    } else if (tab == CheatsTab) {
        const bool choice = extras[std::clamp(focus[CheatsTab], 0, extra_count - 1)].damage >= 0;
        hints[count++] = {UI::PS4Symbol::Cross, Tr(choice ? "Adjust" : "Toggle"), Act::ToggleExtra};
        hints[count++] = {UI::PS4Symbol::Triangle, Tr("Reset all"), Act::ResetExtras};
    }
    hints[count++] = {UI::PS4Symbol::Circle, Tr("Back"), Act::Close};

    const bool pad = ImGui::Core::GamepadPrompts();
    if (!pad) {
        const char* keys = "↑ / ↓ · W / S";
        const float height = radius * 1.7f;
        UI::DrawKeyCap(list, {L.pad_x + UI::KeyCapWidth(keys, height, font) * 0.5f, L.footer_y}, height, keys, font);
    }
    Act act = Act::None;
    float right = L.right_edge;
    for (int i = count - 1; i >= 0; --i) {
        const Hint& h = hints[i];
        if (UI::DrawFooterHint(list, right, L.footer_y, radius, h.symbol, h.label, font, size, armed)) act = h.act;
    }
    return act;
}

void Screen::Draw() {
    if (restart.exchange(false)) Start();
    if (closing) { // Keep the input that closed this screen from reaching the menu behind it.
        if (AnyInputHeld()) return;
        closing = false;
        ImGui::Core::ReleaseGamepadInputCapture();
        RemoveLayer(this);
        shown = false;
        return;
    }

    const ImGuiIO& io = GetIO();
    Layout L;
    L.cqw = std::min(io.DisplaySize.x / 100.0f, io.DisplaySize.y / 56.25f);
    S = std::max(0.6f, L.cqw / 19.2f);
    // The screen is laid out in 100 cqw of width; a wider display keeps that block centered.
    const float layout_w = std::min(io.DisplaySize.x, 100.0f * L.cqw), layout_x = (io.DisplaySize.x - layout_w) * 0.5f;
    L.pad_x = layout_x + 5.5f * L.cqw;
    L.right_edge = layout_x + layout_w - 5.5f * L.cqw;
    L.pad_y = 3.5f * L.cqw;
    L.grid_top = L.pad_y + 3.4f * L.cqw + std::max(10.0f, 1.15f * L.cqw) + 1.6f * L.cqw;
    L.grid_h = io.DisplaySize.y - L.grid_top - 4.2f * L.cqw;
    L.left_w = 55.0f * L.cqw;
    L.right_x = L.pad_x + L.left_w + 3.2f * L.cqw;
    L.right_w = L.right_edge - L.right_x;
    L.footer_y = io.DisplaySize.y - 2.8f * L.cqw;

    SetNextWindowPos({0, 0});
    SetNextWindowSize(io.DisplaySize);
    SetNextWindowCollapsed(false);
    if (first || !io.NavActive) SetNextWindowFocus();
    first = false;
    PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    PushStyleVar(ImGuiStyleVar_WindowPadding, {0, 0});
    PushStyleColor(ImGuiCol_WindowBg, IM_COL32(0, 0, 0, 0));

    Act act = Act::None;
    if (Begin("Controls and Extras##HelpControls", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus)) {
        auto* list = GetWindowDrawList();
        auto* font = UI::g_font_cinzel ? UI::g_font_cinzel : GetFont();
        UI::DrawBasaltBackground(list, {0, 0}, io.DisplaySize);
        MoveListFocus();
        DrawHeader(L, list, font);
        if (tab == ToolsTab) act = DrawTools(L, list, font);
        else if (tab == ControlsTab) act = DrawControls(L, list, font);
        else if (tab == CheatsTab) DrawCheats(L, list, font);
        else DrawHelp(L, list, font);
        if (const Act footer = DrawFooter(L, list, font); footer != Act::None) act = footer;
    }
    End();
    PopStyleColor();
    PopStyleVar(2);

    // The press that opened the screen must not answer it: input counts once the pad has been let go.
    if (!armed) {
        armed = !AnyPadButtonHeld() && !IsKeyDown(ImGuiKey_Enter) && !IsKeyDown(ImGuiKey_Space);
        activated = -1;
        return;
    }
    // While an input is awaited, and until what ended it is let go, it belongs to the capture: the list's own navigation, the
    // activation of a row and the close of the screen all stay quiet.
    if (capturing >= 0 || swallow) {
        NavMoveRequestCancel();
        activated = -1;
        if (capturing < 0) {
            swallow = AnyInputHeld();
            return;
        }
        const auto finish = [&] { capturing = -1, swallow = true; };
        if (IsKeyPressed(ImGuiKey_Escape, false)) { // the mouse buttons can be bound, so only Escape cancels
            finish();
            return;
        }
        for (const PadInput& input : pad_inputs) {
            if (!IsKeyPressed(input.key, false)) continue;
            // An input another action has takes the one this action leaves, so the two swap instead of both firing.
            // Dodge and the photo mode share their input with the other actions.
            const auto effective = [&](int k) { return bound[k].empty() ? std::string(actions[k].fallback) : bound[k]; };
            const std::string previous = effective(capturing);
            for (int k = first_binding; k < action_count && !SharesInput(capturing); ++k) {
                if (k == capturing || SharesInput(k) || effective(k) != input.token) continue;
                if (!previous.empty()) Bind(k, previous);
            }
            Bind(capturing, input.token);
            finish();
            return;
        }
        for (const KeyInput& input : KeyInputs()) {
            if (input.mouse >= 0 ? !IsMouseClicked(input.mouse) : !IsKeyPressed(input.key, false)) continue;
            BindKey(capturing, input.token);
            finish();
            return;
        }
        return;
    }

    if (IsMouseClicked(ImGuiMouseButton_Left)) {
        for (int i = 0; i < TabCount; ++i)
            if (tab_rects[i].Contains(io.MousePos) && tab != i) tab = i, pin = true;
    }
    const bool confirm = IsKeyPressed(ImGuiKey_GamepadFaceDown, false) || IsKeyPressed(ImGuiKey_Enter, false) ||
                         IsKeyPressed(ImGuiKey_KeypadEnter, false) || IsKeyPressed(ImGuiKey_Space, false);
    if (IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || IsKeyPressed(ImGuiKey_Escape, false)) act = Act::Close; // no repeat: holding Escape after a cancelled capture must not close
    else if (IsKeyPressed(ImGuiKey_GamepadL1, false) || IsKeyPressed(ImGuiKey_PageUp, false)) act = Act::PrevTab;
    else if (IsKeyPressed(ImGuiKey_GamepadR1, false) || IsKeyPressed(ImGuiKey_PageDown, false)) act = Act::NextTab;
    else if (tab == ToolsTab && act == Act::None && confirm) {
        const Act action = tools[focus[ToolsTab]].action;
        if (ToolAvailable(action)) act = action;
    }
    else if (tab == ControlsTab && (IsKeyPressed(ImGuiKey_GamepadFaceUp, false) || IsKeyPressed(ImGuiKey_Insert, false))) act = Act::Reset;
    else if (tab == ControlsTab && act == Act::None) {
        if (focus[ControlsTab] < first_binding) {
            const bool left = IsKeyPressed(ImGuiKey_LeftArrow, false) || IsKeyPressed(ImGuiKey_A, false) ||
                              IsKeyPressed(ImGuiKey_GamepadDpadLeft, false);
            const bool right = IsKeyPressed(ImGuiKey_RightArrow, false) || IsKeyPressed(ImGuiKey_D, false) ||
                               IsKeyPressed(ImGuiKey_GamepadDpadRight, false);
            if (focus[ControlsTab] == prompt_selector) {
                if (left != right) act = left ? Act::PrevPrompt : Act::NextPrompt;
                else if (activated == prompt_selector || confirm) act = Act::NextPrompt;
            } else if (left != right) {
                NavMoveRequestCancel();
                if (focus[ControlsTab] == dodge_toggle) SetDodgeMode(right);
                else SetKeepMouseCursorHidden(right);
            } else if (activated >= 0 || confirm) act = focus[ControlsTab] == dodge_toggle ? Act::ToggleDodge : Act::ToggleCursor;
        } else if (activated >= 0 || confirm) act = Act::Reassign;
    }
    else if (tab == CheatsTab && (IsKeyPressed(ImGuiKey_GamepadFaceUp, false) || IsKeyPressed(ImGuiKey_Insert, false))) act = Act::ResetExtras;
    else if (tab == CheatsTab && act == Act::None) {
        const int idx = std::clamp(focus[CheatsTab], 0, extra_count - 1);
        const ExtraItem& focused = extras[idx];
        const bool horiz_held = IsKeyDown(ImGuiKey_LeftArrow) || IsKeyDown(ImGuiKey_RightArrow) ||
                                IsKeyDown(ImGuiKey_GamepadDpadLeft) || IsKeyDown(ImGuiKey_GamepadDpadRight);
        if (horiz_held) NavMoveRequestCancel();
        const bool step_left = IsKeyPressed(ImGuiKey_LeftArrow, false) || IsKeyPressed(ImGuiKey_A, false) ||
                               IsKeyPressed(ImGuiKey_GamepadDpadLeft, false);
        const bool step_right = IsKeyPressed(ImGuiKey_RightArrow, false) || IsKeyPressed(ImGuiKey_D, false) ||
                                IsKeyPressed(ImGuiKey_GamepadDpadRight, false);
        if (step_left || step_right) {
            if (StepItem(focused, step_right ? 1 : -1)) settings_dirty = true;
        } else if (activated >= 0 || confirm) {
            act = Act::ToggleExtra;
        }
    }
    activated = -1;

    switch (act) {
    case Act::Close:
        if (settings_dirty) {
            Extras::Save();
            settings_dirty = false;
        }
        closing = true;
        break;
    case Act::PrevTab: case Act::NextTab: {
        const int next = std::clamp(tab + (act == Act::NextTab ? 1 : -1), 0, TabCount - 1);
        if (next != tab) tab = next, pin = true;
        break;
    }
    case Act::Reassign: capturing = focus[ControlsTab]; break;
    case Act::Reset: Reset(focus[ControlsTab]); break;
    case Act::PrevPrompt: case Act::NextPrompt: {
        const int count = int(std::size(prompt_names)), step = act == Act::NextPrompt ? 1 : -1;
        SetPromptStyle(PromptStyle((int(ImGui::Core::ControllerPrompts()) + step + count) % count));
        break;
    }
    case Act::ToggleDodge: SetDodgeMode(!single_dodge); break;
    case Act::ToggleCursor: SetKeepMouseCursorHidden(!ImGui::Core::KeepMouseCursorHidden()); break;
    case Act::ToggleExtra: {
        if (StepItem(extras[std::clamp(focus[CheatsTab], 0, extra_count - 1)], 1, true)) settings_dirty = true;
        break;
    }
    case Act::ResetExtras:
        Extras::ResetCheats();
        settings_dirty = true;
        break;
    case Act::Compile:
        compile_scheduled = ScheduleAotBuild();
        tool_error = compile_scheduled ? Act::None : act;
        break;
    case Act::Import: case Act::ResetSettings: case Act::Compress:
        if (act == Act::Import ? Window::RequestSaveImport() : act == Act::Compress ? Window::RequestCompression() : Window::RequestResetSettings()) {
            if (settings_dirty) Extras::Save();
            settings_dirty = false;
            closing = true;
        } else {
            tool_error = act;
        }
        break;
    case Act::None: break;
    }
}
} // namespace

void Open(Tab tab, bool from_title) { screen.Open(tab, from_title); }

std::string KeyLabel(std::string_view token) {
    const auto& keys = KeyInputs();
    const auto key = std::ranges::find(keys, token, &KeyInput::token);
    return key == keys.end() ? std::string{} : key->label;
}
} // namespace Gow3::ControlsUi
