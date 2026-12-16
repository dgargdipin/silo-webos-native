#include "ether/direct_play_renewal.hpp"

#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>
#include <utility>

#include "media/redact.hpp"

namespace ether {
namespace {

std::string lowerAscii(std::string_view text) {
    std::string out(text);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::string urlOrigin(const std::string& url) {
    const auto schemeEnd = url.find("://");
    if (schemeEnd == std::string::npos) return {};
    const auto authEnd = url.find_first_of("/?#", schemeEnd + 3);
    std::string origin = url.substr(0, authEnd);
    // Drop userinfo (never a valid identity component).
    const auto at = origin.rfind('@');
    if (at != std::string::npos) origin = origin.substr(at + 1);
    return lowerAscii(origin);
}

std::string urlPath(const std::string& url) {
    const auto schemeEnd = url.find("://");
    if (schemeEnd == std::string::npos) return {};
    const auto begin = url.find('/', schemeEnd + 3);
    if (begin == std::string::npos) return "/";
    const auto end = url.find_first_of("?#", begin);
    return url.substr(begin, end == std::string::npos ? std::string::npos : end - begin);
}

bool isCredentialParam(const std::string& rawName) {
    std::string name = lowerAscii(rawName);
    static const char* const kNames[] = {
        "sig", "signature",
        "x-amz-algorithm", "x-amz-credential", "x-amz-date", "x-amz-expires",
        "x-amz-security-token", "x-amz-signature", "x-amz-signedheaders",
    };
    for (const char* known : kNames)
        if (name == known) return true;
    return false;
}

std::string resourceKey(const std::string& url) {
    const std::string origin = urlOrigin(url);
    const std::string path = urlPath(url);
    std::string query;
    const auto q = url.find('?');
    if (q != std::string::npos) {
        const auto frag = url.find('#', q);
        const std::string raw =
            url.substr(q + 1, frag == std::string::npos ? std::string::npos : frag - q - 1);
        std::size_t at = 0;
        while (at <= raw.size()) {
            const auto amp = raw.find('&', at);
            const std::string param =
                raw.substr(at, amp == std::string::npos ? std::string::npos : amp - at);
            if (!param.empty()) {
                const auto eq = param.find('=');
                if (eq == std::string::npos || !isCredentialParam(param.substr(0, eq))) {
                    if (!query.empty()) query.push_back('&');
                    query += param;
                }
            }
            if (amp == std::string::npos) break;
            at = amp + 1;
        }
    }
    return origin + "\n" + path + "\n" + query;
}

bool sameResource(const std::string& observed, const std::string& expected) {
    if (observed.empty() || expected.empty()) return false;
    return resourceKey(observed) == resourceKey(expected);
}

bool identityEncoding(const std::string& value) {
    std::string v;
    for (char ch : value) {
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') continue;
        v.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return v.empty() || v == "identity";
}

bool strongEtag(const std::string& etag) {
    if (etag.size() < 2 || etag.front() != '"' || etag.back() != '"') return false;
    for (std::size_t i = 1; i + 1 < etag.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(etag[i]);
        if (c != 0x21 && !(c >= 0x23 && c <= 0x7E) && c < 0x80) return false;
    }
    return true;
}

// Map a strict-reader refusal to the frozen renewal/terminal vocabulary.
// Header values and URLs are never carried into these strings.
std::string strictReason(const std::string& code, const std::string& fallback) {
    if (code.empty()) return fallback;
    if (code == "STRICT_GRANT_ETAG_MISMATCH" || code == "STRICT_GRANT_HTTP_412")
        return "VALIDATOR_CHANGED";
    if (code == "STRICT_GRANT_LENGTH_MISMATCH") return "LENGTH_CHANGED";
    if (code == "STRICT_GRANT_ENCODING_MISMATCH") return "IDENTITY_ENCODING_REQUIRED";
    if (code == "STRICT_GRANT_UNTRUSTED_REDIRECT") return "UNTRUSTED_ORIGIN";
    if (code == "STRICT_GRANT_MEDIA_URL_MISMATCH") return "UNTRUSTED_ORIGIN";
    if (code == "STRICT_GRANT_MEDIA_AUTH_REFUSED") return "AUTH_REVOKED";
    if (code == "STRICT_GRANT_RANGE_REFUSED") return "RANGE_UNSUPPORTED";
    return code;
}

bool uriSchemeChar(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '+' || c == '-' || c == '.';
}

bool uriDelimiter(char c) {
    switch (c) {
        case ' ': case '\t': case '\n': case '\r': case '\v': case '\f':
        case '"': case '\'': case '<': case '>': case '{': case '}': case '`':
            return true;
        default:
            return false;
    }
}

// Whole provider URLs are capabilities: replace the entire URI-shaped token
// (host included) before generic text redaction so no provider locator leaks.
std::string maskUriTokens(std::string text) {
    std::size_t at = 0;
    while ((at = text.find("://", at)) != std::string::npos) {
        std::size_t begin = at;
        while (begin > 0 && uriSchemeChar(text[begin - 1])) --begin;
        std::size_t end = at + 3;
        while (end < text.size() && !uriDelimiter(text[end])) ++end;
        text.replace(begin, end - begin, "***");
        at = begin + 3;
    }
    return text;
}

std::string redactDetail(const std::string& detail) {
    if (detail.empty()) return {};
    return media::redactText(maskUriTokens(detail));
}

std::vector<std::string> recoveryActions() { return {"Retry", "Versions", "Back"}; }

} // namespace

const char* directPlayRenewalActionName(DirectPlayRenewalAction action) {
    switch (action) {
        case DirectPlayRenewalAction::None: return "none";
        case DirectPlayRenewalAction::AcceptedRange: return "acceptedRange";
        case DirectPlayRenewalAction::StaleIgnored: return "staleIgnored";
        case DirectPlayRenewalAction::RequestRenewal: return "requestRenewal";
        case DirectPlayRenewalAction::ProbeNewUrl: return "probeNewUrl";
        case DirectPlayRenewalAction::RotateAndRestart: return "rotateAndRestart";
        case DirectPlayRenewalAction::StopFailure: return "stopFailure";
    }
    return "none";
}

DirectPlayRenewalDecision DirectPlayRenewalCoordinator::decision(
    DirectPlayRenewalAction action, uint64_t oldGeneration) const {
    DirectPlayRenewalDecision out;
    out.action = action;
    out.attempt = attempt_;
    out.oldGrantGeneration = oldGeneration;
    out.newGrantGeneration = activeGrant_.grantGeneration;
    out.seekEpoch = seekEpoch_;
    out.probeOffset = firstMissingByte_;
    return out;
}

DirectPlayRenewalDecision DirectPlayRenewalCoordinator::stopFailure(
    const std::string& reasonCode, const std::string& detail, uint64_t oldGeneration) {
    stopped_ = true;
    renewalActive_ = false;
    renewalCandidate_.reset();
    probeDispatched_ = false;
    activeRequests_.clear();
    lastFailureReason_ = reasonCode.empty() ? std::string("DIRECT_PLAY_UNAVAILABLE") : reasonCode;
    DirectPlayRenewalDecision out = decision(DirectPlayRenewalAction::StopFailure, oldGeneration);
    out.reasonCode = lastFailureReason_;
    out.detail = redactDetail(detail.empty() ? reasonCode : detail);
    out.recoveryActions = recoveryActions();
    return out;
}

DirectPlayRenewalDecision DirectPlayRenewalCoordinator::deadlineDecision(int64_t nowNs) {
    if (deadline_.active() && nowNs >= deadline_.deadlineNs()) {
        if (stopped_ && lastFailureReason_ == "REFILL_TIMEOUT") {
            DirectPlayRenewalDecision out =
                decision(DirectPlayRenewalAction::StopFailure, renewalOldGeneration_);
            out.reasonCode = "REFILL_TIMEOUT";
            out.detail = "buffering timed out: refill deadline reached";
            out.recoveryActions = recoveryActions();
            return out;
        }
        return stopFailure("REFILL_TIMEOUT", "buffering timed out: refill deadline reached",
                           renewalOldGeneration_);
    }
    return decision(DirectPlayRenewalAction::None, renewalOldGeneration_);
}

void DirectPlayRenewalCoordinator::beginAttempt(uint64_t attempt,
                                                const media::DirectPlayBinding& grant,
                                                int64_t firstMissingByte, int64_t nowNs) {
    active_ = true;
    stopped_ = false;
    attempt_ = attempt;
    activeGrant_ = grant;
    activeGrant_.grantGeneration =
        grant.grantGeneration == 0 ? 1 : grant.grantGeneration;
    firstMissingByte_ = firstMissingByte < 0 ? 0 : firstMissingByte;
    seekEpoch_ = 1;
    activeRequests_.clear();
    renewalActive_ = false;
    renewalOldGeneration_ = 0;
    renewalCandidate_.reset();
    renewalCandidateGeneration_ = 0;
    renewalCandidateSeekEpoch_ = 0;
    renewalCandidateOffset_ = 0;
    probeDispatched_ = false;
    renewalsCompleted_ = 0;
    laneRestarts_ = 0;
    lastFailureReason_.clear();
    deadline_.reset();
    deadline_.begin(nowNs);
}

void DirectPlayRenewalCoordinator::endAttempt() {
    active_ = false;
    renewalActive_ = false;
    renewalCandidate_.reset();
    probeDispatched_ = false;
    activeRequests_.clear();
    deadline_.reset();
}

void DirectPlayRenewalCoordinator::advanceFirstMissingByte(int64_t nextByte) {
    if (!active_ || stopped_) return;
    if (nextByte < 0) return;
    if (activeGrant_.byteLength > 0 && nextByte > activeGrant_.byteLength)
        nextByte = activeGrant_.byteLength;
    if (nextByte > firstMissingByte_) firstMissingByte_ = nextByte;
}

std::string DirectPlayRenewalCoordinator::safeSummary() const {
    std::string out = activeGrant_.safeSummary();
    out += " state=";
    out += stopped_ ? "failed" : (renewalActive_ ? "renewing" : "playing");
    out += " seekEpoch=" + std::to_string(seekEpoch_);
    out += " firstMissingByte=" + std::to_string(firstMissingByte_);
    out += " renewals=" + std::to_string(renewalsCompleted_);
    out += " restarts=" + std::to_string(laneRestarts_);
    out += " deadlineNs=" + std::to_string(deadline_.deadlineNs());
    return out;
}

bool DirectPlayRenewalCoordinator::beginRangeRequest(int64_t requestedStart,
                                                     int64_t requestedEnd) {
    if (!active_ || stopped_ || renewalActive_) return false;
    if (requestedStart < firstMissingByte_ || requestedEnd < requestedStart) return false;
    // At most two lanes; duplicate identical ranges are refused rather than
    // silently substituting for another lane's completion.
    if (activeRequests_.size() >= 4) return false;
    for (const ActiveRange& r : activeRequests_) {
        if (r.start == requestedStart && r.end == requestedEnd &&
            r.seekEpoch == seekEpoch_ && r.generation == activeGrant_.grantGeneration)
            return false;
    }
    activeRequests_.push_back(
        ActiveRange{requestedStart, requestedEnd, seekEpoch_, activeGrant_.grantGeneration});
    return true;
}

DirectPlayRenewalDecision DirectPlayRenewalCoordinator::onRangeComplete(
    uint64_t attempt, int64_t seekEpoch, uint64_t grantGeneration, int64_t requestedStart,
    int64_t requestedEnd, const DirectPlayRangeValidation& validation, int64_t nowNs) {
    if (!active_ || stopped_) return decision(DirectPlayRenewalAction::StaleIgnored);
    if (deadline_.active() && nowNs >= deadline_.deadlineNs()) return deadlineDecision(nowNs);
    if (renewalActive_) return decision(DirectPlayRenewalAction::StaleIgnored);
    if (attempt != attempt_ || seekEpoch != seekEpoch_ ||
        grantGeneration != activeGrant_.grantGeneration) {
        return decision(DirectPlayRenewalAction::StaleIgnored);
    }
    auto it = activeRequests_.end();
    for (auto i = activeRequests_.begin(); i != activeRequests_.end(); ++i) {
        if (i->start == requestedStart && i->end == requestedEnd &&
            i->seekEpoch == seekEpoch && i->generation == grantGeneration) {
            it = i;
            break;
        }
    }
    if (it == activeRequests_.end())
        return decision(DirectPlayRenewalAction::StaleIgnored);
    if (validation.requestedStart != requestedStart || validation.requestedEnd != requestedEnd)
        return decision(DirectPlayRenewalAction::StaleIgnored);
    activeRequests_.erase(it);
    if (!validation.ok) {
        return stopFailure(strictReason(validation.reasonCode, "RANGE_UNSUPPORTED"),
                           validation.reasonCode.empty() ? std::string("range was refused")
                                                         : validation.reasonCode,
                           grantGeneration);
    }
    if (validation.rangeStart != requestedStart || validation.rangeStart < 0 ||
        validation.rangeEnd < validation.rangeStart) {
        return stopFailure("RANGE_UNSUPPORTED", "range response did not match the request",
                           grantGeneration);
    }
    if (validation.rangeStart < firstMissingByte_) {
        // Already committed/validated bytes: never re-publish a stale overlap.
        return decision(DirectPlayRenewalAction::StaleIgnored);
    }
    if (validation.totalLength != activeGrant_.byteLength)
        return stopFailure("LENGTH_CHANGED", "grant length changed under the same binding",
                           grantGeneration);
    if (!strongEtag(validation.strongEtag) || validation.strongEtag != activeGrant_.strongEtag)
        return stopFailure("VALIDATOR_CHANGED", "pinned validator changed under the same binding",
                           grantGeneration);
    if (!identityEncoding(validation.contentEncoding))
        return stopFailure("IDENTITY_ENCODING_REQUIRED", "origin response is not identity encoded",
                           grantGeneration);
    if (!sameResource(validation.effectiveUrl, activeGrant_.mediaUrl))
        return stopFailure("UNTRUSTED_ORIGIN", "effective origin is not the granted resource",
                           grantGeneration);
    if (validation.rangeStart == firstMissingByte_)
        firstMissingByte_ = validation.rangeEnd + 1;
    return decision(DirectPlayRenewalAction::AcceptedRange, grantGeneration);
}

DirectPlayRenewalDecision DirectPlayRenewalCoordinator::beginRenewal(uint64_t attempt,
                                                                    int64_t nowNs) {
    if (!active_) return decision(DirectPlayRenewalAction::StaleIgnored);
    if (stopped_) return decision(DirectPlayRenewalAction::StaleIgnored);
    if (deadline_.active() && nowNs >= deadline_.deadlineNs()) return deadlineDecision(nowNs);
    if (attempt != attempt_) return decision(DirectPlayRenewalAction::StaleIgnored);
    if (renewalActive_) {
        if (renewalOldGeneration_ == activeGrant_.grantGeneration) {
            DirectPlayRenewalDecision out =
                decision(DirectPlayRenewalAction::RequestRenewal, renewalOldGeneration_);
            out.alreadyInFlight = true;
            return out;
        }
        return decision(DirectPlayRenewalAction::StaleIgnored);
    }
    renewalActive_ = true;
    renewalOldGeneration_ = activeGrant_.grantGeneration;
    renewalCandidate_.reset();
    renewalCandidateGeneration_ = 0;
    renewalCandidateSeekEpoch_ = 0;
    renewalCandidateOffset_ = 0;
    probeDispatched_ = false;
    // No new old-generation reads may be dispatched once renewal begins; both
    // lanes' active completions are fenced as stale.
    activeRequests_.clear();
    DirectPlayRenewalDecision out =
        decision(DirectPlayRenewalAction::RequestRenewal, renewalOldGeneration_);
    return out;
}

DirectPlayRenewalDecision DirectPlayRenewalCoordinator::onSeek(int64_t newFirstMissingByte,
                                                               int64_t nowNs) {
    if (!active_ || stopped_) return decision(DirectPlayRenewalAction::StaleIgnored);
    if (deadline_.active() && nowNs >= deadline_.deadlineNs()) return deadlineDecision(nowNs);
    ++seekEpoch_;
    firstMissingByte_ = newFirstMissingByte < 0 ? 0 : newFirstMissingByte;
    activeRequests_.clear();
    if (renewalActive_ && renewalCandidate_) {
        // A seek during renewal never cancels it: it invalidates any probe in
        // flight and re-probes the new URL at the new first missing byte.
        renewalCandidateSeekEpoch_ = seekEpoch_;
        renewalCandidateOffset_ = firstMissingByte_;
        probeDispatched_ = false;
        DirectPlayRenewalDecision out =
            decision(DirectPlayRenewalAction::ProbeNewUrl, renewalOldGeneration_);
        out.newGrantGeneration = renewalCandidateGeneration_;
        out.probeOffset = renewalCandidateOffset_;
        out.detail = "seek changed first missing byte; new URL must be re-probed";
        return out;
    }
    DirectPlayRenewalDecision out =
        decision(DirectPlayRenewalAction::None, renewalOldGeneration_);
    return out;
}

DirectPlayRenewalDecision DirectPlayRenewalCoordinator::onRenewalResponse(
    uint64_t attempt, uint64_t oldGrantGeneration, const DirectPlayGrant* newGrant,
    const std::string& failureReasonCode, const std::string& failureDetail, int64_t nowNs) {
    if (!active_ || stopped_) return decision(DirectPlayRenewalAction::StaleIgnored);
    if (deadline_.active() && nowNs >= deadline_.deadlineNs()) return deadlineDecision(nowNs);
    if (!renewalActive_ || attempt != attempt_ ||
        oldGrantGeneration != renewalOldGeneration_ ||
        oldGrantGeneration != activeGrant_.grantGeneration) {
        return decision(DirectPlayRenewalAction::StaleIgnored, renewalOldGeneration_);
    }
    if (newGrant == nullptr) {
        return stopFailure(failureReasonCode.empty() ? std::string("DIRECT_PLAY_UNAVAILABLE")
                                                     : failureReasonCode,
                           failureDetail, oldGrantGeneration);
    }
    const media::DirectPlayBinding& old = activeGrant_;
    if (newGrant->revision != kDirectPlayGrantRevision ||
        newGrant->kind != "direct_original") {
        return stopFailure("INVALID_RENEWAL", "renewal answer is not a direct_original grant",
                           oldGrantGeneration);
    }
    if (newGrant->selection != old.selection || newGrant->itemId != old.itemId)
        return stopFailure("RENEWAL_IDENTITY_MISMATCH",
                           "renewal changed selection or item binding", oldGrantGeneration);
    if (newGrant->editionId != old.editionId)
        return stopFailure("EDITION_CHANGED", "renewal changed edition_id", oldGrantGeneration);
    if (newGrant->representationId != old.representationId)
        return stopFailure("REPRESENTATION_CHANGED", "renewal changed representation_id",
                           oldGrantGeneration);
    if (newGrant->byteLength != old.byteLength)
        return stopFailure("LENGTH_CHANGED", "renewal changed byte_length", oldGrantGeneration);
    if (newGrant->strongEtag != old.strongEtag)
        return stopFailure("VALIDATOR_CHANGED", "renewal changed strong_etag", oldGrantGeneration);
    if (newGrant->contentEncoding != old.contentEncoding)
        return stopFailure("IDENTITY_ENCODING_REQUIRED", "renewal changed content_encoding",
                           oldGrantGeneration);
    if (newGrant->grantId == old.grantId || newGrant->renewalHandle == old.renewalHandle ||
        newGrant->mediaUrl == old.mediaUrl) {
        return stopFailure("RENEWAL_NOT_ROTATED",
                           "renewal did not rotate grant id, handle and media URL",
                           oldGrantGeneration);
    }
    const uint64_t newGeneration = old.grantGeneration + 1;
    media::DirectPlayBinding candidate;
    if (!directPlayBindingFromGrant(*newGrant, old.scopeKey, old.fileId, newGeneration,
                                    candidate)) {
        return stopFailure("INVALID_RENEWAL", "renewal answer failed binding validation",
                           oldGrantGeneration);
    }
    renewalCandidate_ = std::move(candidate);
    renewalCandidateGeneration_ = newGeneration;
    renewalCandidateSeekEpoch_ = seekEpoch_;
    renewalCandidateOffset_ = firstMissingByte_;
    probeDispatched_ = false;
    DirectPlayRenewalDecision out =
        decision(DirectPlayRenewalAction::ProbeNewUrl, oldGrantGeneration);
    out.newGrantGeneration = newGeneration;
    out.probeOffset = renewalCandidateOffset_;
    out.detail =
        "renewal validated; probe the new URL at the current first missing byte before rotation";
    return out;
}

DirectPlayRenewalDecision DirectPlayRenewalCoordinator::validateProbeAt(
    int64_t nowNs, int64_t seekEpochAtProbe, int64_t offset,
    const DirectPlayRangeValidation& validation) {
    if (!active_ || stopped_) return decision(DirectPlayRenewalAction::StaleIgnored);
    if (deadline_.active() && nowNs >= deadline_.deadlineNs()) return deadlineDecision(nowNs);
    if (!renewalActive_ || !renewalCandidate_)
        return decision(DirectPlayRenewalAction::StaleIgnored, renewalOldGeneration_);
    if (seekEpochAtProbe != seekEpoch_ || offset != firstMissingByte_) {
        // A seek superseded this probe, not the renewal: keep the candidate
        // and re-probe at the new current first missing byte.
        renewalCandidateSeekEpoch_ = seekEpoch_;
        renewalCandidateOffset_ = firstMissingByte_;
        probeDispatched_ = false;
        DirectPlayRenewalDecision out =
            decision(DirectPlayRenewalAction::ProbeNewUrl, renewalOldGeneration_);
        out.newGrantGeneration = renewalCandidateGeneration_;
        out.probeOffset = renewalCandidateOffset_;
        out.detail = "probe was superseded by a seek; re-probe at current first missing byte";
        return out;
    }
    if (!validation.ok) {
        return stopFailure(strictReason(validation.reasonCode, "RANGE_UNSUPPORTED"),
                           validation.reasonCode.empty()
                               ? std::string("new URL probe was refused")
                               : validation.reasonCode,
                           renewalOldGeneration_);
    }
    if (validation.rangeStart != offset || validation.rangeEnd < validation.rangeStart) {
        return stopFailure("RANGE_UNSUPPORTED",
                           "new URL probe did not validate at the first missing byte",
                           renewalOldGeneration_);
    }
    if (validation.totalLength != renewalCandidate_->byteLength)
        return stopFailure("LENGTH_CHANGED", "new URL total length does not match the grant",
                           renewalOldGeneration_);
    if (!strongEtag(validation.strongEtag) ||
        validation.strongEtag != renewalCandidate_->strongEtag) {
        return stopFailure("VALIDATOR_CHANGED",
                           "new URL validator does not preserve the pinned grant validator",
                           renewalOldGeneration_);
    }
    if (!identityEncoding(validation.contentEncoding))
        return stopFailure("IDENTITY_ENCODING_REQUIRED", "new URL is not identity encoded",
                           renewalOldGeneration_);
    if (!sameResource(validation.effectiveUrl, renewalCandidate_->mediaUrl))
        return stopFailure("UNTRUSTED_ORIGIN", "new URL is not the granted media resource",
                           renewalOldGeneration_);
    // Atomic rotation: only after validation. Previously validated committed
    // bytes stay; old uncommitted data and requests are fenced by the
    // generation/epoch advance. The single lane restarts at the validated
    // first missing byte and the refill deadline is untouched.
    const uint64_t oldGeneration = renewalOldGeneration_;
    activeGrant_ = *renewalCandidate_;
    activeGrant_.grantGeneration = renewalCandidateGeneration_;
    renewalCandidate_.reset();
    renewalActive_ = false;
    renewalOldGeneration_ = 0;
    probeDispatched_ = false;
    activeRequests_.clear();
    ++renewalsCompleted_;
    ++laneRestarts_;
    ++seekEpoch_;
    DirectPlayRenewalDecision out =
        decision(DirectPlayRenewalAction::RotateAndRestart, oldGeneration);
    out.newGrantGeneration = activeGrant_.grantGeneration;
    out.probeOffset = firstMissingByte_;
    out.probeEnd = validation.rangeEnd;
    out.detail = "grant generation rotated; single lane restarted at first missing byte";
    return out;
}

DirectPlayRenewalDecision DirectPlayRenewalCoordinator::onProbeResult(
    uint64_t attempt, uint64_t oldGrantGeneration, int64_t seekEpochAtProbe, int64_t offset,
    const DirectPlayRangeValidation& validation, int64_t nowNs) {
    if (!active_ || stopped_) return decision(DirectPlayRenewalAction::StaleIgnored);
    if (attempt != attempt_ || !renewalActive_ || oldGrantGeneration != renewalOldGeneration_ ||
        !renewalCandidate_) {
        return decision(DirectPlayRenewalAction::StaleIgnored, renewalOldGeneration_);
    }
    return validateProbeAt(nowNs, seekEpochAtProbe, offset, validation);
}

DirectPlayRenewalDecision DirectPlayRenewalCoordinator::onDeadlineCheck(int64_t nowNs) {
    if (!active_) return decision(DirectPlayRenewalAction::None);
    if (deadline_.active() && nowNs >= deadline_.deadlineNs()) return deadlineDecision(nowNs);
    return decision(DirectPlayRenewalAction::None, renewalOldGeneration_);
}

} // namespace ether
