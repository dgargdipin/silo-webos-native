#pragma once

#include <map>
#include <optional>
#include <string>

#include "ether/contract.hpp"
#include "ether/session.hpp"

// Original-file playback resolution against Ether's Silo surface: one
// POST /api/v2/playback/start (docs/ether/api.md §6.1) whose answer is only
// accepted when it is the same concrete media file, session and device the
// client asked for. A remux or transcode answer is an explicit refusal, never
// an alternative playback (docs/ether/api.md §6.2, §10.2).
namespace ether {

// The inputs the client controls on POST /api/v2/playback/start (§6.1).
// `itemId` is correlation only: the route has no item field — the file_id is
// the item-scoped source offer of §5.3.
struct PlaybackStart {
    std::string itemId;
    std::string fileId;    // versions[].file_id from §5.3
    std::string attemptId; // playback_attempt_id: non-empty, becomes the plan's PlaybackID
    double startPositionSeconds = 0;
};

enum class PlaybackKind {
    Playable,         // original_http plan bound to this request and this device
    Unavailable,      // the server has no original route (remux/transcode, 404, 422): never substitute
    IdentityMismatch, // the answer belongs to another file, session or device
    Malformed,        // the request cannot be formed, or the answer cannot be trusted
    Expired,          // HTTP 401: renew the credential before asking again (§8)
    Retryable,        // 409, 5xx or no answer at all: asking again may succeed (§10.3)
};

const char* playbackKindName(PlaybackKind kind);

// Diagnostics-safe because the URI is redacted; the raw URI is kept apart and
// belongs to the player only (never logged, shown or persisted).
struct OriginalPlayback {
    PlaybackKind kind = PlaybackKind::Malformed;
    std::string uri;    // absolute stream URL, every query value "***"
    std::string sessionId;
    // nullopt: the server states no link expiry (§9), so none is claimed.
    std::optional<std::string> expiresAt;
    // The stream device headers of §6.3. The bearer credential is not copied in
    // here: the player adds it itself (§6.4).
    std::map<std::string, std::string> headersForStream;
    // nullopt: the server proves no concrete release binding — the echoed file
    // ids do not say which release was actually served (Astra 2026-12-13 §4).
    // A nullopt binding must not be presented as an exact release in the UI.
    std::optional<std::string> releaseBinding;
    std::string reason; // redacted; empty only for Playable
    // The player only: the absolute stream URL including its credential.
    std::string rawUri;

    bool playable() const { return kind == PlaybackKind::Playable; }
};

// `session` must outlive the resolver. The transport is the same injectable
// ether::Transport the session uses, so nothing here opens a socket.
class EtherPlaybackResolver {
public:
    EtherPlaybackResolver(Transport transport, const EtherSession& session);

    OriginalPlayback resolveOriginal(const PlaybackStart& start) const;

private:
    Transport transport_;
    const EtherSession& session_;
};

} // namespace ether
