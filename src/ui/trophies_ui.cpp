// SPDX-License-Identifier: GPL-2.0-or-later
#include "ui/trophies_ui.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <string>
#include "ui/game_language.h"
#include "ui/gow3_ui_theme.h"
#include "ui/imgui_layer.h"
#include "ui/imgui_texture.h"
#include "ui/trophies.h"

namespace Gow3::TrophiesUi {
namespace {
using namespace ImGui;
using namespace UI::Theme;
using UI::Tr;
using Trophies::Grade;

enum class State { Unlocked, Locked, Hidden };
struct Trophy {
    int id;
    Grade grade;
    State state;
    std::string name;
};

constexpr const char* grade_names[]{"Bronze", "Silver", "Gold", "Platinum"};
constexpr ImU32 grade_colors[]{IM_COL32(185, 139, 107, 255), IM_COL32(175, 181, 189, 255),
                              GoldBronze, IM_COL32(189, 205, 210, 255)};
constexpr float row_pitch = 4.87f, row_gap = 0.42f, icon_side = 2.70f;

bool BackHeld() {
    return IsKeyDown(ImGuiKey_Escape) || IsKeyDown(ImGuiKey_GamepadFaceRight) || IsMouseDown(ImGuiMouseButton_Left);
}

void DrawTrophy(const Trophy& trophy, const RefCountedTexture& icon, float unit, ImVec2 size, ImFont* heading, ImFont* body, float focus) {
    const bool unlocked = trophy.state == State::Unlocked, hidden = trophy.state == State::Hidden;
    const ImVec2 lo = GetCursorScreenPos();
    const float height = size.y, box = (icon_side + 0.25f) * unit;
    const ImVec2 hi = lo + size;
    auto* list = GetWindowDrawList();
    const ImVec2 inset = ImVec2{0.46f, 0.28f} * (unit * (1.0f - focus));
    UI::DrawFocusCard(list, lo + inset, hi - inset, focus, unit / 19.2f);

    const ImVec2 image = lo + ImVec2{0.95f * unit, (height - box) * 0.5f};
    list->AddRectFilled(image, image + ImVec2{box, box}, IM_COL32(16, 9, 8, 255), 0.16f * unit);
    const auto texture = icon.GetTexture();
    if (texture.im_id._TexData && texture.im_id._TexData->RefCount != 0) {
        const float fit = icon_side * unit / float(std::max(texture.width, texture.height));
        const ImVec2 scale = GetIO().DisplayFramebufferScale;
        const ImVec2 extent{std::max(1.0f, std::round(fit * texture.width * scale.x)) / scale.x,
                            std::max(1.0f, std::round(fit * texture.height * scale.y)) / scale.y};
        ImVec2 start = (image + (ImVec2{box, box} - extent) * 0.5f) * scale;
        start = ImVec2{std::round(start.x), std::round(start.y)} / scale;
        list->AddImage(texture.im_id, start, start + extent, {}, {1.0f, 1.0f},
                       unlocked ? IM_COL32_WHITE : IM_COL32(255, 255, 255, 138));
    }
    const ImU32 image_border = UI::LerpColor(UI::Fade(GoldBronze, unlocked ? 0.59f : 0.27f), GoldLight, focus);
    list->AddRect(image, image + ImVec2{box, box}, image_border, 0.16f * unit, std::max(1.0f, unit * 0.065f));

    const auto grade = static_cast<size_t>(trophy.grade);
    const char* rarity = Tr(grade_names[grade]);
    const float secondary = unit, title_size = (1.48f + 0.07f * focus) * unit;
    const float rarity_width = body->CalcTextSizeA(secondary, FLT_MAX, 0.0f, rarity).x;
    const ImVec2 rarity_at{hi.x - 1.1f * unit - rarity_width, lo.y + (height - secondary) * 0.5f};
    const ImU32 rarity_color = hidden ? TextMuted : grade_colors[grade];
    list->AddCircleFilled(rarity_at + ImVec2{-0.59f * unit, secondary * 0.52f}, 0.12f * unit, rarity_color, 12);
    list->AddText(body, secondary, rarity_at, rarity_color, rarity);
    const float text_x = image.x + box + 1.05f * unit;
    const float text_width = std::max(1.0f, rarity_at.x - text_x - 1.1f * unit);
    const char* name = trophy.name.c_str();
    const float fitted = title_size * std::min(1.0f, text_width / heading->CalcTextSizeA(title_size, FLT_MAX, 0.f, name).x);
    const ImU32 name_color = UI::LerpColor(hidden ? TextMuted : TextMain, IM_COL32(255, 248, 230, 255), focus);
    const float text_gap = 0.24f * unit, text_y = lo.y + (height - fitted - text_gap - secondary) * 0.5f;
    list->AddText(heading, fitted, {text_x, text_y}, name_color, name);
    list->AddText(body, secondary, {text_x, text_y + fitted + text_gap}, unlocked ? GoldBronze : TextMuted,
                  Tr(unlocked ? "Unlocked" : "Locked"));
    Dummy(size);
}

class Browser final : public ImGui::Layer {
public:
    void Open() {
        if (shown.exchange(true)) return;
        ImGui::Core::AcquireGamepadInputCapture();
        for (size_t grade = 0; grade < icon_pngs.size(); ++grade)
            if (icon_pngs[grade].empty()) icon_pngs[grade] = Trophies::ReadIcon(static_cast<Grade>(grade));
        opening = true;
        AddLayer(this);
    }

    void Draw() override {
        if (closing) {
            if (BackHeld()) return;
            closing = false;
            ImGui::Core::ReleaseGamepadInputCapture();
            RemoveLayer(this);
            shown = false;
            return;
        }
        const bool first = opening.exchange(false);
        const auto unlocked = Trophies::UnlockedMask();
        const auto locale = UI::TextLanguage();
        if (unlocked && (first || unlocked != shown_unlocked || locale != shown_language)) {
            shown_language = locale;
            for (int id = 0; id < Trophies::Count; ++id) {
                const auto entry = Trophies::Get(id);
                const bool earned = (*unlocked & (u64{1} << id)) != 0;
                const State state = earned ? State::Unlocked : (entry.hidden ? State::Hidden : State::Locked);
                rows[id] = {id, entry.grade, state, std::string(state == State::Hidden ? Tr("Hidden Trophy") : entry.name)};
            }
            Sort();
        }
        shown_unlocked = unlocked;
        if (first) {
            selected = 0;
            armed = false;
        }
        if (!armed && !BackHeld() && !IsKeyDown(ImGuiKey_GamepadFaceDown) && !IsKeyDown(ImGuiKey_Enter) &&
            !IsKeyDown(ImGuiKey_KeypadEnter) && !IsKeyDown(ImGuiKey_Space)) armed = true;

        const ImVec2 size = GetIO().DisplaySize;
        const float unit = std::min(size.x / 100.0f, size.y / 56.25f);
        if (unit <= 0.0f) return;
        const ImVec2 scale = GetIO().DisplayFramebufferScale;
        UpdateIcons(std::max(1, int(std::round(icon_side * unit * std::max(scale.x, scale.y)))), first);
        const float width = 89.0f * unit, margin = (size.x - width) * 0.5f;
        const float footer_y = size.y - 2.8f * unit, footer_gap = 1.2f * unit;
        const float gap = std::round(row_gap * unit);
        SetNextWindowPos({0, 0});
        SetNextWindowSize(size);
        PushStyleVar(ImGuiStyleVar_WindowPadding, {margin, 3.5f * unit});
        PushStyleVar(ImGuiStyleVar_ItemSpacing, {0.7f * unit, gap});
        PushStyleVar(ImGuiStyleVar_FrameRounding, 0.23f * unit);
        PushStyleVar(ImGuiStyleVar_ScrollbarSize, std::max(7.0f, 0.6f * unit));
        PushStyleVar(ImGuiStyleVar_ScrollbarRounding, 2.0f);
        PushStyleColor(ImGuiCol_ScrollbarBg, IM_COL32(20, 12, 10, 200));
        PushStyleColor(ImGuiCol_ScrollbarGrab, IM_COL32(131, 102, 57, 230));
        PushStyleColor(ImGuiCol_ScrollbarGrabHovered, IM_COL32(177, 140, 73, 245));
        PushStyleColor(ImGuiCol_ScrollbarGrabActive, GoldBronze);
        PushStyleColor(ImGuiCol_Button, IM_COL32(23, 13, 9, 255));
        PushStyleColor(ImGuiCol_ButtonHovered, IM_COL32(43, 22, 14, 255));
        PushStyleColor(ImGuiCol_ButtonActive, IM_COL32(75, 12, 10, 255));
        if (Begin("Trophies##TrophyBrowser", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings |
                  ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoNavInputs)) {
            const ImVec2 top = GetCursorScreenPos();
            auto* list = GetWindowDrawList();
            auto* heading = UI::g_font_cinzel ? UI::g_font_cinzel : GetFont();
            auto* body = UI::g_font_body ? UI::g_font_body : GetFont();
            UI::DrawBasaltBackground(list, {0, 0}, size);
            const float omega_r = std::max(16.0f, 1.4f * unit), title_size = std::max(22.0f, 2.0f * unit);
            const float pulse = 0.5f + 0.5f * std::sin(static_cast<float>(GetTime()) * 2.1f);
            UI::DrawOmegaSymbol(list, top + ImVec2{omega_r, omega_r}, omega_r, GoldBronze, pulse, true);
            list->AddText(heading, title_size, top + ImVec2{2.0f * omega_r + 1.2f * unit, omega_r - title_size * 0.5f}, GoldLight, Tr("Trophies"));
            const float meander_y = top.y + 3.4f * unit, meander_height = std::max(10.0f, 1.15f * unit);
            UI::DrawGreekMeander(list, {top.x, meander_y}, width, meander_height);

            const float radius = std::max(11.0f, 0.95f * unit), hint_size = std::max(15.0f, 1.06f * unit);
            const float right_edge = top.x + width, footer_rule = footer_y - radius - footer_gap;
            list->AddLine({top.x, footer_rule}, {right_edge, footer_rule}, UI::Fade(GoldBronze, 0.29f));
            float right = right_edge;
            closing |= UI::DrawFooterHint(list, right, footer_y, radius, UI::PS4Symbol::Circle, Tr("Back"), heading, hint_size, armed);
            if (!unlocked) {
                list->AddText(body, 1.48f * unit, {top.x, meander_y + meander_height + unit}, TextMuted, Tr("Unavailable"));
            } else {
                const char* sort_action = Tr(by_rarity ? "Sort by name" : "Sort by rarity");
                const bool footer_sort = UI::DrawFooterHint(list, right, footer_y, radius, UI::PS4Symbol::Cross, sort_action, heading, hint_size, armed);
                const float nav_height = radius * 1.7f;
                if (ImGui::Core::GamepadPrompts()) {
                    UI::DrawPadGlyph(list, {top.x + 0.5f * nav_height, footer_y}, nav_height, UI::PadGlyph::DpadUp);
                    UI::DrawPadGlyph(list, {top.x + 1.75f * nav_height, footer_y}, nav_height, UI::PadGlyph::DpadDown);
                } else {
                    constexpr char keys[] = "↑ / ↓ · W / S";
                    UI::DrawKeyCap(list, {top.x + 0.5f * UI::KeyCapWidth(keys, nav_height, heading), footer_y}, nav_height, keys, heading);
                }
                const float sort_width = 2.5f * unit;
                SetCursorScreenPos({right_edge - sort_width, meander_y + meander_height + 0.6f * unit});

                const bool sort_clicked = Button("##SortTrophies", {sort_width, 2.35f * unit});
                const bool confirm = IsKeyPressed(ImGuiKey_GamepadFaceDown, false) || IsKeyPressed(ImGuiKey_Enter, false) ||
                                     IsKeyPressed(ImGuiKey_KeypadEnter, false) || IsKeyPressed(ImGuiKey_Space, false);
                const bool reordered = armed && !closing && (sort_clicked || footer_sort || confirm);
                if (reordered) {
                    const int active_id = rows[selected].id;
                    by_rarity = !by_rarity;
                    Sort();
                    selected = int(std::ranges::find(rows, active_id, &Trophy::id) - rows.begin());
                }
                const ImVec2 sort_min = GetItemRectMin(), sort_max = GetItemRectMax();
                list->AddRect(sort_min, sort_max, UI::Fade(GoldBronze, IsItemHovered() ? 0.8f : 0.33f), 0.23f * unit);
                const ImVec2 center = (sort_min + sort_max) * 0.5f;
                if (by_rarity) {
                    const float r = 0.60f * unit;
                    list->AddQuad(center + ImVec2{0, -r}, center + ImVec2{r, 0}, center + ImVec2{0, r}, center + ImVec2{-r, 0},
                                  GoldLight, std::max(1.0f, unit * 0.1f));
                } else {
                    const float px = 1.46f * unit;
                    const ImVec2 extent = heading->CalcTextSizeA(px, FLT_MAX, 0.0f, "A");
                    list->AddText(heading, px, center - extent * 0.5f, GoldLight, "A");
                }
                // Fit complete rows in integer pixels, keeping their bottom edge a fixed gap from the divider.
                const float list_bottom = std::floor(footer_rule - footer_gap);
                const float available = std::max(1.0f, list_bottom - GetCursorScreenPos().y);
                const int whole_rows = std::max(1, int(std::round((available + gap) / (row_pitch * unit))));
                const float stride = std::max(gap + 1.0f, std::floor((available + gap) / whole_rows));
                const float row_height = stride - gap, list_height = whole_rows * stride - gap;
                SetCursorScreenPos({top.x, list_bottom - list_height});
                if (first || reordered || stride != row_stride) SetNextWindowScroll({0, std::max(0, selected + 1 - whole_rows) * stride});
                row_stride = stride;
                if (BeginChild("##TrophyList", {width, list_height}, ImGuiChildFlags_None, ImGuiWindowFlags_NoNavInputs)) {
                    const ImVec2 row_size{std::max(1.0f, GetContentRegionAvail().x - 16.0f * unit / 19.2f), row_height};
                    if (armed && !reordered) {
                        const bool up = IsKeyPressed(ImGuiKey_UpArrow) || IsKeyPressed(ImGuiKey_GamepadDpadUp) || IsKeyPressed(ImGuiKey_W);
                        const bool down = IsKeyPressed(ImGuiKey_DownArrow) || IsKeyPressed(ImGuiKey_GamepadDpadDown) || IsKeyPressed(ImGuiKey_S);
                        const int page = int(IsKeyPressed(ImGuiKey_PageDown)) - int(IsKeyPressed(ImGuiKey_PageUp));
                        const int next = std::clamp(selected + int(down) - int(up) + page * whole_rows, 0, int(rows.size()) - 1);
                        if (next != selected) {
                            selected = next;
                            const float top = selected * stride, bottom = top + row_height, scroll = GetScrollY();
                            if (top < scroll) SetScrollY(top);
                            else if (bottom > scroll + list_height) SetScrollY(bottom - list_height);
                        }
                    }
                    const ImVec2 origin = GetCursorScreenPos();
                    const float mouse_y = GetIO().MousePos.y - origin.y;
                    if (armed && IsMouseClicked(ImGuiMouseButton_Left) && mouse_y >= 0.0f &&
                        IsMouseHoveringRect(origin, origin + ImVec2{row_size.x, rows.size() * stride})) {
                        const int hit = int(mouse_y / stride);
                        if (hit < int(rows.size()) && mouse_y - hit * stride < row_height) selected = hit;
                    }
                    const float step = first ? 1.0f : std::min(1.0f, GetIO().DeltaTime * 16.0f);
                    const int active_id = rows[selected].id;
                    for (int id = 0; id < int(row_focus.size()); ++id) {
                        const float target = id == active_id ? 1.0f : 0.0f;
                        float& focus = row_focus[id];
                        focus = std::lerp(focus, target, step);
                        if (std::abs(target - focus) < 0.01f) focus = target;
                    }
                    ImGuiListClipper clipper;
                    clipper.Begin(int(rows.size()), stride);
                    while (clipper.Step()) {
                        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                            const Trophy& trophy = rows[i];
                            DrawTrophy(trophy, icons[static_cast<size_t>(trophy.grade)], unit, row_size, heading, body, row_focus[trophy.id]);
                        }
                    }
                }
                EndChild();
            }
        }
        End();
        PopStyleColor(7);
        PopStyleVar(5);
        closing |= armed && (IsKeyPressed(ImGuiKey_Escape, false) || IsKeyPressed(ImGuiKey_GamepadFaceRight, false));
    }

private:
    void UpdateIcons(int pixels, bool first) {
        for (size_t grade = 0; grade < icons.size(); ++grade) {
            const auto texture = pending_icons[grade].GetTexture();
            if (texture.im_id._TexData && texture.im_id._TexData->RefCount != 0)
                icons[grade] = std::move(pending_icons[grade]);
        }
        // Keep the previous images while the window is being resized.
        if (pixels != requested_pixels) {
            requested_pixels = pixels;
            resize_after = GetTime() + 0.12;
        }
        if (!first && (pixels == icon_pixels || GetTime() < resize_after)) return;
        for (size_t grade = 0; grade < icons.size(); ++grade)
            if (pixels != icon_pixels || (!icons[grade] && !pending_icons[grade]))
                pending_icons[grade] = RefCountedTexture::DecodePngTexture(icon_pngs[grade], pixels);
        icon_pixels = pixels;
    }

    void Sort() {
        std::ranges::sort(rows, [this](const Trophy& a, const Trophy& b) {
            if (by_rarity && a.grade != b.grade) return a.grade > b.grade;
            if (!by_rarity && a.name != b.name) return a.name < b.name;
            return a.id < b.id;
        });
    }

    std::array<Trophy, Trophies::Count> rows{};
    std::array<float, Trophies::Count> row_focus{};
    std::array<std::vector<u8>, std::size(grade_names)> icon_pngs;
    std::array<RefCountedTexture, std::size(grade_names)> icons, pending_icons;
    double resize_after{};
    float row_stride{};
    int requested_pixels{}, icon_pixels{};
    std::optional<u64> shown_unlocked;
    UI::GameLanguage shown_language{};
    std::atomic<bool> shown{}, opening{};
    int selected{};
    bool armed{}, closing{}, by_rarity{true};
};

Browser browser;
}

void Open() { browser.Open(); }
}
