// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstddef>
#include <filesystem>
#include <span>
#include <string_view>
#include "orbis/common/types.h"

// Debug reports: each flush writes a new <port>/GOW3-<kind>-<YYYY-MM-DD_HH-MM-SS>.zip holding GOW3-<kind>-<stamp>.dmp, a POSIX
// ustar TAR compressed with Zstandard (level 3, no dictionary); past 24 MB (GitHub's attachment limit is 25 MB) it is split
// into .part1.zip, .part2.zip... holding its pieces .dmp.001, .dmp.002... to join in order. Archives are never appended to.
// Kinds: F9 (one per F9 press, its 3 frames), glitch (one per automatically collected incident), session (the exit probes:
// frames, cpu, render and video traces, s4/shadow/draw traces, device loss), trace (GOW3_TEMP_TRACE_EVERY, 64 frames each).
// Crashes are GOW3-crash-<stamp>.dmp minidumps (main/entry.cpp).
namespace Gow3::DumpArchive {
enum class Kind : u8 { Session, F9, Glitch, Trace };

// The archive the kind's pending entries go to (named on first use, until they are flushed).
std::filesystem::path Path(Kind kind = Kind::Session);
bool Contains(std::string_view name);  // staged before, in any archive of this run
void Add(std::string_view name, const void* data, size_t size, Kind kind = Kind::Session);
inline void Add(std::string_view name, std::string_view text, Kind kind = Kind::Session) { Add(name, text.data(), text.size(), kind); }
inline void Add(std::string_view name, std::span<const u8> bytes, Kind kind = Kind::Session) { Add(name, bytes.data(), bytes.size(), kind); }
// Reads an existing loose dump file into the archive and deletes the original if read succeeds.
bool AdoptFile(std::string_view name, const std::filesystem::path& file, Kind kind = Kind::Session);
// Writes the kind's pending entries to a new archive; entries of a failed write stay pending for the next flush.
bool Flush(Kind kind);
bool Flush();  // every kind with pending entries (exit)
} // namespace Gow3::DumpArchive
