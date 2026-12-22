// SPDX-License-Identifier: GPL-2.0-or-later
#include "present/compress_ui.h"
#include "ui/translation.h"
#include <fmt/format.h>

#include <chrono>
#include <future>
#include "main/compress.h"
#include "main/host.h"
#include "present/prompt.h"
#include "ui/imgui_core.h"

namespace Gow3::CompressUi {
namespace {
using Prompt::Answer;
using UI::Tr;
enum class Page { Closed, Choose, Working, Done, Error };

Page page{};
bool compress{};
std::filesystem::path game;
Compress::Progress progress;
std::future<Compress::Result> work;

void Show(Page next, Prompt::Content content) {
    page = next;
    content.title = Tr("Compress game files");
    content.step_layout = content.navigate = true;
    Prompt::Show(std::move(content));
}

void Choose() {
    Show(Page::Choose, {.question = Tr("Do you want to compress the game files or restore them?"),
                        .actions = {Tr("Compress"), Tr("Restore"), Tr("Cancel")}});
}

std::string Status() {
    const auto total = progress.total.load();
    return fmt::format(fmt::runtime(Tr(compress ? "Compressing… {}%" : "Restoring… {}%")), total ? progress.done * 100 / total : 0);
}

std::string Size(const char* text, std::uint64_t bytes) { return fmt::format(fmt::runtime(Tr(text)), fmt::format("{:.1f}", bytes / double(1 << 30))); }
} // namespace

void Open(const std::filesystem::path& game_directory) {
    if (Active()) return;
    game = game_directory;
    ImGui::Core::AcquireGamepadInputCapture();
    Choose();
}

bool Active() { return page != Page::Closed; }

void Update() {
    if (!Active()) return;
    const auto answer = Prompt::Result();
    switch (page) {
    case Page::Choose:
        if (answer != Answer::Yes && answer != Answer::No) break;
        compress = answer == Answer::Yes;
        progress.done = progress.total = 0;
        progress.cancel = false;
        work = std::async(std::launch::async, [] { return Compress::Run(game, compress, progress); });
        Show(Page::Working, {.question = Status(), .actions = {"", "", Tr("Cancel")}});
        return;
    case Page::Working:
        if (answer == Answer::Back) progress.cancel = true;
        Prompt::SetQuestion(Status());
        if (work.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
        try {
            const auto result = work.get();
            Show(Page::Done, {.question = Size("Space used by the game: {} GB", result.after),
                 .notes = {result.after < result.before ? Size("Space freed: {} GB", result.before - result.after) : "",
                           result.failed ? fmt::format(fmt::runtime(Tr("Files that could not be changed: {}")), result.failed) : ""},
                 .actions = {Tr("Done"), "", ""}});
        } catch (const std::exception& error) {
            Log(std::string("Game file compression: ") + error.what());
            Show(Page::Error, {.question = Tr("Could not complete the action. Try again."), .notes = {Tr(error.what())},
                 .actions = {Tr("Try again"), "", Tr("Cancel")}});
        }
        return;
    case Page::Error:
        if (answer == Answer::Yes) return Choose();
        break;
    default: break;
    }
    if (answer == Answer::Pending) return;
    page = Page::Closed;
    Prompt::Hide();
    ImGui::Core::ReleaseGamepadInputCapture();
}

void Stop() {
    progress.cancel = true;
    if (work.valid()) work.wait();
}
} // namespace Gow3::CompressUi
