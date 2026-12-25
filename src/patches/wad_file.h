// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "main/host.h"
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#ifndef _WIN32
#include <unistd.h>
#endif

// Reading and writing the game's WADs, for the ones the port rebuilds (prompt_wad.cpp, cut_wad.cpp).
// A record is u32 kind, u32 payload size, char name[56] and the payload padded to 16 bytes.
namespace Gow3::Wad {
using Bytes = std::vector<std::uint8_t>;

[[noreturn]] inline void Fail(const std::string& why) { throw std::runtime_error(why); }

template <class T> T Get(std::span<const std::uint8_t> d, size_t at) {
    if (at > d.size() || sizeof(T) > d.size() - at) Fail("read past the end of a record");
    T v;
    std::memcpy(&v, d.data() + at, sizeof(T));
    return v;
}
template <class T> void Put(Bytes& d, size_t at, T v) { std::memcpy(d.data() + at, &v, sizeof(T)); }
template <class T> void Append(Bytes& d, T v) {
    d.resize(d.size() + sizeof(T));
    Put(d, d.size() - sizeof(T), v);
}
inline void AppendName(Bytes& d, std::string_view s, size_t size) {
    d.resize(d.size() + size);
    std::memcpy(d.data() + d.size() - size, s.data(), std::min(s.size(), size));
}
inline void Pad(Bytes& d, size_t align) { d.resize((d.size() + align - 1) / align * align); }
inline void AppendRecord(Bytes& out, std::uint32_t kind, std::string_view name, std::span<const std::uint8_t> payload) {
    Append(out, kind), Append(out, std::uint32_t(payload.size())), AppendName(out, name, 56);
    out.insert(out.end(), payload.begin(), payload.end());
    Pad(out, 16);
}

// Writes the file beside `output` and moves it into place, so a crash never leaves half a WAD. Throws on failure.
inline void Install(const std::filesystem::path& output, std::span<const std::uint8_t> bytes) {
    auto temporary = output;
#ifdef _WIN32
    temporary += L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
#else
    temporary += "." + std::to_string(getpid()) + ".tmp";
#endif
    try {
        std::filesystem::create_directories(output.parent_path());
        std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
        file.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
        file.close();
        if (!file) Fail("cannot write the WAD");
        if (!ReplaceFile(temporary, output)) Fail(HostError("cannot install the WAD"));
    } catch (...) {
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        throw;
    }
}
}
