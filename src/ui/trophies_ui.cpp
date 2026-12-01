// SPDX-License-Identifier: GPL-2.0-or-later
#include "ui/trophies_ui.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <fmt/format.h>
#include <string>
#include "ui/gow3_ui_theme.h"
#include "ui/imgui_layer.h"

namespace Gow3::TrophiesUi {
namespace {
using namespace ImGui;
using namespace UI::Theme;
using UI::Tr;

enum class State { Unlocked, Locked, Hidden };
enum class Grade { Bronze, Silver, Gold, Platinum };
struct Trophy {
    int id;
    Grade grade;
    State state;
    std::string name;
};

constexpr const char* grade_names[]{"Bronze", "Silver", "Gold", "Platinum"};
constexpr ImU32 grade_colors[]{IM_COL32(185, 139, 107, 255), IM_COL32(175, 181, 189, 255),
                              GoldBronze, IM_COL32(189, 205, 210, 255)};
constexpr float row_height = 4.45f, row_gap = 0.42f;

bool BackHeld() {
    return IsKeyDown(ImGuiKey_Escape) || IsKeyDown(ImGuiKey_GamepadFaceRight) || IsMouseDown(ImGuiMouseButton_Left);
}

void DrawTrophy(const Trophy& trophy, float unit, ImFont* body, bool selected) {
    const bool unlocked = trophy.state == State::Unlocked, hidden = trophy.state == State::Hidden;
    const ImVec2 lo = GetCursorScreenPos();
    const float width = GetContentRegionAvail().x, height = row_height * unit, pad = 0.75f * unit, box = height - 2.0f * pad;
    const ImVec2 hi = lo + ImVec2{width, height};
    const float edge = std::max(1.0f, unit * 0.065f);
    auto* list = GetWindowDrawList();
    const ImU32 background = selected ? IM_COL32(57, 30, 23, 255) : unlocked ? IM_COL32(34, 28, 23, 255) : IM_COL32(23, 22, 23, 255);
    const ImU32 border = selected ? GoldMuted : unlocked ? IM_COL32(92, 69, 43, 255) : IM_COL32(47, 43, 43, 255);
    list->AddRectFilled(lo, hi, background, 0.18f * unit);
    list->AddRect(lo, hi, border, 0.18f * unit, edge);
    if (selected) list->AddLine(lo + ImVec2{edge, pad}, {lo.x + edge, hi.y - pad}, GoldLight, edge * 2.0f);

    const ImVec2 image = lo + ImVec2{pad, pad};
    list->AddRectFilled(image, image + ImVec2{box, box}, IM_COL32(18, 17, 18, 255), 0.16f * unit);
    list->AddRect(image, image + ImVec2{box, box}, unlocked ? GoldMuted : IM_COL32(78, 70, 66, 255), 0.16f * unit, edge);

    const auto grade = static_cast<size_t>(trophy.grade);
    const char* rarity = Tr(grade_names[grade]);
    const float secondary = unit, title_size = 1.48f * unit;
    const float rarity_width = body->CalcTextSizeA(secondary, FLT_MAX, 0.0f, rarity).x;
    const ImVec2 rarity_at{hi.x - 1.1f * unit - rarity_width, lo.y + (height - secondary) * 0.5f};
    const ImU32 rarity_color = hidden ? TextMuted : grade_colors[grade];
    list->AddCircleFilled(rarity_at + ImVec2{-0.59f * unit, secondary * 0.52f}, 0.12f * unit, rarity_color, 12);
    list->AddText(body, secondary, rarity_at, rarity_color, rarity);
    const float text_x = image.x + box + 1.05f * unit;
    const float text_width = std::max(1.0f, rarity_at.x - text_x - 1.1f * unit);
    const char* name = trophy.name.c_str();
    const float fitted = title_size * std::min(1.0f, text_width / body->CalcTextSizeA(title_size, FLT_MAX, 0.f, name).x);
    const ImU32 name_color = selected || unlocked ? GoldLight : hidden ? TextMuted : TextMain;
    list->AddText(body, fitted, {text_x, lo.y + 0.78f * unit}, name_color, name);
    list->AddText(body, secondary, {text_x, lo.y + 2.65f * unit}, unlocked ? GoldBronze : TextMuted,
                  Tr(unlocked ? "Unlocked" : "Locked"));
    Dummy({width, height});
}

class Browser final : public ImGui::Layer {
public:
    void Open() {
        if (shown.exchange(true)) return;
        ImGui::Core::AcquireGamepadInputCapture();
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
        if (first) {
            // Preview the full list with placeholder names and one example of each state.
            for (int i = 0; i < int(rows.size()); ++i) {
                const Grade grade = i == 0 ? Grade::Platinum : i <= 18 ? Grade::Bronze : i <= 29 ? Grade::Silver : Grade::Gold;
                const State state = i == 0 ? State::Unlocked : i == 31 ? State::Hidden : State::Locked;
                rows[i] = {i, grade, state, state == State::Hidden ? Tr("Hidden Trophy") : fmt::format(fmt::runtime(Tr("Trophy {:02}")), i + 1)};
            }
            Sort();
            selected = 0;
            armed = false;
        }
        if (!armed && !BackHeld() && !IsKeyDown(ImGuiKey_GamepadFaceDown) && !IsKeyDown(ImGuiKey_Enter) &&
            !IsKeyDown(ImGuiKey_KeypadEnter) && !IsKeyDown(ImGuiKey_Space)) armed = true;

        const ImVec2 size = GetIO().DisplaySize;
        const float unit = std::min(size.x / 100.0f, size.y / 56.25f);
        if (unit <= 0.0f) return;
        const float width = 66.0f * unit, margin = (size.x - width) * 0.5f;
        const float footer_y = size.y - 2.65f * unit;
        SetNextWindowPos({0, 0});
        SetNextWindowSize(size);
        PushStyleVar(ImGuiStyleVar_WindowPadding, {margin, 3.5f * unit});
        PushStyleVar(ImGuiStyleVar_ItemSpacing, {0.7f * unit, row_gap * unit});
        PushStyleVar(ImGuiStyleVar_FrameRounding, 0.23f * unit);
        PushStyleVar(ImGuiStyleVar_ScrollbarSize, 0.55f * unit);
        PushStyleColor(ImGuiCol_Button, IM_COL32(43, 35, 30, 255));
        PushStyleColor(ImGuiCol_ButtonHovered, IM_COL32(72, 53, 40, 255));
        PushStyleColor(ImGuiCol_ButtonActive, IM_COL32(93, 66, 45, 255));
        if (Begin("Trophies##TrophyBrowser", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings |
                  ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoNavInputs)) {
            const ImVec2 top = GetCursorScreenPos();
            auto* list = GetWindowDrawList();
            auto* heading = UI::g_font_cinzel ? UI::g_font_cinzel : GetFont();
            auto* body = UI::g_font_body ? UI::g_font_body : GetFont();
            UI::DrawBasaltBackground(list, {0, 0}, size);
            UI::DrawOmegaSymbol(list, top + ImVec2{1.36f * unit, 1.55f * unit}, 1.36f * unit, GoldBronze, 0.0f, false);
            list->AddText(heading, 2.94f * unit, top + ImVec2{3.8f * unit, 0.05f * unit}, GoldLight, Tr("Trophies"));
            UI::DrawGreekMeander(list, top + ImVec2{0, 3.6f * unit}, width, 0.70f * unit, UI::Fade(GoldBronze, 0.67f));

            const float radius = std::max(11.0f, 0.95f * unit), hint_size = std::max(15.0f, 1.06f * unit);
            const float right_edge = margin + width, footer_top = footer_y - radius - 0.45f * unit;
            list->AddLine({margin, footer_top}, {right_edge, footer_top}, UI::Fade(GoldBronze, 0.34f));
            float right = right_edge;
            closing |= UI::DrawFooterHint(list, right, footer_y, radius, UI::PS4Symbol::Circle, Tr("Back"), heading, hint_size, armed);
            const char* sort_action = Tr(by_rarity ? "Sort by name" : "Sort by rarity");
            const bool footer_sort = UI::DrawFooterHint(list, right, footer_y, radius, UI::PS4Symbol::Cross, sort_action, heading, hint_size, armed);
            const float nav_height = radius * 1.7f;
            if (ImGui::Core::GamepadPrompts()) {
                UI::DrawPadGlyph(list, {margin + 0.5f * nav_height, footer_y}, nav_height, UI::PadGlyph::DpadUp);
                UI::DrawPadGlyph(list, {margin + 1.75f * nav_height, footer_y}, nav_height, UI::PadGlyph::DpadDown);
            } else {
                constexpr char keys[] = "↑ / ↓ · W / S";
                UI::DrawKeyCap(list, {margin + 0.5f * UI::KeyCapWidth(keys, nav_height, heading), footer_y}, nav_height, keys, heading);
            }
            SetCursorScreenPos(top + ImVec2{0, 4.9f * unit});

            const bool sort_clicked = Button("##SortTrophies", {2.50f * unit, 2.35f * unit});
            const bool confirm = IsKeyPressed(ImGuiKey_GamepadFaceDown, false) || IsKeyPressed(ImGuiKey_Enter, false) ||
                                 IsKeyPressed(ImGuiKey_KeypadEnter, false) || IsKeyPressed(ImGuiKey_Space, false);
            const bool reordered = armed && !closing && (sort_clicked || footer_sort || confirm);
            if (reordered) {
                const int active_id = rows[selected].id;
                by_rarity = !by_rarity;
                Sort();
                selected = int(std::ranges::find(rows, active_id, &Trophy::id) - rows.begin());
            }
            const ImVec2 center = (GetItemRectMin() + GetItemRectMax()) * 0.5f;
            if (by_rarity) {
                const float r = 0.60f * unit;
                list->AddQuad(center + ImVec2{0, -r}, center + ImVec2{r, 0}, center + ImVec2{0, r}, center + ImVec2{-r, 0},
                              GoldLight, std::max(1.0f, unit * 0.1f));
            } else {
                const float px = 1.46f * unit;
                const ImVec2 extent = heading->CalcTextSizeA(px, FLT_MAX, 0.0f, "A");
                list->AddText(heading, px, center - extent * 0.5f, GoldLight, "A");
            }
            const float stride = (row_height + row_gap) * unit;
            const int whole_rows = std::max(1, int((footer_top - 1.5f * unit - GetCursorScreenPos().y) / stride));
            const float list_height = std::max(1.0f, whole_rows * stride - row_gap * unit);
            if (first || reordered) SetNextWindowScroll({0, std::max(0, selected + 1 - whole_rows) * stride});
            if (BeginChild("##TrophyList", {0, list_height}, ImGuiChildFlags_None, ImGuiWindowFlags_NoNavInputs)) {
                if (armed && !reordered) {
                    const bool up = IsKeyPressed(ImGuiKey_UpArrow) || IsKeyPressed(ImGuiKey_GamepadDpadUp) || IsKeyPressed(ImGuiKey_W);
                    const bool down = IsKeyPressed(ImGuiKey_DownArrow) || IsKeyPressed(ImGuiKey_GamepadDpadDown) || IsKeyPressed(ImGuiKey_S);
                    const int page = int(IsKeyPressed(ImGuiKey_PageDown)) - int(IsKeyPressed(ImGuiKey_PageUp));
                    const int next = std::clamp(selected + int(down) - int(up) + page * whole_rows, 0, int(rows.size()) - 1);
                    if (next != selected) {
                        selected = next;
                        const float top = selected * stride, bottom = top + row_height * unit, scroll = GetScrollY();
                        if (top < scroll) SetScrollY(top);
                        else if (bottom > scroll + list_height) SetScrollY(bottom - list_height);
                    }
                }
                const ImVec2 origin = GetCursorScreenPos();
                const float mouse_y = GetIO().MousePos.y - origin.y;
                if (armed && IsMouseClicked(ImGuiMouseButton_Left) && mouse_y >= 0.0f &&
                    IsMouseHoveringRect(origin, origin + ImVec2{GetContentRegionAvail().x, rows.size() * stride})) {
                    const int hit = int(mouse_y / stride);
                    if (hit < int(rows.size()) && mouse_y - hit * stride < row_height * unit) selected = hit;
                }
                ImGuiListClipper clipper;
                clipper.Begin(int(rows.size()), stride);
                while (clipper.Step()) {
                    for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) DrawTrophy(rows[i], unit, body, i == selected);
                }
            }
            EndChild();
        }
        End();
        PopStyleColor(3);
        PopStyleVar(4);
        closing |= armed && (IsKeyPressed(ImGuiKey_Escape, false) || IsKeyPressed(ImGuiKey_GamepadFaceRight, false));
    }

private:
    void Sort() {
        std::ranges::sort(rows, [this](const Trophy& a, const Trophy& b) {
            if (by_rarity && a.grade != b.grade) return a.grade > b.grade;
            if (!by_rarity && a.name != b.name) return a.name < b.name;
            return a.id < b.id;
        });
    }

    std::array<Trophy, 35> rows{};
    std::atomic<bool> shown{}, opening{};
    int selected{};
    bool armed{}, closing{}, by_rarity{true};
};

Browser browser;
}

void Open() { browser.Open(); }
}
