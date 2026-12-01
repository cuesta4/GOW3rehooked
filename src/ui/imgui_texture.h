// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <filesystem>
#include <span>
#include <imgui.h>

#include "orbis/common/types.h"

namespace ImGui {

namespace Core::TextureManager {
struct Inner;
} // namespace Core::TextureManager

class RefCountedTexture {
    Core::TextureManager::Inner* inner;

    explicit RefCountedTexture(Core::TextureManager::Inner* inner);

public:
    struct Image {
        ImTextureRef im_id;
        u32 width;
        u32 height;
    };

    static RefCountedTexture DecodePngTexture(std::span<const u8> data, int max_side = 0);

    static RefCountedTexture DecodePngFile(const std::filesystem::path& path);

    RefCountedTexture();

    RefCountedTexture(const RefCountedTexture& other);
    RefCountedTexture(RefCountedTexture&& other) noexcept;
    RefCountedTexture& operator=(const RefCountedTexture& other);
    RefCountedTexture& operator=(RefCountedTexture&& other) noexcept;

    virtual ~RefCountedTexture();

    [[nodiscard]] Image GetTexture() const;

    explicit(false) operator bool() const;
};

}; // namespace ImGui
