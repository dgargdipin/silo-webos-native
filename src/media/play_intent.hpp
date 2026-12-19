#pragma once

namespace media {

// Explicit viewer intent carried from Detail through asynchronous resolution
// (catalogue/grant/retry) and the probe to the one playback command. The
// application never infers a resume or start-over decision from a status label.
enum class PlayIntent {
    PlayDefault,
    ResumeExact,
    StartOver,
    StartAtChapter,
    RetryExact,
};

// Both choices act on the checkpoint's selected cut; Start Over changes the
// position, not the version offered to the viewer.
inline bool isCheckpointIntent(PlayIntent intent) {
    return intent == PlayIntent::ResumeExact || intent == PlayIntent::StartOver;
}

inline const char* playIntentName(PlayIntent intent) {
    switch (intent) {
        case PlayIntent::PlayDefault: return "play-default";
        case PlayIntent::ResumeExact: return "resume-exact";
        case PlayIntent::StartOver: return "start-over";
        case PlayIntent::StartAtChapter: return "start-at-chapter";
        case PlayIntent::RetryExact: return "retry-exact";
    }
    return "play-default";
}

} // namespace media
