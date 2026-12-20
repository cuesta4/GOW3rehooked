// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <optional>
#include <string_view>
#include <vector>
#include "orbis/common/types.h"

namespace ImGui { class RefCountedTexture; }

namespace Gow3::Trophies {
constexpr int Count = 35;
constexpr int PlatinumId = 0;
enum class Grade { Bronze, Silver, Gold, Platinum };

struct Entry {
    Grade grade;
    std::string_view name;
    std::string_view icon;
    bool hidden;
};

Entry Get(int id);
ImGui::RefCountedTexture DecodeIcon(int id, int max_side);
std::vector<u8> ReadIcon(Grade grade);
std::optional<u64> UnlockedMask();
void FlushProgressOnExit();
}
