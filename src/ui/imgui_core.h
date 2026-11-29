// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <span>
struct SDL_Window;
union SDL_Event;
struct VkCommandBuffer_T;
struct VkQueue_T;
struct ImGui_ImplVulkan_PipelineInfo;
namespace ImGui::Core {
// `aspect`: the game's (width / height); the UI is laid out in that shape, letterboxed in the window like the game.
void Initialize(SDL_Window* window, float aspect);
void SetMouseCursorHidden(bool hidden);
bool ProcessEvent(const SDL_Event& event);
void NewFrame();
// Records the last UI frame into a dynamic rendering pass; `queue` is idled before textures are destroyed.
void Render(VkCommandBuffer_T* cmd, VkQueue_T* queue);
// The caller has idled the device before replacing the pipeline.
void UseSdrPipeline(const ImGui_ImplVulkan_PipelineInfo& info);
void AcquireGamepadInputCapture();
void ReleaseGamepadInputCapture();
bool IsGamepadInputCaptured();
// Whether the prompts show the gamepad's buttons (else the keyboard's keys): the last device used, or the gamepad for the
// rest of the run once the two alternate quickly (a pad mapped to the mouse).
bool GamepadPrompts();
bool PlayStationPrompts();  // the last gamepad is a DualShock 3, DualShock 4 or DualSense (else Xbox-style prompts)
std::span<const unsigned char> CinzelBoldFont();  // the TTF bytes of the UI's Cinzel Bold
void DrawLayers();
bool MustKeepDrawing();
}
