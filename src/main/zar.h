// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <istream>
#include <memory>
#include <vector>

class ZArchiveReader;

namespace Gow3::Zar {
bool HasExtension(const std::filesystem::path& path);

// An open stream keeps its own generation alive across a verified archive replacement.
bool Mount(const std::filesystem::path& archive);
bool Unmount();
// Verify the staged reader before replacing the mounted target and publishing that reader.
// The verifier runs with mount changes locked.
bool Replace(const std::filesystem::path& staged, const std::filesystem::path& target,
             const std::function<bool(ZArchiveReader&)>& verify = {});
bool Active();
std::filesystem::path Archive();

// Absolute game paths are rooted in the archive's parent folder. Other paths,
// including the port's settings and generated resources, stay on the host.
// A failed Open returns a non-null stream in the failed state, like ifstream.
std::unique_ptr<std::istream> Open(const std::filesystem::path& path);
bool Exists(const std::filesystem::path& path);
std::uintmax_t Size(const std::filesystem::path& path);
std::vector<std::filesystem::path> List(const std::filesystem::path& path);

// Used by the read-only Orbis backend. Reads on the shared reader are serialized
// by ZArchive itself. Each guest file gets an independent seek position.
std::shared_ptr<ZArchiveReader> Reader(const std::filesystem::path& root);
} // namespace Gow3::Zar
