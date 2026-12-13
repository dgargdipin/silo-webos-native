#include "platform/application.hpp"

#include <chrono>
#include <iostream>
#include <utility>

#include "media/redact.hpp"

namespace platform {
namespace {

const char* const kOpening = "Opening ";

} // namespace

Application::Application(std::unique_ptr<ShellRuntime> shell, PlayerBinding player)
    : shell_(std::move(shell)), player_(std::move(player)) {
    shell_->setPlayerInput(
        [this](ui::RemoteKey key, ui::FrameTime now) { return handleKey(key, now); });
    refreshSnapshot();
}

CommandAck Application::submit(const AppCommand& cmd) {
    CommandAck ack;
    ShellRuntime::CommandOp op = ShellRuntime::CommandOp::Key;
    switch (cmd.kind) {
        case AppCommand::Kind::Key: op = ShellRuntime::CommandOp::Key; break;
        case AppCommand::Kind::AddSource: op = ShellRuntime::CommandOp::AddSource; break;
        case AppCommand::Kind::RemoveSource: op = ShellRuntime::CommandOp::RemoveSource; break;
    }
    ack.id = shell_->submit(op, cmd.key, cmd.uri, ack.error);
    ack.accepted = ack.id != 0;
    return ack;
}

bool Application::enqueue(ui::RemoteKey key) { return shell_->enqueue(key); }

CommandResult Application::completion(std::uint64_t id) const { return shell_->completion(id); }

std::vector<ui::PaintRect> Application::paint(ui::FrameTime now, ui::Rgb clear) const {
    return shell_->paint(now, clear);
}

bool Application::handleKey(ui::RemoteKey key, ui::FrameTime now) {
    const bool back = key == ui::RemoteKey::Back || key == ui::RemoteKey::LongPress;
    switch (phase_) {
        case Phase::Idle:
            return false; // the list underneath owns this key
        case Phase::AwaitingWindow:
            // Back cancels an open that is still waiting for its plane; every
            // other key keeps navigating the visible list.
            if (!back) return false;
            cancelPending("Cancelled");
            return true;
        case Phase::Probing:
            // The attempt owns the plane before it plays: Back abandons it and
            // nothing may reach the list underneath.
            if (back) cancelPending("Cancelled");
            else applyKeyToPlayer(key, now);
            return true;
        case Phase::Playing:
            applyKeyToPlayer(key, now);
            return true;
    }
    return false;
}

void Application::applyKeyToPlayer(ui::RemoteKey key, ui::FrameTime now) {
    if (!hud_) return;
    const ui::PlayerHud::Result result = hud_->handleKey(key, now);
    std::string error;
    switch (result.kind) {
        case ui::PlayerHud::Result::Kind::TogglePause: {
            const bool paused = player_.hudModel().paused;
            const bool ok = paused ? player_.resume(error) : player_.pause(error);
            if (!ok) {
                shell_->setSourceStatus(paused ? "Resume refused" : "Pause refused");
            } else {
                shell_->setSourceStatus(paused ? "Playing" : "Paused");
            }
            return;
        }
        case ui::PlayerHud::Result::Kind::SeekTo:
            if (!player_.seekTo(result.positionNs, error)) shell_->setSourceStatus("Seek refused");
            return;
        case ui::PlayerHud::Result::Kind::SeekRelative: {
            const std::optional<std::int64_t> position = player_.hudModel().positionNs;
            if (position && !player_.seekTo(*position + result.positionNs, error))
                shell_->setSourceStatus("Seek refused");
            return;
        }
        case ui::PlayerHud::Result::Kind::Back:
            // The HUD was hidden, so Back leaves playback.
            player_.stop(error);
            finishAttempt();
            shell_->setSourceStatus("Stopped");
            return;
        case ui::PlayerHud::Result::Kind::None:
        case ui::PlayerHud::Result::Kind::NextChapter:
        case ui::PlayerHud::Result::Kind::PrevChapter:
        case ui::PlayerHud::Result::Kind::OpenChapterMenu:
            // Chapters are not offered by the player route this wave: the HUD
            // only reports them when its model carries a chapter list.
            return;
    }
}

void Application::beginAttempt(const WindowState& window, ui::FrameTime now) {
    std::string error;
    const PlayerBinding::OpenState state = player_.open(pendingUri_, window.windowId, error);
    pendingUri_.clear();
    hud_.reset();
    if (state == PlayerBinding::OpenState::Failed) {
        phase_ = Phase::Idle;
        shell_->setSourceStatus("Cannot play: " + error);
        return;
    }
    phase_ = state == PlayerBinding::OpenState::Probing ? Phase::Probing : Phase::Playing;
    // The player owns the input from here: work admitted for the list is
    // cancelled instead of running against the player's screen.
    shell_->playerInputChanged();
    hud_ = std::make_unique<ui::PlayerHud>(player_.hudModel(), now);
}

void Application::cancelPending(const std::string& status) {
    if (phase_ == Phase::Probing) {
        std::string error;
        player_.stop(error); // a late probing result must not keep the plane
        shell_->playerInputChanged();
    }
    pendingUri_.clear();
    hud_.reset();
    phase_ = Phase::Idle;
    shell_->setSourceStatus(status);
}

void Application::finishAttempt() {
    hud_.reset();
    phase_ = Phase::Idle;
    pendingUri_.clear();
    shell_->playerInputChanged();
}

void Application::step(ui::FrameTime now, const WindowState& window) {
    // One bounded batch for both input sources, applied on this thread.
    shell_->step(now);
    switch (phase_) {
        case Phase::Idle: {
            if (!player_.open) break; // no playback route (headless shell)
            const auto open = shell_->takePendingOpen();
            if (!open) break;
            pendingUri_ = open->uri;
            pendingAt_ = now;
            phase_ = Phase::AwaitingWindow;
            // A signed link's path can carry credentials: status text is
            // diagnostics, so it only ever shows the redacted form.
            shell_->setSourceStatus(kOpening + media::redactUri(pendingUri_));
            [[fallthrough]]; // the plane may already be exported this frame
        }
        case Phase::AwaitingWindow: {
            // The list stays navigable while the plane is missing: a newer open
            // request replaces the waiting one instead of starting a second
            // attempt after this one (a stale request would reopen on return).
            if (const auto open = shell_->takePendingOpen()) {
                pendingUri_ = open->uri;
                pendingAt_ = now;
                shell_->setSourceStatus(kOpening + media::redactUri(pendingUri_));
            }
            if (!window.ready || window.windowId.empty()) {
                const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
                    now - pendingAt_);
                if (waited.count() < kWindowReadyTimeoutMs) break; // Back stays serviceable
                shell_->setSourceStatus("Cannot play: no video plane");
                std::cout << "silo: video plane not available after " << kWindowReadyTimeoutMs
                          << "ms" << std::endl;
                pendingUri_.clear();
                phase_ = Phase::Idle;
                break;
            }
            beginAttempt(window, now);
            break;
        }
        case Phase::Probing: {
            std::string error;
            const PlayerBinding::OpenState state = player_.poll(error);
            if (state == PlayerBinding::OpenState::Probing) break;
            if (state == PlayerBinding::OpenState::Failed) {
                shell_->setSourceStatus("Cannot play: " + error);
                finishAttempt();
                break;
            }
            phase_ = Phase::Playing;
            break;
        }
        case Phase::Playing: {
            // An attempt can end on its own (natural end, failure): the
            // retained evidence must stay answerable after the plane is gone.
            if (!player_.active()) finishAttempt();
            break;
        }
    }
    // The HUD follows the observed attempt every frame; a key is the only
    // activity, so this is what auto-hides idle chrome.
    if (hud_ && (phase_ == Phase::Probing || phase_ == Phase::Playing))
        hud_->update(player_.hudModel(), now);
    refreshSnapshot();
}

void Application::refreshSnapshot() {
    snapshot_.state = shell_->snapshot(0, 0);
    if (player_.evidence) {
        const std::string evidence = player_.evidence();
        // Retained on purpose: a terminal record must still answer after the
        // attempt is gone, so the last non-empty evidence is never cleared.
        if (!evidence.empty()) snapshot_.state.player = evidence;
    }
    snapshot_.playerOwnsSurface = phase_ == Phase::Probing || phase_ == Phase::Playing;
    if (!snapshot_.playerOwnsSurface) return;
    snapshot_.state.route = "player";
    snapshot_.state.state = "player";
    snapshot_.state.focusedElement = hud_ && hud_->visible() ? hud_->focusedId() : std::string();
}

} // namespace platform
