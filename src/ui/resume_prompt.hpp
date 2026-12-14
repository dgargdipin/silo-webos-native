#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "media/media_source.hpp" // IdentityStrength
#include "ui/element.hpp"
#include "ui/focus.hpp"
#include "ui/input.hpp"

namespace ui {

// "41:12", or "1:02:03" once the position passes an hour. Seconds are floored
// and a negative position clamps to zero, so the offer never runs backwards.
std::string resumeTimestampLabel(std::int64_t positionNs);

// Remote-only start decision, shown over the probed resource before playback
// starts. The remembered position is a request the viewer answers here:
// choosing Resume is what turns it into the start position, Start over asks
// for zero, and Cancel leaves the attempt unopened. When the probe also owes an
// audio choice, the offer carries that answer as its own row (audioLabel), so
// the two answers are independent and can be given in either order.
class ResumePrompt {
public:
    enum class Choice { None, Resume, StartOver, ChooseAudio, Cancel };

    static constexpr std::string_view kTitleId = "resume-title";
    static constexpr std::string_view kResumeId = "resume-from";
    static constexpr std::string_view kStartOverId = "resume-start-over";
    static constexpr std::string_view kAudioId = "resume-audio";
    static constexpr std::string_view kCancelId = "resume-cancel";
    // The remembered position the offer names; never applied on its own.
    static constexpr std::int64_t kNoPosition = -1;
    // What an uncertain offer adds to its answer: the position is remembered for
    // this locator, not proven for these bytes, and the viewer is told so.
    static constexpr std::string_view kUnverifiedSuffix = " - this link could not be verified";

    // positionNs: the stored checkpoint (kNoPosition is refused as an offer).
    // identityStrength: whatever is not Verified is worded as unverified, so the
    // offer never implies proof it does not have. A non-empty audioLabel adds
    // the audio answer row with that text (the chosen track, or the prompt to
    // choose one).
    explicit ResumePrompt(std::int64_t positionNs, media::IdentityStrength identityStrength,
                          FrameTime now, std::string audioLabel = {});

    const Element& root() const { return root_; }
    const std::string& focusedId() const { return focus_.focusedId(); }
    std::int64_t positionNs() const { return positionNs_; }
    FocusPose pose(std::string_view id, FrameTime now) const { return animator_.pose(id, now); }

    // Up/Down move between the answers, Enter picks the focused one, Back is
    // Cancel (it never resumes).
    Choice handleKey(RemoteKey key, FrameTime now);

private:
    void build();

    std::int64_t positionNs_ = kNoPosition;
    media::IdentityStrength identityStrength_ = media::IdentityStrength::Unknown;
    std::string audioLabel_;
    Element root_;
    FocusGraph graph_;
    FocusController focus_;
    FocusAnimator animator_;
};

} // namespace ui
