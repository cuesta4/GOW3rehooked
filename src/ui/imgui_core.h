// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <span>
struct SDL_Window;
union SDL_Event;
struct VkCommandBuffer_T;
struct VkQueue_T;
struct ImGui_ImplVulkan_PipelineInfo;
namespace Gow3 { enum class PromptStyle; }
namespace ImGui::Core {
// `aspect`: the game's (width / height); the UI is laid out in that shape, letterboxed in the window like the game.
void Initialize(SDL_Window* window, float aspect);
void SetMouseCursorHidden(bool hidden);
bool KeepMouseCursorHidden();
void SetKeepMouseCursorHidden(bool enabled);
bool ProcessEvent(const SDL_Event& event);
void NewFrame();
// Records the last UI frame into a dynamic rendering pass; `queue` is idled before textures are destroyed.
void Render(VkCommandBuffer_T* cmd, VkQueue_T* queue);
// The caller has idled the device before replacing the pipeline.
void UseSdrPipeline(const ImGui_ImplVulkan_PipelineInfo& info);
void AcquireGamepadInputCapture();
void ReleaseGamepadInputCapture();
bool IsGamepadInputCaptured();
Gow3::PromptStyle ControllerPrompts();
void SetControllerPrompts(Gow3::PromptStyle style);
enum class ControllerImage { DualShock, DualSense, XboxOne, XboxSeries, SwitchPro, Keyboard, Count };
struct Prompts { Gow3::PromptStyle style; ControllerImage image; };
Prompts EffectivePrompts();
bool GamepadPrompts();
bool PlayStationPrompts();  // gamepad glyph style, including the gamepad bindings column
std::span<const unsigned char> CinzelBoldFont();  // the TTF bytes of the UI's Cinzel Bold
void DrawLayers();
bool MustKeepDrawing();
}
