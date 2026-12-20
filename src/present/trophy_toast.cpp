// SPDX-License-Identifier: GPL-2.0-or-later
#include "present/trophy_toast.h"
#include <imgui_internal.h>
#include <algorithm>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <deque>
#include <mutex>
#include <string>
#include <utility>
#include "debug/debug.h"
#include "present/presenter.h"
#include "ui/gow3_ui_theme.h"
#include "ui/imgui_layer.h"
#include "ui/imgui_texture.h"
#include "ui/trophies.h"

namespace Gow3::TrophyToast {
namespace {
using Clock = std::chrono::steady_clock;
constexpr float kFadeIn = 0.30f, kHold = 3.0f, kFadeOut = 0.45f;
constexpr float kDuration = kFadeIn + kHold + kFadeOut;

float Scale(ImVec2 size) {
    return std::min({size.x / 424.0f, size.y / 240.0f,
        std::max(0.65f, std::min(size.x / 1920.0f, size.y / 1080.0f))});
}

int IconPixels(float scale) { return int(std::round(48 * scale - 2 * std::max(1.f, scale))); }

struct Trophy {
    std::string name;
    ImGui::RefCountedTexture icon;
};

void DrawGradient(ImDrawList* list, ImVec2 lo, ImVec2 hi, ImU32 start, ImU32 end,
                  float rounding, bool vertical, ImDrawFlags corners = 0) {
    const int first = list->VtxBuffer.Size;
    list->AddRectFilled(lo, hi, start, rounding, corners);
    ImGui::ShadeVertsLinearColorGradientKeepAlpha(list, first, list->VtxBuffer.Size, lo,
        vertical ? ImVec2{lo.x, hi.y} : ImVec2{hi.x, lo.y}, start, end);
}

void DrawToast(const Trophy& trophy, float alpha) {
    using UI::Fade;
    using namespace UI::Theme;
    const ImVec2 size = ImGui::GetIO().DisplaySize;
    const float scale = Scale(size);
    if (scale <= 0.0f || alpha <= 0.0f) return;

    auto* list = ImGui::GetForegroundDrawList();
    auto* font = UI::g_font_cinzel ? UI::g_font_cinzel : ImGui::GetFont();
    const char* label = UI::Tr("Trophy unlocked");
    const bool has_name = !trophy.name.empty();
    const float label_px = (has_name ? 13.0f : 17.0f) * scale, name_px = 21.0f * scale;
    const float width = 344.0f * scale, pad = 17.0f * scale, box = 48.0f * scale;
    const float text_width = width - 2 * pad - box - 13.0f * scale;
    const float label_h = font->CalcTextSizeA(label_px, FLT_MAX, text_width, label).y;
    const float name_y = label_h + 4.0f * scale;
    const float text_h = has_name ? name_y + font->CalcTextSizeA(name_px, FLT_MAX, text_width, trophy.name.c_str()).y : label_h;
    const float content = std::max(box, text_h);
    const float margin = 36.0f * scale, rounding = 4.0f * scale, rail = 14.0f * scale;
    const float stroke = std::max(1.0f, scale);
    const ImVec2 lo{std::round(size.x - margin - width), std::round(margin)};
    const ImVec2 hi = lo + ImVec2{width, content + 26.0f * scale + rail};
    const float rail_y = hi.y - rail;

    DrawGradient(list, lo, hi, Fade(IM_COL32(42, 14, 11, 245), alpha), Fade(IM_COL32(65, 8, 6, 245), alpha), rounding, true);
    DrawGradient(list, {lo.x, rail_y}, hi, Fade(IM_COL32(125, 84, 45, 120), alpha),
        Fade(IM_COL32(46, 32, 28, 120), alpha), rounding, false, ImDrawFlags_RoundCornersBottom);
    list->AddLine({lo.x + stroke, rail_y}, {hi.x - stroke, rail_y}, Fade(GoldBronze, alpha * 0.27f), stroke);
    UI::DrawGreekMeander(list, {lo.x + pad, rail_y + 3.7f * scale}, width - 2 * pad, 6.6f * scale,
        Fade(GoldBronze, alpha * 0.53f), std::max(0.8f, scale));
    list->AddRect(lo + ImVec2{stroke}, hi - ImVec2{stroke}, Fade(IM_COL32(255, 234, 216, 10), alpha), rounding, stroke);
    list->AddRect(lo, hi, Fade(IM_COL32(189, 165, 121, 96), alpha), rounding, stroke);

    const float center_y = lo.y + 13.0f * scale + content * 0.5f;
    const ImVec2 icon_lo{lo.x + pad, center_y - box * 0.5f};
    const ImVec2 icon_hi = icon_lo + ImVec2{box};
    list->AddRectFilled(icon_lo, icon_hi, Fade(IM_COL32(34, 24, 19, 255), alpha), 2.0f * scale);
    const auto image = trophy.icon.GetTexture();
    // The backend uploads registered textures before drawing, even when their GPU ID is still pending.
    if (image.im_id._TexData && image.im_id._TexData->RefCount != 0) {
        const float fit = IconPixels(scale) / float(std::max(image.width, image.height));
        const ImVec2 extent{std::round(fit * image.width), std::round(fit * image.height)};
        const ImVec2 start = ImFloor((icon_lo + icon_hi - extent) * 0.5f + ImVec2{.5f});
        list->AddImage(image.im_id, start, start + extent, {}, {1.0f, 1.0f}, Fade(IM_COL32_WHITE, alpha));
    }
    list->AddRect(icon_lo, icon_hi, Fade(GoldBronze, alpha * 0.55f), 2.0f * scale, stroke);

    const ImVec2 text{icon_hi.x + 13.0f * scale, std::round(center_y - text_h * 0.5f)};
    list->AddText(font, label_px, text, Fade(IM_COL32(225, 185, 116, 255), alpha), label, nullptr, text_width);
    if (has_name) list->AddText(font, name_px, text + ImVec2{0.0f, name_y},
        Fade(GoldLight, alpha), trophy.name.c_str(), nullptr, text_width);
}

class Layer final : public ImGui::Layer {
public:
    void Enqueue(Trophy trophy) {
        std::scoped_lock lock(mutex);
        const bool first = queue.empty();
        queue.push_back(std::move(trophy));
        if (first) AddLayer(this);
    }

    void Draw() override {
        const auto now = Clock::now();
        const Trophy* trophy;
        float elapsed;
        {
            std::scoped_lock lock(mutex);
            if (shown == Clock::time_point{}) shown = now;
            elapsed = std::chrono::duration<float>(now - shown).count();
            if (elapsed >= kDuration) {
                queue.pop_front();
                shown = {};
                if (queue.empty()) {
                    RemoveLayer(this);
                    Presenter::Redraw();
                    return;
                }
                shown = now;
                elapsed = 0.0f;
            }
            trophy = &queue.front(); // Producers only append, preserving references to queued entries.
        }
        const float fade = std::min({1.0f, elapsed / kFadeIn, (kDuration - elapsed) / kFadeOut});
        DrawToast(*trophy, fade * fade * (3.0f - 2.0f * fade));
    }

private:
    std::mutex mutex;
    std::deque<Trophy> queue;
    Clock::time_point shown;
};

Layer layer;
} // namespace

void Show(int id) {
    const auto [width, height] = Presenter::WindowSize();
    // Prefilter once on the trophy worker. Bilinear sampling alone skips texels at this reduction.
    const int pixels = IconPixels(Scale({float(width), float(height)}));
    const auto name = id < 0 ? std::string_view{} : Trophies::Get(id).name;
    auto icon = id < 0 ? ImGui::RefCountedTexture{} : Trophies::DecodeIcon(id, pixels);
    layer.Enqueue({std::string(name), std::move(icon)});
}
} // namespace Gow3::TrophyToast

#ifdef _WIN32
extern "C" __declspec(dllexport)
#else
extern "C" __attribute__((visibility("default")))
#endif
int gow3_debug_trophy_toast() {
    if (!Gow3::DebugEnabled()) return 0;
    Gow3::TrophyToast::Show();
    return 1;
}
