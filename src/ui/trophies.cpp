// SPDX-License-Identifier: GPL-2.0-or-later
#include "ui/trophies.h"
#include <array>
#include <climits>
#include "orbis/common/endian.h"
#include "orbis/core/file_sys/fs.h"
#include "ui/game_language.h"
#include "ui/imgui_texture.h"

namespace Gow3::Trophies {
namespace {
constexpr std::string_view tsv =
#include "trophies.inc"
    ;
constexpr size_t language_count = static_cast<size_t>(UI::GameLanguage::Count);
struct Row {
    Grade grade;
    std::string_view icon;
    bool hidden;
    std::array<std::string_view, language_count> names;
};

constexpr std::string_view Take(std::string_view& text, char separator) {
    const auto end = text.find(separator);
    const auto value = text.substr(0, end);
    text.remove_prefix(end == text.npos ? text.size() : end + 1);
    return value;
}

consteval auto ParseCatalog() {
    std::array<Row, Count> rows{};
    constexpr std::string_view grades[]{"bronze", "silver", "gold", "platinum"};
    auto text = tsv;
    if (Take(text, '\n') != "id\tgrade\ticon\thidden\ten-US\tpt-BR\tde-DE\tes-ES\tfr-FR\tit-IT\tja-JP\tko-KR\tes-419\tnl-NL\tpl-PL\tpt-PT\tru-RU\ttr-TR\tzh-Hant")
        throw "Unexpected trophy catalog columns";
    for (int id = 0; id < Count; ++id) {
        auto line = Take(text, '\n');
        const auto digits = Take(line, '\t');
        const char expected[]{char('0' + id / 10), char('0' + id % 10)};
        if (digits != std::string_view(expected + (id < 10), id < 10 ? 1 : 2))
            throw "Unexpected trophy ID";
        const auto grade = std::ranges::find(grades, Take(line, '\t'));
        if (grade == std::end(grades)) throw "Invalid trophy grade";
        auto& row = rows[id];
        row.grade = static_cast<Grade>(grade - std::begin(grades));
        row.icon = Take(line, '\t');
        const char icon[]{'T','R','O','P','0',expected[0],expected[1],'.','P','N','G'};
        if (row.icon != std::string_view(icon, sizeof(icon))) throw "Unexpected trophy icon";
        const auto hidden = Take(line, '\t');
        if (hidden != "0" && hidden != "1") throw "Invalid trophy visibility";
        row.hidden = hidden == "1";
        for (auto& name : row.names) {
            name = Take(line, '\t');
            if (name.empty()) throw "Missing localized trophy name";
        }
        if (!line.empty()) throw "Unexpected trophy catalog field";
    }
    if (!text.empty() || rows[PlatinumId].grade != Grade::Platinum)
        throw "Unexpected trophy catalog entries";
    return rows;
}
constexpr auto catalog = ParseCatalog();

struct TrpHeader {
    u32_be magic, version;
    u64_be size;
    u32_be count, stride;
};
struct TrpEntry {
    char name[32];
    u64_be offset, size;
    u32_be flags;
    char padding[12];
};
static_assert(sizeof(TrpHeader) == 24 && sizeof(TrpEntry) == 64);
}

Entry Get(int id) {
    const auto& row = catalog[id];
    return {row.grade, row.names[static_cast<size_t>(UI::TextLanguage())], row.icon, row.hidden};
}

static std::vector<u8> ReadIcon(int id) {
    auto* mounts = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    auto file = mounts->Open("/app0/sce_sys/trophy/trophy00.trp");
    TrpHeader header{};
    constexpr u64 table_offset = 0x60;
    using Common::FS::SeekOrigin;
    if (!file || file->Read(&header, sizeof(header)) != sizeof(header) || header.magic != 0xDCA24D00)
        return {};
    const u64 size = file->Size();
    const u32 stride = header.stride, count = header.count;
    if (header.size != size || size < table_offset || stride < sizeof(TrpEntry) ||
        count > (size - table_offset) / stride) return {};
    const u64 end_table = table_offset + u64(count) * stride;
    for (u64 pos = table_offset; pos < end_table; pos += stride) {
        TrpEntry entry{};
        if (!file->Seek(s64(pos), SeekOrigin::SetOrigin) || file->Read(&entry, sizeof(entry)) != sizeof(entry))
            return {};
        const std::string_view name(entry.name, sizeof(entry.name));
        if (entry.flags != 0 || name.substr(0, name.find('\0')) != catalog[id].icon) continue;
        const u64 offset = entry.offset, length = entry.size;
        if (offset < end_table || offset > size || length > size - offset || length > INT_MAX ||
            !file->Seek(s64(offset), SeekOrigin::SetOrigin)) return {};
        std::vector<u8> png(static_cast<size_t>(length));
        if (file->Read(png.data(), length) != s64(length)) return {};
        return png;
    }
    return {};
}

std::vector<u8> ReadIcon(Grade grade) {
    const auto row = std::ranges::find(catalog, grade, &Row::grade);
    return row != catalog.end() ? ReadIcon(int(row - catalog.begin())) : std::vector<u8>{};
}

ImGui::RefCountedTexture DecodeIcon(int id, int max_side) {
    return ImGui::RefCountedTexture::DecodePngTexture(ReadIcon(id), max_side);
}
}
