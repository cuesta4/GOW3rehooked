// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "orbis/core/file_sys/ifile.h"

namespace Core::FileSys {
// Returns null for paths outside the mounted game archive.
std::unique_ptr<IFile> OpenZarFile(const std::filesystem::path& absolute_path);
std::unique_ptr<IBackend> OpenZarBackend(const std::filesystem::path& root);
} // namespace Core::FileSys
