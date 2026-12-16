#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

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
    // Safe display metadata carried from the catalogue/pin so the HUD and
    // history can name the title/edition without an opaque binding label.
    std::string displayTitle;
    std::string versionLabel;
    std::string strongEtag; // exact quoted strong entity-tag
    std::string renewalHandle;
    std::string expiresAt;
    std::string serverTime;
    int64_t expiresAtUnix = 0;
    int64_t serverTimeUnix = 0;
    // Conservative grant lifetime (expires_at - server_time minus measured
    // request latency) captured when the grant arrived, and the absolute
    // monotonic deadline derived from it. In-memory only: never persisted.
    int64_t grantRemainingNs = 0;
    int64_t grantDeadlineSteadyNs = 0;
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

// Private durable pinned selector for exact Retry / next-day Resume. It carries
// ONLY the selector fields the frozen exact-pinned issue request needs plus
// stable display metadata. It NEVER carries a grant URL, renewal handle, bearer
// token or grant id. The raw strong_etag is required by the exact-pinned wire
// request and is stored only in this private sidecar, never in visible
// snapshots/logs/library.json/preferences.json.
struct DirectPlayPin {
    std::string scopeKey; // stable server|account|profile scope (catalogue key)
    std::string itemId;
    std::string selection; // original intent: "auto" or "explicit" (display/retry)
    std::string fileId;    // last explicit offer row, for matching Detail versions
    std::string editionId;
    std::string representationId;
    int64_t byteLength = 0;
    std::string strongEtag;
    std::string contentEncoding = "identity";
    std::string title;        // stable display metadata
    std::string versionLabel; // stable display metadata
    int64_t updatedAtMs = 0;

    bool pinned() const {
        return !scopeKey.empty() && scopeKey != "local-only" && !itemId.empty() &&
               !editionId.empty() && !representationId.empty() && byteLength > 0 &&
               !strongEtag.empty() && contentEncoding == "identity";
    }
    // Same stable progress/resume identity as DirectPlayBinding::identityKey().
    std::string identityKey() const {
        return "ether-direct|" + scopeKey + "|" + itemId + "|" + editionId + "|" +
               representationId;
    }
    bool operator==(const DirectPlayPin&) const = default;
};

// Stable selector parsed from a persisted progress identity
// ("ether-direct|scope|item|edition|representation"). Safe metadata only: no
// URL/token/handle. nullopt for a non-Ether or malformed key.
struct DirectPlaySelector {
    std::string scopeKey;
    std::string itemId;
    std::string editionId;
    std::string representationId;
    std::string identityKey() const {
        return "ether-direct|" + scopeKey + "|" + itemId + "|" + editionId + "|" +
               representationId;
    }
    bool operator==(const DirectPlaySelector&) const = default;
};

inline std::optional<DirectPlaySelector> parseDirectPlaySelector(std::string_view key) {
    constexpr std::string_view prefix = "ether-direct|";
    if (key.rfind(prefix, 0) != 0) return std::nullopt;
    std::vector<std::string_view> fields;
    std::string_view rest = key.substr(prefix.size());
    std::size_t start = 0;
    while (start <= rest.size()) {
        const std::size_t at = rest.find('|', start);
        fields.push_back(rest.substr(start, at == std::string_view::npos ? std::string_view::npos
                                                                         : at - start));
        if (at == std::string_view::npos) break;
        start = at + 1;
    }
    if (fields.size() != 7 || fields[0] != "ether") return std::nullopt;
    DirectPlaySelector out;
    out.scopeKey = "ether|" + std::string(fields[1]) + "|" + std::string(fields[2]) + "|" +
                   std::string(fields[3]);
    out.itemId = std::string(fields[4]);
    out.editionId = std::string(fields[5]);
    out.representationId = std::string(fields[6]);
    if (out.itemId.empty() || out.editionId.empty() || out.representationId.empty())
        return std::nullopt;
    return out;
}

inline DirectPlayPin directPlayPinFromBinding(const DirectPlayBinding& binding,
                                              const std::string& title = {},
                                              const std::string& versionLabel = {},
                                              int64_t updatedAtMs = 0) {
    DirectPlayPin pin;
    pin.scopeKey = binding.scopeKey;
    pin.itemId = binding.itemId;
    pin.selection = binding.selection;
    pin.fileId = binding.fileId;
    pin.editionId = binding.editionId;
    pin.representationId = binding.representationId;
    pin.byteLength = binding.byteLength;
    pin.strongEtag = binding.strongEtag;
    pin.contentEncoding = binding.contentEncoding;
    pin.title = title;
    pin.versionLabel = versionLabel;
    pin.updatedAtMs = updatedAtMs;
    return pin;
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
