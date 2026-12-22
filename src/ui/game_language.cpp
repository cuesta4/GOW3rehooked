// SPDX-License-Identifier: GPL-2.0-or-later
#include "game_language.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <optional>
#include <string>

#include "main/host.h"
#include "orbis/core/emulator_settings.h"

namespace Gow3::UI {
namespace {
std::atomic<GameLanguage> language{GameLanguage::English};
std::atomic<bool> has_photo_mode_text{true};
GameLanguage launch_language{GameLanguage::English};
constexpr std::array<std::string_view, static_cast<size_t>(GameLanguage::Count)> wad_codes{
    "EN", "BR", "DE", "ES", "FR", "IT", "JA", "KO", "LA", "NL", "PL", "PT", "RU", "TR", "ZH",
};
// The game's own "Options" (4006) and "Quit Game" (4012) in each language.
constexpr std::array<std::array<std::string_view, 2>, static_cast<size_t>(GameLanguage::Count)> wad_texts{{
    {"Options", "Quit Game"}, {"Opções", "Sair do jogo"}, {"Optionen", "Spiel beenden"}, {"Opciones", "Salir del juego"},
    {"Options", "Abandonner la partie"}, {"Opzioni", "Abbandona partita"}, {"オプション", "ゲームをやめる"}, {"옵션", "게임 종료하기"},
    {"Opciones", "Salir del juego"}, {"Opties", "Stoppen"}, {"Opcje", "Wyjdź z gry"}, {"Opções", "Sair do Jogo"},
    {"Настройки", "Выйти из игры"}, {"Seçenekler", "Oyundan Çık"}, {"選項", "離開遊戲"},
}};

std::optional<GameLanguage> ConsoleLanguage(int id) {
    using enum GameLanguage;
    constexpr GameLanguage languages[]{
        Japanese, English, French, Spanish, German, Italian, Dutch, Portuguese, Russian, Korean, Chinese,
        Chinese, Count, Count, Count, Count, Polish, BrazilianPortuguese, English, Turkish, LatinAmericanSpanish,
    };
    if (id < 0 || size_t(id) >= std::size(languages) || languages[id] == Count) return {};
    return languages[id];
}

struct WadText { GameLanguage language; bool photo_mode = true; };
// Fan translations replace the WAD of a language the game supports, with a font that may lack that language's letters.
// Such a WAD counts as English, whose letters every font has.
WadText ReadWadText(const std::filesystem::path& wad, GameLanguage expected) {
    constexpr size_t header_size = 0xdc0, size_at = 0xd84, name_at = 0xd88, max_size = 4 << 20;
    std::ifstream file(wad, std::ios::binary);
    std::string text(header_size, '\0');
    if (!file.read(text.data(), header_size) || !std::string_view(text).substr(name_at).starts_with("MSGS_TXT")) return {expected};
    std::uint32_t size;
    std::memcpy(&size, text.data() + size_at, sizeof(size));
    if (size > max_size) return {expected};
    text.resize(size);
    if (!file.read(text.data(), size)) return {expected};
    // Each message is "*id*" on a line, then its text.
    const auto message = [&](std::string_view id) -> std::string_view {
        const auto at = text.find(id);
        if (at == text.npos) return {};
        const auto begin = text.find('\n', at + id.size()) + 1;
        return begin ? std::string_view(text).substr(begin, text.find_first_of("\r\n", begin) - begin) : std::string_view{};
    };
    const auto& [options, quit] = wad_texts[static_cast<size_t>(expected)];
    const bool recognized = message("\n*4006*") == options || message("\n*4012*") == quit;
    return {recognized ? expected : GameLanguage::English, !message("\n*4015*").empty()};
}
}

GameLanguage TextLanguage() { return language.load(std::memory_order_relaxed); }
GameLanguage StartupTextLanguage() { return launch_language; }
bool HasPhotoModeText() { return has_photo_mode_text.load(std::memory_order_relaxed); }

void InitializeTextLanguage(const std::filesystem::path& game) {
    auto selected = ConsoleLanguage(EmulatorSettings.GetConsoleLanguage()).value_or(GameLanguage::English);
    const auto file = game / PortDir::Root / PortDir::Saves / "USERDATA" / "SAVEDATA";
    std::ifstream prefs(file, std::ios::binary);
    // The 1.02 preferences record is 32 bytes. Version 10 stores the text language at byte 12,
    // followed by the spoken language at byte 13.
    std::array<unsigned char, 32> data{};
    if (prefs.read(reinterpret_cast<char*>(data.data()), data.size()) && prefs.peek() == std::char_traits<char>::eof() &&
        data[0] == 10 && data[1] == 0 && data[2] == 0 && data[3] == 0) {
        selected = ConsoleLanguage(data[12]).value_or(selected);
    }
    const auto wad = "R_LANG_" + std::string(wad_codes[static_cast<size_t>(selected)]) + ".WAD";
    selected = ReadWadText(game / "EXEC/WAD/PS4_LE" / wad, selected).language;
    launch_language = selected;
    language.store(selected, std::memory_order_relaxed);
}

void LanguageWadOpened(std::string_view path, const std::filesystem::path& host_path) {
    // The game reloads its resident text WAD on a language change. DLC and audio use other paths.
    constexpr std::string_view prefix = "/EXEC/WAD/PS4_LE/R_LANG_";
    if (path.starts_with("/app0/")) path.remove_prefix(5);
    else if (path.starts_with("/hostapp/")) path.remove_prefix(8);
    else return;
    if (path.size() != prefix.size() + 6 || !path.starts_with(prefix) || !path.ends_with(".WAD")) return;
    const auto code = path.substr(prefix.size(), 2);
    const auto found = std::ranges::find(wad_codes, code == "UK" ? "EN" : code);
    if (found == wad_codes.end()) return;
    const auto text = ReadWadText(host_path, static_cast<GameLanguage>(found - wad_codes.begin()));
    has_photo_mode_text.store(text.photo_mode, std::memory_order_relaxed);
    language.store(text.language, std::memory_order_relaxed);
}

} // namespace Gow3::UI
