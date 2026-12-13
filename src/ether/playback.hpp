#pragma once

#include <optional>
#include <string>

#include "ether/contract.hpp"
#include "ether/session.hpp"

// Original-file playback resolution against Ether's Silo surface: one
// POST /api/v2/playback/start (docs/ether/api.md §6.1) whose answer is only
// accepted when it is the same concrete media file, session and device the
// client asked for. A remux or transcode answer is an explicit refusal, never
// an alternative playback (docs/ether/api.md §6.2, §10.2).
//
// There is no playable outcome. The plan only echoes the ids of the request
// (§6.3), and the server may resolve an alternative release for the same
// offer, so no answer proves which concrete release the stream carries. Every
// validated plan is therefore quarantined as Unverified and its server session
// terminated; the raw stream URI is never handed out. A playable result needs
// an enforceable exact-release guarantee from the server first
// (Astra 2026-12-13 §2.2, P0.5).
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
    Unverified,       // a valid original plan whose concrete release the server cannot prove
    Unavailable,      // the server has no original route (remux/transcode, 404, 422): never substitute
    IdentityMismatch, // the answer belongs to another file, session or device
    Malformed,        // the request cannot be formed, or the answer cannot be trusted
    Expired,          // HTTP 401: renew the credential before asking again (§8)
    Retryable,        // 409, 5xx or no answer at all: asking again may succeed (§10.3)
};

const char* playbackKindName(PlaybackKind kind);

// Always a refusal: every member is safe to log, show or persist. The plan's
// own selection and timeline are kept so the player can later check them
// against the stream it opens, and `cleanup` records the §7 termination of any
// session this request started — never a claim that playback happened.
struct OriginalPlayback {
    PlaybackKind kind = PlaybackKind::Malformed;
    std::string uri; // absolute stream URL, every query value "***"
    std::string sessionId;
    // nullopt: the server states no link expiry (§9), so none is claimed.
    std::optional<std::string> expiresAt;
    // The validated plan, with stream.url redacted: never an openable grant.
    PlaybackPlan plan;
    // Empty when this request started no server session. Otherwise what the
    // documented playback/stop answered (§7); only "confirmed stopped" says the
    // server acknowledged it.
    std::string cleanup;
    std::string reason; // redacted; never empty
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
