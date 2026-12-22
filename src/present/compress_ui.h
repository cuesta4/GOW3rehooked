// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <filesystem>

// Options > Tools > Compress game files (Windows only).
namespace Gow3::CompressUi {
#ifdef _WIN32
void Open(const std::filesystem::path& game);
bool Active();
void Update();
void Stop(); // ends after the files being changed
#else
inline void Open(const std::filesystem::path&) {}
inline bool Active() { return false; }
inline void Update() {}
inline void Stop() {}
#endif
} // namespace Gow3::CompressUi
