#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace media {

// The private, ephemeral binding carried from a resolved Ether direct-play
// grant to one playback attempt. Stable identity fields are safe to publish
// (item/edition/representation/length/fingerprint); the transport fields
// (mediaUrl, raw strongEtag, renewalHandle, grantId) are capabilities and must
// NEVER be serialized into logs, /state, evidence or the library. They live
// here only so the strict reader and renewal path can use them in memory.
struct DirectPlayBinding {
    int revision = 0;
    // Stable {server, account, profile} scope that authorized this grant.
    std::string scopeKey;
    std::string itemId;
    std::string selection; // "auto" or "explicit"
    // The current scoped source-offer selector an explicit offer came from
    // (empty when the grant was issued from a pinned retry/resume selector).
    std::string fileId;
    std::string editionId;
    std::string representationId;
    int64_t byteLength = 0;
    std::string contentEncoding = "identity";
    // Safe fingerprint of the pinned validator (never the raw ETag).
    std::string etagFingerprint;

    // --- Private transport capabilities (redact before exposing) ------------
    std::string grantId;
    uint64_t grantGeneration = 0;
    std::string mediaUrl;
    std::string strongEtag; // exact quoted strong entity-tag
    std::string renewalHandle;
    std::string expiresAt;
    std::string serverTime;
    int64_t expiresAtUnix = 0;
    int64_t serverTimeUnix = 0;
    bool operator==(const DirectPlayBinding&) const = default;

    // Whether the grant carries every pinned expectation needed for strict
    // playback. A grant without these fields is never opened as a direct-play
    // original file.
    bool pinned() const {
        return revision == 1 && !scopeKey.empty() && !itemId.empty() && !editionId.empty() &&
               !representationId.empty() && byteLength > 0 && !strongEtag.empty() &&
               contentEncoding == "identity" && !mediaUrl.empty();
    }

    // Stable resume identity: server/account/profile + item + edition +
    // representation. Never the signed URL, grant id or renewal handle.
    std::string identityKey() const {
        return "ether-direct|" + scopeKey + "|" + itemId + "|" + editionId + "|" +
               representationId;
    }

    // Safe display label for status/evidence/library sourceUri fields.
    std::string displayLabel() const {
        return "ether:" + itemId + ":" + editionId + ":" + representationId;
    }

    // Redacted one-line summary: no media URL, raw validator, handle or bearer.
    std::string safeSummary() const;
};

inline std::string DirectPlayBinding::safeSummary() const {
    std::string out = "direct_play kind=";
    out += (selection == "auto" ? "auto" : "explicit");
    out += " item=" + itemId;
    out += " edition=" + editionId;
    out += " representation=" + representationId;
    out += " bytes=" + std::to_string(byteLength);
    out += " encoding=" + contentEncoding;
    out += " etag_fingerprint=" + etagFingerprint;
    out += " grant_generation=" + std::to_string(grantGeneration);
    return out;
}

// Three obligation stages plus typed refusal. "Direct Play - Original file" is
// only claimed once bytes were verified against the grant AND this attempt
// presented advancing playback from them. Never a claim about DV P7
// reconstruction, receiver passthrough or zero transformation to the panel.
struct DirectPlayEvidence {
    bool active = false;
    bool selected = false;
    bool bytesVerified = false;
    bool playing = false;
    bool originalFileClaim = false;
    std::string selection;
    std::string scopeKey;
    std::string itemId;
    std::string editionId;
    std::string representationId;
    std::string etagFingerprint;
    int64_t byteLength = 0;
    uint64_t renewals = 0;
    uint64_t grantGeneration = 0;
    // Named failure reason (typed code) and redacted detail; empty on success.
    std::string reasonCode;
    std::string failureReason;
    std::string claim;
};

inline constexpr std::string_view kDirectPlayOriginalFileClaim =
    "Direct Play \xE2\x80\x94 Original file";

} // namespace media
