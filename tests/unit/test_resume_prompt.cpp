#include <doctest.h>

#include <chrono>
#include <string>

#include "ui/resume_prompt.hpp"
#include "ui/layout.hpp"

// The resume offer: a remembered position a viewer may accept, never a
// decision the player takes alone. Remote-only, so every answer arrives as a
// key.

namespace {

using namespace std::chrono_literals;
constexpr ui::FrameTime kStart{};

const ui::Element* byId(const ui::Element& root, std::string_view id) {
    return ui::findElement(root, id);
}

} // namespace

TEST_CASE("resume offer names the remembered position") {
    ui::ResumePrompt prompt{41 * 60'000'000'000LL + 12'000'000'000LL,
                            media::IdentityStrength::Verified, kStart};
    CHECK(prompt.focusedId() == ui::ResumePrompt::kResumeId);
    const ui::Element* resume = byId(prompt.root(), ui::ResumePrompt::kResumeId);
    REQUIRE(resume != nullptr);
    CHECK(resume->text == "Resume from 41:12");
    REQUIRE(byId(prompt.root(), ui::ResumePrompt::kStartOverId) != nullptr);
    CHECK(byId(prompt.root(), ui::ResumePrompt::kStartOverId)->text == "Start over");
    REQUIRE(byId(prompt.root(), ui::ResumePrompt::kCancelId) != nullptr);
    CHECK(byId(prompt.root(), ui::ResumePrompt::kCancelId)->text == "Cancel");
    // Every answer is reachable with the arrow keys alone.
    CHECK(ui::validateElementIds(prompt.root()));
}

TEST_CASE("an uncertain resume offer says the link was not verified") {
    // A length-only identity may support the offer; it may never read as a
    // verified position, so the answer names what it does not know.
    ui::ResumePrompt prompt{11 * 60'000'000'000LL + 56'000'000'000LL,
                            media::IdentityStrength::Uncertain, kStart};
    const ui::Element* resume = byId(prompt.root(), ui::ResumePrompt::kResumeId);
    REQUIRE(resume != nullptr);
    CHECK(resume->text ==
          "Resume from 11:56 - this link could not be verified");
    CHECK(resume->text.find("verified") != std::string::npos);
    // Nothing else about the offer changes: the answers and the position stay.
    CHECK(byId(prompt.root(), ui::ResumePrompt::kStartOverId)->text == "Start over");
    CHECK(prompt.positionNs() == 11 * 60'000'000'000LL + 56'000'000'000LL);
    CHECK(prompt.handleKey(ui::RemoteKey::Enter, kStart) == ui::ResumePrompt::Choice::Resume);
}

TEST_CASE("resume timestamp is honest about hours") {
    CHECK(ui::resumeTimestampLabel(0) == "0:00");
    CHECK(ui::resumeTimestampLabel(41 * 60'000'000'000LL + 12'000'000'000LL) == "41:12");
    CHECK(ui::resumeTimestampLabel(3'723'000'000'000LL) == "1:02:03");
    CHECK(ui::resumeTimestampLabel(-5'000'000'000LL) == "0:00");
}

TEST_CASE("resume offer answers are keyed") {
    ui::ResumePrompt prompt{60'000'000'000LL, media::IdentityStrength::Verified, kStart};
    CHECK(prompt.handleKey(ui::RemoteKey::Enter, kStart) == ui::ResumePrompt::Choice::Resume);
    CHECK(prompt.handleKey(ui::RemoteKey::Down, kStart) == ui::ResumePrompt::Choice::None);
    CHECK(prompt.focusedId() == ui::ResumePrompt::kStartOverId);
    CHECK(prompt.handleKey(ui::RemoteKey::Enter, kStart) == ui::ResumePrompt::Choice::StartOver);
    CHECK(prompt.handleKey(ui::RemoteKey::Down, kStart) == ui::ResumePrompt::Choice::None);
    CHECK(prompt.focusedId() == ui::ResumePrompt::kCancelId);
    CHECK(prompt.handleKey(ui::RemoteKey::Enter, kStart) == ui::ResumePrompt::Choice::Cancel);
    // Back is Cancel: leaving never resumes.
    CHECK(prompt.handleKey(ui::RemoteKey::Back, kStart) == ui::ResumePrompt::Choice::Cancel);
    // The offer keeps naming the position it was built with; nothing mutates it.
    CHECK(prompt.positionNs() == 60'000'000'000LL);
}
