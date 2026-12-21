// SPDX-License-Identifier: GPL-2.0-or-later
// Test activities, save events and the RPC worker without connecting to Discord.
#include "main/discord_rpc.cpp"
#include "orbis/core/emulator_settings.h"
#include <fstream>
#include <cassert>
#include <future>
#include <iostream>
#include <semaphore>

EmulatorSettingsImpl::EmulatorSettingsImpl() = default;
EmulatorSettingsImpl::~EmulatorSettingsImpl() = default;
std::shared_ptr<EmulatorSettingsImpl> EmulatorSettingsImpl::GetInstance() {
    static const auto settings = std::make_shared<EmulatorSettingsImpl>();
    return settings;
}

namespace Gow3 {
std::vector<unsigned char> ReadFile(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) throw std::runtime_error("Cannot open " + path.string());
    return {std::istreambuf_iterator<char>(stream), {}};
}
std::filesystem::path port;
const std::filesystem::path& PortDirectory() { return port; }
char DebugArgument() { return 0; }
void Log(std::string_view) {}
void TryLog(std::string_view) {}
} // namespace Gow3

namespace {
using namespace Gow3::Discord;
using namespace std::chrono_literals;

struct FakeIpc {
    std::string incoming;
    size_t read_offset{};
    unsigned reads{}, pongs{};
    std::string clear;

    void Queue(Opcode opcode, std::string_view data) {
        const Header header{opcode, uint32_t(data.size())};
        incoming.append(reinterpret_cast<const char*>(&header), sizeof(header));
        incoming.append(data);
    }

    int Read(char* out, size_t size) {
        // Split headers and payloads across reads.
        ++reads;
        const size_t n = std::min({size, size_t{19}, incoming.size() - read_offset});
        std::memcpy(out, incoming.data() + read_offset, n);
        read_offset += n;
        return int(n);
    }

    bool Send(Opcode opcode, std::string_view data) {
        if (opcode == Pong) {
            assert(data == R"({"probe":1})");
            ++pongs;
        } else {
            assert(opcode == Frame && clear.empty());
            clear = data;
        }
        return true;
    }
};

void TestClearActivity() {
    FakeIpc peer;
    peer.Queue(Ping, R"({"probe":1})");
    peer.Queue(Frame, R"({"cmd":"SET_ACTIVITY","evt":null,"nonce":"42"})");
    peer.Queue(Frame, R"({"cmd":"OTHER","evt":null,"nonce":"clear"})");
    peer.Queue(Frame, R"({"cmd":"SET_ACTIVITY","evt":null,"nonce": "clear"})");
    const auto ack_end = peer.incoming.size();
    peer.Queue(Frame, R"({"cmd":"SET_ACTIVITY","evt":null,"nonce":"later","data":"extra bytes"})");
    std::string pending;
    ClearActivity(peer, pending, 17, Clock::now() + 2s);
    assert(peer.clear == R"({"cmd":"SET_ACTIVITY","args":{"pid":17,"activity":null},"nonce":"clear"})");
    assert(peer.pongs == 1 && peer.read_offset >= ack_end && peer.read_offset < peer.incoming.size());

    FakeIpc silent;
    pending.clear();
    const auto deadline = Clock::now() + 30ms;
    ClearActivity(silent, pending, 17, deadline);
    assert(!silent.clear.empty() && Clock::now() >= deadline);
}

void TestWorkerLifecycle() {
    struct State {
        std::binary_semaphore entered{0}, release{0}, reentered{0};
        std::atomic<unsigned> sessions{0};
        std::atomic<bool> first_cancelled{false}, last_cancelled{false};
    };
    static State state;
    RpcWorker worker([](std::stop_token stop) {
        if (++state.sessions == 1) {
            state.entered.release();
            state.release.acquire();
            state.first_cancelled = stop.stop_requested();
        } else {
            state.reentered.release();
            Wait(stop, 10s);
            state.last_cancelled = stop.stop_requested();
        }
    });
    const bool started = worker.SetEnabled(true);
    assert(started);
    const bool entered = state.entered.try_acquire_for(2s);
    assert(entered);
    auto toggle = std::async(std::launch::async, [&] {
        const bool disabled = worker.SetEnabled(false);
        return disabled && worker.SetEnabled(true);
    });
    const bool returned_while_stalled = toggle.wait_for(2s) == std::future_status::ready;
    state.release.release();
    const bool toggled = toggle.get();
    assert(returned_while_stalled && toggled);
    const bool reentered = state.reentered.try_acquire_for(2s);
    assert(reentered && state.first_cancelled && state.sessions == 2);
    const bool completed = worker.ShutdownFor(2s);
    assert(completed && state.last_cancelled);
    const bool restarted = worker.SetEnabled(true);
    assert(!restarted);
}

void TestShutdownTimeout() {
    static std::binary_semaphore entered{0}, release{0};
    RpcWorker worker([](std::stop_token) {
        entered.release();
        release.acquire();
    });
    const bool started = worker.SetEnabled(true);
    assert(started);
    const bool running = entered.try_acquire_for(2s);
    assert(running);
    auto shutdown = std::async(std::launch::async, [&] { return worker.ShutdownFor(30ms); });
    const bool returned_while_stalled = shutdown.wait_for(2s) == std::future_status::ready;
    release.release();
    const bool completed_while_stalled = shutdown.get();
    assert(returned_while_stalled && !completed_while_stalled);
    const bool completed = worker.ShutdownFor(2s);
    assert(completed);
}
} // namespace

int main(int argc, char** argv) {
    using namespace Gow3::Discord;
    using Lang = Gow3::UI::GameLanguage;
    TestClearActivity();
    TestWorkerLifecycle();
    TestShutdownTimeout();
    Gow3::UI::LanguageWadOpened("/app0/EXEC/WAD/PS4_LE/R_LANG_BR.WAD");
    assert(Gow3::UI::TextLanguage() == Lang::BrazilianPortuguese);
    assert(Localized({"Main Menu"}, Gow3::UI::TextLanguage()) == "Menu principal");
    Gow3::UI::LanguageWadOpened("/hostapp/EXEC/WAD/PS4_LE/R_LANG_UK.WAD");
    assert(Gow3::UI::TextLanguage() == Lang::English);
    assert(Localized({"Main Menu"}, Gow3::UI::TextLanguage()) == "Main Menu");
    assert(CatalogText("*3*\r\nTitan\r\n", 3, 1, 64) == "Titan");
    assert(CatalogText("*3*\r\n[markup]\r\n", 3, 1, 64).empty());
    assert(CatalogText("*3*\r\ninvalid\"text\r\n", 3, 1, 64).empty());
    assert(CatalogText("*3*\r\ntruncated", 3, 1, 64).empty());
    assert(CatalogText("*3*\r\nTitan\r\n", 3, 1, 4).empty());
    if (argc == 2) Gow3::port = std::filesystem::path(argv[1]) / "_rehooked_";
    constexpr auto menu = "/app0/EXEC/WAD/PS4_LE/SHELL.WAD";
    constexpr auto area = "/app0/EXEC/WAD/PS4_LE/OLY100.WAD";
    const auto read = [] {
        FileOpened("/savedata0/SAVEDATA");
        const auto id = TakeSaveAccess("/savedata0");
        assert(id && !TakeSaveAccess("/savedata0"));
        return id;
    };
    const auto activity = [] {
        const auto [s, data] = CurrentScene();
        return Activity(1, 1, s.name, Lang::English, s.point, data.Start(PlayTime()), Difficulty() ? LevelIndex(data.difficulty) : -1);
    };
    const auto hasState = [&] { return activity().contains("\"state\""); };
    SetSaveMetadata(read(), "1:20:00", "");
    assert(!hasState());
    FileOpened(area);
    const auto hasStart = [&](std::int64_t start) {
        return activity().contains(std::format(R"("timestamps":{{"start":{}}})", start));
    };
    const auto saved = CurrentScene().metadata.save_start;
    assert(saved >= session_start - 4800 && saved <= UnixSeconds() - 4800);
    assert(hasStart(saved) && !hasState() && !activity().contains("01:20:00"));
    SetDisplay(true, false, false);
    assert(hasStart(session_start));
    FileOpened("/app0/EXEC/WAD/PS4_LE/OLY125.WAD");
    assert(hasStart(session_start));
    SetDisplay(true, true, false);
    assert(hasStart(saved));
    const auto old = read();
    FileOpened("/savedata1/SAVEDATA");
    FileOpened(menu);
    assert(!TakeSaveAccess("/savedata1"));
    SetSaveMetadata(old, "2:00:00", "");
    assert(!hasState());
    FileOpened(area);
    assert(!hasState());
    SetSaveMetadata(read(), "1:60:00", "");
    assert(hasStart(session_start));
    assert(!hasState());
    FileOpened(menu);
    SetSaveMetadata(read(), "3:00:00", "");
    assert(!hasState());
    FileOpened(area);
    SetSaveMetadata(old, "2:00:00", "");
    const auto loaded = CurrentScene().metadata.save_start;
    assert(loaded >= session_start - 10800 && loaded <= UnixSeconds() - 10800);
    assert(hasStart(loaded) && !hasState());
    FileOpened("/app0/EXEC/ICONS/SAVEDATA/SAVEPT18.PNG");
    assert(activity().contains("savept18"));
    FileOpened("/hostapp/EXEC/SOUNDS/STREAMS_PS4/MUSIC/MENU_LOOP.XVAG");
    assert(!hasState() && !activity().contains("savept"));
    if (argc == 2) {
        SetDisplay(true, true, true);
        constexpr std::pair<const char*, unsigned> locations[]{
            {"POS350", 1}, {"POS900", 25}, {"HDS100", 2}, {"HDS200", 26}, {"HDS350", 3},
            {"HDS500", 4}, {"HDS666", 5}, {"HDS675", 30}, {"BAS200", 6}, {"BAS510", 7},
            {"BAS800", 8}, {"OLY100", 9}, {"OLY350", 28}, {"OLY125", 22}, {"OLY500", 27},
            {"OLY700", 10}, {"CRN050", 24}, {"HDS525", 4}, {"OLY900", 11}, {"OLY905", 23},
            {"CAV300", 12}, {"LAB050", 13}, {"LAB300", 14}, {"SHELL", 0},
        };
        for (const auto& [code, expected] : locations) {
            FileOpened(std::format("/app0/EXEC/WAD/PS4_LE/{}.WAD", code));
            SetSaveMetadata(read(), "1:00:00", LevelNames(Lang::English)[1]);
            const auto [s, data] = CurrentScene();
            assert(s.point == expected);
            for (auto lang : {Lang::English, Lang::BrazilianPortuguese}) {
                const auto title = Localized(s, lang);
                assert(!title.empty());
                if (lang == Lang::BrazilianPortuguese && expected == 8) assert(title == "A Corrente do Equilíbrio");
                if (lang == Lang::BrazilianPortuguese && expected == 22) assert(title == "O Fórum");
                for (bool image : {false, true}) {
                    const auto body = Activity(1, 1, title, lang, image ? s.point : 0, data.Start(PlayTime()), Difficulty() ? LevelIndex(data.difficulty) : -1);
                    assert(body.contains("savept") == (image && expected));
                    assert(body.contains("icon0") && !body.contains("01:00:00") && body.contains("\"timestamps\""));
                    assert(body.contains("\"state\"") == (expected != 0));
                }
            }
        }
        for (unsigned i = 0; i < unsigned(Lang::Count); ++i)
            for (int j = 0; j < 4; ++j)
                assert(LevelIndex(LevelNames(Lang(i))[j]) == j);
        FileOpened(area);
        const auto previous = read();
        FileOpened(menu);
        SetSaveMetadata(previous, "1:20:00", LevelNames(Lang::English)[2]);
        assert(!hasState());
        FileOpened(area);
        assert(!hasState());
        SetSaveMetadata(read(), "", LevelNames(Lang::English)[2]);
        assert(activity().contains("Difficulty"));
        SetDisplay(true, true, false);
        assert(!hasState());
        SetDisplay(true, true, true);
        assert(activity().contains("Difficulty"));
        FileOpened(menu);
        assert(!hasState());
    }
    std::cout << "Passed Discord activity and session tests\n";
}
