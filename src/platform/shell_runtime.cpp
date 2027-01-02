#include "platform/crash_handler.hpp"
#include "platform/shell_runtime.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iostream>
#include <optional>
#include <set>
#include <string>

#include <nlohmann/json.hpp>

#include "media/media_source.hpp"
#include "media/redact.hpp"
#include "platform/diagnostics.hpp"
#include "ui/element.hpp"
#include "ui/exit_confirm.hpp"
#include "ui/layout.hpp"
#include "ui/strings.hpp"
#include "ui/theme.hpp"
#include "ui/top_bar.hpp"
#include "ui/display_store.hpp"

namespace debugapi {

// The one /state projection of a ui tree. It lives with the runtime rather than
// with the HTTP server: every target that publishes /state links this runtime.
void appendElementTree(const ui::Element& root, std::vector<Element>& out) {
    ui::visitPreorder(root, [&out](const ui::Element& e, const ui::Element* parent) {
        Element element;
        element.type = std::string(ui::elementTypeName(e.type));
        element.id = e.id;
        // A pasted link is a capability, and an editor's element text carries it
        // verbatim. The diagnostic snapshot is a boundary to the outside world,
        // so it publishes the redacted spelling: the transport value stays in the
        // model, the signature never leaves the app.
        element.text = media::redactText(e.text);
        element.x = e.rect.x;
        element.y = e.rect.y;
        element.w = e.rect.w;
        element.h = e.rect.h;
        element.visible = e.visible;
        if (parent) element.parentId = parent->id;
        out.push_back(std::move(element));
    });
}

} // namespace debugapi

namespace platform {
namespace {

// Route vocabulary for the recorder: the runtime's route strings, once, so an
// event never carries a free-form route name.
RouteId routeIdOf(const std::string& route) {
    // "shell" is no longer a route: the M2 component is not navigable.
    if (route == "home") return RouteId::Home;
    if (route == "sources") return RouteId::Sources;
    if (route == "add-source") return RouteId::AddSource;
    if (route == "detail") return RouteId::Detail;
    if (route == "hello") return RouteId::Hello;
    if (route == "spike") return RouteId::Spike;
    return RouteId::None;
}

// A resume point as a remote-readable timestamp: "41:12", "1:02:33".
std::string timestampLabel(std::int64_t positionNs) {
    const std::int64_t seconds = positionNs > 0 ? positionNs / 1'000'000'000LL : 0;
    char text[16];
    if (seconds >= 3600)
        std::snprintf(text, sizeof text, "%lld:%02lld:%02lld",
                      static_cast<long long>(seconds / 3600),
                      static_cast<long long>((seconds % 3600) / 60),
                      static_cast<long long>(seconds % 60));
    else
        std::snprintf(text, sizeof text, "%lld:%02lld",
                      static_cast<long long>(seconds / 60),
                      static_cast<long long>(seconds % 60));
    return text;
}

// Stable identity of one saved link: its opaque source id (derived from the
// exact URI), never a row index, redacted label or mutable delivery path.
std::string sourceStableId(const media::MediaSource& source) {
    return source.sourceId.empty() ? media::sourceIdFor(source.uri) : source.sourceId;
}

std::string sourceIdForUri(const std::string& uri) {
    return media::sourceIdFor(media::SourceResolver::normalizeScheme(uri));
}

const media::MediaSource* findSourceById(const std::vector<media::MediaSource>& sources,
                                         const std::string& sourceId) {
    if (sourceId.empty()) return nullptr;
    for (const media::MediaSource& source : sources) {
        if (sourceStableId(source) == sourceId) return &source;
    }
    return nullptr;
}

const media::MediaSource* findSourceByKey(const std::vector<media::MediaSource>& sources,
                                          const std::string& key) {
    if (key.empty()) return nullptr;
    if (const media::MediaSource* byId = findSourceById(sources, key)) return byId;
    const std::string normalized = media::SourceResolver::normalizeScheme(key);
    for (const media::MediaSource& source : sources) {
        if (source.uri == key || source.uri == normalized) return &source;
    }
    for (const media::MediaSource& source : sources) {
        if (source.versionId == key || source.resourceIdentity == key) return &source;
    }
    return nullptr;
}

// The saved model's exact identity for one version: the stable saved-source id,
// never a list ordinal or a label that two signed links can share.
std::string versionIdentity(const media::MediaSource& source) {
    return sourceStableId(source);
}

// What distinguishes one saved version from another: the version id when the
// model has one, the redacted delivery path, and the source type.
std::string versionLabel(const media::MediaSource& source) {
    std::string label;
    if (!source.versionId.empty()) label = source.versionId + " - ";
    label += media::redactUri(source.uri);
    label += " (";
    label += media::SourceResolver::typeName(source.type);
    label += ")";
    return label;
}

// Real edition facts from GET /api/v2/catalog/items/{id} (§5.3); nothing is
// inferred when a field is empty. file_id stays the row identity.
std::string catalogueVersionLabel(const ether::MediaVersion& version) {
    std::string label;
    const auto append = [&label](const std::string& part) {
        if (part.empty()) return;
        if (!label.empty()) label += "  ·  ";
        label += part;
    };
    const auto decimal = [](int64_t n, int64_t unit) {
        const auto tenth = (n % unit) * 10 / unit;
        return std::to_string(n / unit) + (tenth ? "." + std::to_string(tenth) : "");
    };
    const std::string& releaseTitle =
        !version.releaseName.empty() ? version.releaseName : version.fileName;
    const auto withReleaseLine = [&releaseTitle](std::string summary) {
        if (releaseTitle.empty()) return summary.empty() ? std::string("Ether edition") : summary;
        if (summary.empty()) return releaseTitle;
        return summary + "\n" + releaseTitle;
    };
    if (!version.qualityLabel.empty()) {
        append(version.qualityLabel);
        if (!version.dynamicRange.empty()) {
            const std::string& ql = version.qualityLabel;
            if (ql.find("DV") == std::string::npos && ql.find("Dolby") == std::string::npos &&
                ql.find("HDR") == std::string::npos && ql.find("HLG") == std::string::npos &&
                version.dynamicRange != "SDR") {
                append(version.dynamicRange);
            }
        }
        if (version.isPack && version.qualityLabel.find("Pack") == std::string::npos)
            append(version.packLabel.empty() ? std::string("Season Pack") : version.packLabel);
        if (version.isPack && version.fileSize == 0 && version.packSizeBytes >= 1'000'000'000)
            append("Pack " + decimal(version.packSizeBytes, 1'000'000'000) + " GB");
        else if (version.isPack && version.fileSize == 0 && version.packSizeBytes >= 1'000'000)
            append("Pack " + decimal(version.packSizeBytes, 1'000'000) + " MB");
        return withReleaseLine(std::move(label));
    }
    append(version.resolution);
    if (!version.dynamicRange.empty() && version.dynamicRange != "SDR")
        append(version.dynamicRange);
    else if (version.hdr)
        append("HDR");
    if (version.isPack)
        append(version.packLabel.empty() ? std::string("Season Pack") : version.packLabel);
    std::string codecs = version.videoCodec;
    if (!version.audioCodec.empty()) {
        if (!codecs.empty()) codecs += "/";
        codecs += version.audioCodec;
    }
    append(codecs);
    append(version.container);
    if (version.durationSeconds > 0) {
        const auto minutes = version.durationSeconds / 60;
        std::string duration;
        if (minutes >= 60) duration = std::to_string(minutes / 60) + "h";
        if (minutes % 60) {
            if (!duration.empty()) duration += " ";
            duration += std::to_string(minutes % 60) + "m";
        }
        append(minutes ? duration : std::to_string(version.durationSeconds) + "s");
    }
    if (version.fileSize >= 1'000'000'000)
        append(decimal(version.fileSize, 1'000'000'000) + " GB");
    else if (version.fileSize >= 1'000'000)
        append(decimal(version.fileSize, 1'000'000) + " MB");
    else if (version.fileSize > 0)
        append(std::to_string(version.fileSize) + " bytes");
    else if (version.isPack && version.packSizeBytes >= 1'000'000'000)
        append("Pack " + decimal(version.packSizeBytes, 1'000'000'000) + " GB");
    else if (version.isPack && version.packSizeBytes >= 1'000'000)
        append("Pack " + decimal(version.packSizeBytes, 1'000'000) + " MB");
    if (version.bitrateKbps > 0) append(decimal(version.bitrateKbps, 1000) + " Mbps");
    return withReleaseLine(std::move(label));
}

// The recorder keeps a category, never a link: what kind of source this is.
SourceCategory sourceCategoryOf(media::SourceType type) {
    switch (type) {
        case media::SourceType::LocalFile: return SourceCategory::LocalFile;
        case media::SourceType::Http: return SourceCategory::Http;
        case media::SourceType::Ether: return SourceCategory::Ether;
        default: return SourceCategory::Unknown;
    }
}

std::int64_t steadyNsNow() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// What a session-only source mutation says in the command result and on the
// screen. One spelling: nothing durable exists for it to be written to.
constexpr const char* kSessionOnlyReason = "session only: nothing durable was written";
constexpr const char* kSessionOnlyStatus = "This change is for this session only";
// Must match Application::kResumeOfferMinNs (owner ruling 8 / P0-7): a
// checkpoint is offerable at or above 10 seconds for a known, unwatched
// identity. Kept here because application.hpp includes this header.
constexpr std::int64_t kResumeOfferMinNs = 10'000'000'000LL;

std::string lowerAscii(std::string text) {
    for (char& c : text)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

bool droppedEtherSection(const ether::HomeSection& section) {
    // Show Ether's Continue Watching and Returning Shows on Home.
    (void)section;
    return false;
}

std::string etherSectionTitle(const ether::HomeSection& section) {
    auto fallback = [&section]() {
        std::string type = section.sectionType;
        for (char& c : type)
            if (c == '_') c = ' ';
        const std::string lower = lowerAscii(type);
        if (type.empty() || lower == "continue watching" || lower == "returning shows")
            return std::string(ui::strings::kEtherCatalogueFallback);
        return type;
    };
    const bool isContinueWatching =
        lowerAscii(section.sectionType) == "continue_watching" ||
        lowerAscii(section.title) == "continue watching" ||
        lowerAscii(section.title) == "continue_watching";
    if (isContinueWatching) return "Continue Watching";
    if (section.title.empty()) return fallback();
    const std::string lower = lowerAscii(section.title);
    if (lower == "returning shows" || lower == "returning_shows")
        return "Returning Shows";
    return section.title;
}

bool resumeOfferable(const media::LibraryEntry& entry) {
    return entry.identityStrength != media::IdentityStrength::Unknown && !entry.watched &&
           entry.positionNs >= kResumeOfferMinNs;
}

std::uint64_t hashText(std::string_view text, std::uint64_t seed = 1469598103934665603ULL) {
    std::uint64_t h = seed;
    for (unsigned char c : text) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

std::uint64_t mixHash(std::uint64_t h, std::uint64_t v) {
    h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    return h;
}

bool parsePrefixedIndex(std::string_view id, std::string_view prefix, std::size_t& out) {
    if (id.rfind(prefix, 0) != 0) return false;
    std::string_view digits = id.substr(prefix.size());
    if (digits.empty()) return false;
    std::size_t value = 0;
    for (char c : digits) {
        if (c < '0' || c > '9') return false;
        value = value * 10 + static_cast<std::size_t>(c - '0');
    }
    out = value;
    return true;
}

std::uint64_t homeInteractionSignature(const ui::HomeModel& model) {
    std::uint64_t h = 1469598103934665603ULL;
    h = mixHash(h, model.continueWatching.size());
    for (const ui::HomeCard& card : model.continueWatching)
        h = mixHash(h, hashText("cw:" + card.id));
    h = mixHash(h, model.recentlyAdded.size());
    for (const ui::HomeCard& card : model.recentlyAdded)
        h = mixHash(h, hashText("ra:" + card.id));
    h = mixHash(h, model.etherSections.size());
    for (const ui::HomeRow& section : model.etherSections) {
        h = mixHash(h, hashText("sec:" + section.sectionId));
        for (const ui::HomeCard& card : section.cards)
            h = mixHash(h, hashText("ec:" + card.id));
    }
    return h;
}

std::uint64_t detailInteractionSignature(const ui::DetailModel& model) {
    std::uint64_t h = 1469598103934665603ULL;
    h = mixHash(h, hashText("item:" + model.itemId));
    h = mixHash(h, hashText("pref:" + model.preferredVersionId));
    h = mixHash(h, hashText("link:" + model.linkProblem));
    h = mixHash(h, model.checkpointNs.value_or(model.resumePositionNs));
    h = mixHash(h, model.alternateResumeNs.value_or(0));
    h = mixHash(h, model.versions.size());
    for (const ui::DetailVersion& version : model.versions) {
        h = mixHash(h, hashText("v:" + version.row.id));
        h = mixHash(h, version.row.available ? 1 : 0);
    }
    if (model.isSeriesView) {
        h = mixHash(h, 0x534552ULL);
        h = mixHash(h, static_cast<std::uint64_t>(model.selectedSeasonNumber + 10));
        h = mixHash(h, hashText("p:" + model.primaryEpisodeId));
        h = mixHash(h, model.seasons.size());
        for (const ui::DetailSeasonTab& s : model.seasons)
            h = mixHash(h, static_cast<std::uint64_t>(s.seasonNumber + 10));
        h = mixHash(h, model.episodes.size());
        for (const ui::DetailEpisodeCard& ep : model.episodes)
            h = mixHash(h, hashText("e:" + ep.id));
    }
    return h;
}

std::vector<ui::RatingChip> buildRatingChips(const std::vector<ether::RatingBadge>& badges,
                                             double ratingImdb, double ratingTmdb,
                                             int ratingRtCritic, int ratingRtAudience,
                                             double ratingMal, int ratingAnilist) {
    auto fmtOneDecimal = [](double v) {
        char buf[16];
        std::snprintf(buf, sizeof(buf), "%.1f", v);
        return std::string(buf);
    };
    auto findSource = [&](std::string_view src) -> const ether::RatingBadge* {
        for (const auto& b : badges) {
            if (b.source == src && !b.display.empty()) return &b;
        }
        return nullptr;
    };
    std::vector<ui::RatingChip> out;
    auto push = [&](std::string src, std::string lbl, int score) {
        if (out.size() < 3) out.push_back(ui::RatingChip{std::move(src), std::move(lbl), score});
    };

    // 1. IMDb (gold)
    if (const auto* b = findSource("imdb")) {
        push("imdb", "IMDb " + b->display, static_cast<int>(b->score));
    } else if (ratingImdb > 0.05) {
        push("imdb", "IMDb " + fmtOneDecimal(ratingImdb), static_cast<int>(ratingImdb * 10.0));
    }
    // 2. Rotten Tomatoes Critics (tomato red / green)
    if (const auto* b = findSource("rt_critic")) {
        push("rt_critic", "RT " + b->display, static_cast<int>(b->score));
    } else if (ratingRtCritic > 0) {
        push("rt_critic", "RT " + std::to_string(ratingRtCritic) + "%", ratingRtCritic);
    }
    // 3. Anime score: MyAnimeList or AniList (azure)
    if (const auto* b = findSource("mal")) {
        push("mal", "MAL " + b->display, static_cast<int>(b->score));
    } else if (ratingMal > 0.05) {
        push("mal", "MAL " + fmtOneDecimal(ratingMal), static_cast<int>(ratingMal * 10.0));
    } else if (const auto* b = findSource("anilist")) {
        push("anilist", "AniList " + b->display, static_cast<int>(b->score));
    } else if (ratingAnilist > 0) {
        push("anilist", "AniList " + std::to_string(ratingAnilist) + "%", ratingAnilist);
    }
    // 4. Rotten Tomatoes Audience (if room for a 3rd pill)
    if (out.size() < 3) {
        if (const auto* b = findSource("rt_audience")) {
            push("rt_audience", "Audience " + b->display, static_cast<int>(b->score));
        } else if (ratingRtAudience > 0) {
            push("rt_audience", "Audience " + std::to_string(ratingRtAudience) + "%",
                 ratingRtAudience);
        }
    }
    // 5. TMDB fallback when no external provider ratings are cached yet
    if (out.empty()) {
        if (const auto* b = findSource("tmdb")) {
            push("tmdb", "TMDB " + b->display, static_cast<int>(b->score));
        } else if (ratingTmdb > 0.05) {
            push("tmdb", "TMDB " + fmtOneDecimal(ratingTmdb), static_cast<int>(ratingTmdb * 10.0));
        }
    }
    return out;
}

bool isOpaqueEtherLabel(std::string_view label) {
    if (label.empty()) return true;
    if (label == "Ether direct play" || label == "Ether catalogue" || label == "Ether edition" ||
        label == "Ether")
        return true;
    if (label.rfind("ether:", 0) == 0 || label.rfind("ether-direct|", 0) == 0) return true;
    return false;
}
const char* subtitlePathName(SubtitlePath path) {
    switch (path) {
        case SubtitlePath::EmbeddedText: return "embedded-text";
        case SubtitlePath::EmbeddedBitmap: return "embedded-bitmap";
        case SubtitlePath::Sidecar: return "sidecar";
        case SubtitlePath::None: break;
    }
    return nullptr;
}

} // namespace

std::string playerSnapshotJson(const player::PipelineStats& stats,
                               const PlayerDiagnostics& diagnostics) {
    using nlohmann::json;
    json player = json::object();
    try {
        player = json::parse(player::pipelineStatsJson(stats));
    } catch (const std::exception&) {
        player = json::object();
    }
    json inventory = json::array();
    for (const SubtitleEntry& e : diagnostics.subtitleInventory)
        inventory.push_back({{"streamIndex", e.streamIndex}, {"codec", e.codec}});
    player["subtitleInventory"] = std::move(inventory);
    const char* path = subtitlePathName(diagnostics.servedPath);
    player["servedPath"] = path ? json(path) : json(nullptr);
    player["cueCounts"] = {{"packets", diagnostics.packets},
                           {"decoded", diagnostics.decoded},
                           {"bitmapBuffered", diagnostics.bitmapBuffered}};
    player["cue"] = {{"visible", diagnostics.cueVisible},
                     {"x", diagnostics.cueRect.x},
                     {"y", diagnostics.cueRect.y},
                     {"w", diagnostics.cueRect.w},
                     {"h", diagnostics.cueRect.h},
                     {"ptsNs", diagnostics.cuePtsNs}};
    player["trackStates"] = {
        {"audioStreamIndex", diagnostics.audioStreamIndex ? json(*diagnostics.audioStreamIndex) : json(nullptr)},
        {"subtitleStreamIndex", diagnostics.subtitleStreamIndex ? json(*diagnostics.subtitleStreamIndex) : json(nullptr)}};
    return player.dump();
}

ShellRuntime::ShellRuntime(ui::FrameTime now, std::string sourcesPath, bool /*enableSources*/)
    : sourcesPath_(std::move(sourcesPath)) {
    // The model and both screens always exist: with no durable path they are
    // session-only (mutations report SessionOnly), never absent. Home is the
    // landing route and the source list is reached from it.
    std::string error;
    sourcesModel_.load(sourcesPath_, error); // missing file = empty list
    catalogue_ = std::make_unique<ether::CatalogueService>();
    etherSettings_ = catalogue_->settings();
    lastCatalogueRevision_ = catalogue_->revision();
    homeScreen_ = std::make_unique<ui::HomeScreen>(homeModel(), now);
    sourcesScreen_ = std::make_unique<ui::SourcesScreen>(sourcesModel_, now, true);
    searchScreen_ = std::make_unique<ui::SearchScreen>(searchItems(), now);
    invalidateChrome();
    publishPresentedInteraction(true);
}

std::string ShellRuntime::presentedTargetId() const {
    if (exitConfirm_) return exitConfirm_->focusedId();
    if (homeContextMenu_) return homeContextMenu_->focusedId();
    if (detailVersionMenu_) return detailVersionMenu_->focusedId();
    if (addScreen_) return addScreen_->focusedId();
    if (route_ == "detail" && detailScreen_) return detailScreen_->focusedId();
    if (route_ == "search" && searchScreen_) return searchScreen_->focusedId();
    if (route_ == "ether-settings" && etherSettingsScreen_) return etherSettingsScreen_->focusedId();
    if (route_ == "sources") {
        if (topBarFocused_) return topBarFocusId_;
        const std::string& focused = sourcesScreen_->focusedId();
        std::size_t index = 0;
        if (parsePrefixedIndex(focused, "source-", index)) {
            const auto& sources = sourcesModel_.sources();
            if (index < sources.size()) {
                const media::MediaSource& source = sources[index];
                return source.sourceId.empty() ? source.uri : source.sourceId;
            }
        }
        return focused;
    }
    if (isShelfRootRoute()) {
        if (topBarFocused_) return topBarFocusId_;
        // The retained row already knows the identity. Never rebuild a
        // catalogue or parse ordinal element IDs to dispatch a remote key.
        if (const auto* card = homeScreen_->focusedCard()) return "card:" + card->id;
        return homeScreen_->focusedId();
    }
    return homeScreen_ ? homeScreen_->focusedId() : std::string();
}

ShellRuntime::PresentedInteraction ShellRuntime::currentPresentedInteraction() const {
    PresentedInteraction out;
    if (exitConfirm_) out.owner = "exit-confirm";
    else if (homeContextMenu_) out.owner = "cw-menu";
    else if (detailVersionMenu_) out.owner = "ver-menu";
    else if (addScreen_) out.owner = "add-source";
    else if (route_ == "detail" && detailScreen_) out.owner = "detail";
    else if (route_ == "search" && searchScreen_) out.owner = "search";
    else if (route_ == "ether-settings" && etherSettingsScreen_) out.owner = "ether-settings";
    else if (route_ == "sources") out.owner = topBarFocused_ ? "topbar" : "sources";
    else if (isShelfRootRoute()) out.owner = topBarFocused_ ? "topbar" : route_;
    else out.owner = route_;
    out.target = presentedTargetId();
    const ui::Element* element =
        out.target.empty() ? nullptr : ui::findElement(activeRoot(), activeFocusedId());
    out.usable = element && element->visible && element->focusable && element->enabled;
    return out;
}

void ShellRuntime::publishPresentedInteraction(bool topologyChanged) {
    PresentedInteraction next = currentPresentedInteraction();
    std::lock_guard<std::mutex> lock(commandMutex_);
    const bool changed = topologyChanged || next.owner != presentedInteraction_.owner ||
                         next.target != presentedInteraction_.target ||
                         next.usable != presentedInteraction_.usable;
    const std::uint64_t revision = changed ? presentedInteraction_.revision + 1
                                           : presentedInteraction_.revision;
    presentedInteraction_ = next;
    presentedInteraction_.revision = revision;
}

bool ShellRuntime::interactionStillPresented(const Command& cmd) const {
    std::lock_guard<std::mutex> lock(commandMutex_);
    if (cmd.interactionRevision != presentedInteraction_.revision) return false;
    if (cmd.interactionOwner != presentedInteraction_.owner) return false;
    if (cmd.interactionTarget != presentedInteraction_.target) return false;
    if (cmd.interactionUsable != presentedInteraction_.usable) return false;
    if (cmd.key == ui::RemoteKey::Enter && !presentedInteraction_.usable) return false;
    return true;
}

void ShellRuntime::setArtworkCacheDirectory(std::string dir) {
    artwork_.setCacheDirectory(std::move(dir));
}

void ShellRuntime::setEtherSession(ether::EtherSession session) {
    if (!catalogue_) catalogue_ = std::make_unique<ether::CatalogueService>();
    const std::string staleDetailId = etherDetailContentId_;
    const bool wasShowingEtherDetail =
        route_ == "detail" && detailScreen_ && !staleDetailId.empty() &&
        (detailItemId_ == staleDetailId || detailItemId_.rfind("ether-direct|", 0) == 0);
    cancelPendingEtherGrant();
    pendingPlay_.reset();
    cancelPendingEtherRenewals();
    activePlaybackItemId_.clear();
    nextEpisodeRequestId_ = 0;
    nextEpisode_.reset();
    nextPrewarmRequestId_ = 0;
    nextPrewarmItemId_.clear();
    prewarmedNextBinding_.reset();
    prewarmedNextItemId_.clear();
    etherGrantStatus_.clear();
    etherGrantReasonCode_.clear();
    etherSettings_ = session.settings();
    artworkTransport_ = session.transport();
    artwork_.configure(etherSettings_, artworkTransport_);
    authFlow_ = std::make_unique<ether::AuthFlowService>(artworkTransport_);
    catalogue_->applySession(std::move(session));
    // A new session generation fences every old-scope/credential Detail result
    // and clears the stale Detail tracking (never leave old-scope metadata on
    // screen under the new connection).
    cancelEtherDetailRequest();
    clearEtherDetailTracking();
    if (wasShowingEtherDetail) {
        detailScreen_.reset();
        detailItemId_.clear();
        detailVersions_.clear();
        detailSources_.clear();
        enterRoute(detailReturnRoute_);
    }
    lastCatalogueRevision_ = 0; // force the next step/frame to rebuild
    const ui::FrameTime now = std::chrono::steady_clock::now();
    refreshHome(now);
    refreshSearch();
    if (detailScreen_) refreshDetail(now);
    invalidateChrome();
}

void ShellRuntime::setEtherSettingsSink(
    std::function<void(const ether::EtherSettings&)> sink) {
    etherSettingsSink_ = std::move(sink);
}

void ShellRuntime::setEtherSettingsPersistence(std::string path) {
    settingsPersistenceConfigured_ = true;
    settingsWriter_ = std::make_unique<ether::SettingsWriter>(std::move(path));
    activeSettingsSaveId_ = 0;
    settingsSavePending_ = false;
    pendingEtherSettings_ = {};
    settingsSaveState_ = EtherSettingsSaveState::Idle;
    settingsSaveError_.clear();
}

EtherSettingsSaveStatus ShellRuntime::etherSettingsSaveStatus() const {
    return EtherSettingsSaveStatus{settingsSaveState_, settingsSaveError_};
}

std::string ShellRuntime::etherSettingsSaveText() const {
    const auto sanitize = [this](std::string text) {
        for (const std::string* secret : {&etherSettings_.token, &pendingEtherSettings_.token}) {
            if (secret->empty()) continue;
            std::size_t at = 0;
            while ((at = text.find(*secret, at)) != std::string::npos) {
                text.replace(at, secret->size(), "***");
                at += 3;
            }
        }
        return media::redactText(text);
    };
    switch (settingsSaveState_) {
        case EtherSettingsSaveState::Idle:
            return {};
        case EtherSettingsSaveState::Saving:
            return "Saving Ether settings...";
        case EtherSettingsSaveState::Saved:
            return "Ether settings saved";
        case EtherSettingsSaveState::Failed:
            return "Ether settings not saved: " +
                   sanitize(settingsSaveError_.empty() ? std::string("write failed")
                                                       : settingsSaveError_);
        case EtherSettingsSaveState::SessionOnly:
            return "Ether settings applied for this session only (not saved): " +
                   sanitize(settingsSaveError_.empty() ? std::string("no durable state directory")
                                                       : settingsSaveError_);
        case EtherSettingsSaveState::DurabilityUncertain:
            return "Ether settings may not be durable: " + sanitize(settingsSaveError_);
    }
    return {};
}

std::string ShellRuntime::etherProfileScope() const {
    return ether::catalogueScopeFor(etherSettings_).key();
}

const ui::Element& ShellRuntime::activeRoot() const {
    if (exitConfirm_) return exitConfirm_->root();
    if (homeContextMenu_) return homeContextMenu_->root();
    if (detailVersionMenu_) return detailVersionMenu_->root();
    if (route_ == "add-source" && addScreen_) return addScreen_->root();
    if (route_ == "detail" && detailScreen_) return detailScreen_->root();
    if (route_ == "search" && searchScreen_) return searchScreen_->root();
    if (route_ == "ether-settings" && etherSettingsScreen_) return etherSettingsScreen_->root();
    if (isRootRoute()) {
        ensureChrome();
        return chromeRoot_;
    }
    return homeScreen_->root();
}

const std::string& ShellRuntime::activeFocusedId() const {
    if (exitConfirm_) return exitConfirm_->focusedId();
    if (homeContextMenu_) return homeContextMenu_->focusedId();
    if (detailVersionMenu_) return detailVersionMenu_->focusedId();
    if (route_ == "add-source" && addScreen_) return addScreen_->focusedId();
    if (route_ == "detail" && detailScreen_) return detailScreen_->focusedId();
    if (route_ == "search" && searchScreen_) return searchScreen_->focusedId();
    if (route_ == "ether-settings" && etherSettingsScreen_) return etherSettingsScreen_->focusedId();
    if (route_ == "sources") {
        if (topBarFocused_) return topBarFocusId_;
        return sourcesScreen_->focusedId();
    }
    if (isShelfRootRoute()) {
        if (topBarFocused_) return topBarFocusId_;
        return homeScreen_->focusedId();
    }
    return homeScreen_->focusedId();
}

const ui::Element& ShellRuntime::root() const { return activeRoot(); }

const std::string& ShellRuntime::focusedId() const { return activeFocusedId(); }

void ShellRuntime::setLibrary(std::shared_ptr<const media::LibraryStore> library) {
    if (library_ == library) return;
    const bool first = !library_;
    library_ = std::move(library);
    // A library snapshot carries its own committed pins; reconcile them so a
    // cold Continue Watching route can resolve its exact Ether selector without
    // waiting for a separate setter.
    if (library_) {
        for (const media::DirectPlayPin& pin : library_->pins()) {
            if (!pin.pinned()) continue;
            const auto existing = durablePins_.find(pin.identityKey());
            if (existing == durablePins_.end() ||
                pin.updatedAtMs >= existing->second.updatedAtMs)
                durablePins_[pin.identityKey()] = pin;
        }
    }
    const ui::FrameTime now = std::chrono::steady_clock::now();
    // The first committed library is the app's landing state: rebuild Home so
    // Continue Watching leads. Later updates keep the card the viewer is on.
    if (first) {
        const ui::HomeModel model = homeModel();
        homeInteractionSignature_ = homeInteractionSignature(model);
        homeScreen_ = std::make_unique<ui::HomeScreen>(model, now);
        invalidateChrome();
        publishPresentedInteraction(true);
    } else {
        refreshHome(now);
    }
    refreshDetail(now);
    refreshSearch();
}

void ShellRuntime::setDirectPlayPins(std::vector<media::DirectPlayPin> pins) {
    for (media::DirectPlayPin& pin : pins) {
        if (!pin.pinned()) continue;
        const std::string key = pin.identityKey();
        const auto existing = durablePins_.find(key);
        if (existing == durablePins_.end() ||
            pin.updatedAtMs >= existing->second.updatedAtMs) {
            durablePins_[key] = std::move(pin);
        }
    }
    const ui::FrameTime now = std::chrono::steady_clock::now();
    refreshHome(now);
    refreshSearch();
    refreshDetail(now);
}

void ShellRuntime::setDirectPlayPinSink(
    std::function<void(const media::DirectPlayPin&)> sink) {
    directPlayPinSink_ = std::move(sink);
}

void ShellRuntime::setEtherRenewalResultSink(
    std::function<void(std::uint64_t, std::uint64_t, const media::DirectPlayBinding*,
                       const std::string&, const std::string&)> sink) {
    etherRenewalResultSink_ = std::move(sink);
}

const media::DirectPlayPin* ShellRuntime::lookupPin(const std::string& scopeKey,
                                                    const std::string& itemId) const {
    const media::DirectPlayPin* best = nullptr;
    const media::DirectPlayPin* bestWithResume = nullptr;
    int64_t bestResumeAt = -1;
    for (const auto& [key, pin] : durablePins_) {
        (void)key;
        if (pin.scopeKey != scopeKey || pin.itemId != itemId || !pin.pinned()) continue;
        if (best == nullptr || pin.updatedAtMs >= best->updatedAtMs) best = &pin;
        if (library_) {
            if (const media::LibraryEntry* entry = library_->find(pin.identityKey());
                entry != nullptr && !entry->watched && entry->positionNs > 0 &&
                entry->updatedAtMs >= bestResumeAt) {
                bestResumeAt = entry->updatedAtMs;
                bestWithResume = &pin;
            }
        }
    }
    return bestWithResume ? bestWithResume : best;
}

void ShellRuntime::publishDirectPlayPin(const media::DirectPlayBinding& binding,
                                        const std::string& title,
                                        const std::string& versionLabel) {
    if (!binding.pinned()) return;
    const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::system_clock::now().time_since_epoch())
                              .count();
    const media::DirectPlayPin pin =
        media::directPlayPinFromBinding(binding, title, versionLabel, nowMs);
    if (!pin.pinned()) return;
    durablePins_[pin.identityKey()] = pin;
    if (directPlayPinSink_) directPlayPinSink_(pin);
}

void ShellRuntime::setProbeSummary(ProbeSummary summary) {
    probeSummary_ = std::move(summary);
    refreshDetail(std::chrono::steady_clock::now());
}

ui::HomeModel ShellRuntime::homeModel() const {
    ui::HomeModel model;
    const auto page = catalogue_ ? catalogue_->cachedHomeShared() : nullptr;
    const auto scope = etherProfileScope();
    // Continue Watching: unfinished entries with an observed position, most
    // recent first (the library already orders by its last update). A watched
    // entry is retired from the rail, not merely drawn at 100%.
    // When Ether is connected with a loaded Home page, Ether's unified
    // Continue Watching rail (`home.continue`) is the single authoritative
    // top rail (enriched below with any fresher local checkpoint). That avoids
    // stacking a duplicate local Continue Watching rail above Ether's rail.
    // When Ether is not connected, local library checkpoints drive the rail.
    const bool etherConnected = catalogue_ && static_cast<bool>(page);
    if (library_ && !etherConnected) {
        for (const media::LibraryEntry& entry : library_->recent(library_->entries().size())) {
            if (entry.watched || entry.positionNs <= 0) continue;
            const auto selector = etherSelectorForItem(entry.id);
            ui::HomeCard card;
            card.id = entry.id;
            if (selector) {
                if (selector->scopeKey != scope) continue;
                card.title = etherEntryTitle(entry);
            } else {
                card.title =
                    entry.title.empty() ? media::redactUri(entry.sourceUri) : entry.title;
            }
            // Local Continue Watching cards carry the exact observed position
            // and duration; Home derives "%@ left" / "<n>% watched" from them.
            card.positionSeconds =
                static_cast<int>(entry.positionNs / 1'000'000'000LL);
            card.durationSeconds =
                entry.durationNs > 0 ? static_cast<int>(entry.durationNs / 1'000'000'000LL) : 0;
            if (entry.durationNs > 0)
                card.progressFraction =
                    static_cast<float>(entry.positionNs) / static_cast<float>(entry.durationNs);
            model.continueWatching.push_back(std::move(card));
            if (model.continueWatching.size() >= kMaxContinueWatching) break;
        }
    }
    // Recently Added: the saved sources, newest first. The store keeps insertion
    // order, so the last saved link is the newest one. Availability is the saved
    // model's own fact and is never upgraded here.
    // Recently Added: saved local sources when Ether is not loaded; when Ether
    // is connected, custom HTTP sources stay under Sources instead of burying
    // Ether's Continue Watching and shelves.
    if (!etherConnected) {
        for (auto it = sourcesModel_.sources().rbegin(); it != sourcesModel_.sources().rend(); ++it) {
            ui::HomeCard card;
            card.id = it->uri;
            // The viewer's label, not the transport value: a signed link's name
            // parameter (or its basename) is what the card says.
            card.title = media::displayTitle(it->uri);
            if (!it->available) card.subtitle = "unavailable";
            model.recentlyAdded.push_back(std::move(card));
        }
    }
    // Read-only Ether Home rows: preserve server section identity, label and
    // order; drop server watch-state rows (ruling 12) and never label a server
    // row Continue Watching. Deduplication is per row only (P0-4).
    model.etherStatus = catalogueStatusText();
    model.etherSaveStatus = etherSettingsSaveText();
    model.homeStatus = homeStatus_;
    if (catalogue_) {
        if (page) {
            const auto isContinueSection = [](const ether::HomeSection& section) {
                const std::string t = lowerAscii(section.sectionType);
                const std::string id = lowerAscii(section.id);
                const std::string title = lowerAscii(section.title);
                return t == "continue_watching" || id == "home.continue" ||
                       title == "continue watching" || title == "continue_watching";
            };
            const auto isUpNextSection = [](const ether::HomeSection& section) {
                const std::string t = lowerAscii(section.sectionType);
                const std::string id = lowerAscii(section.id);
                const std::string title = lowerAscii(section.title);
                return t == "returning_shows" || id == "home.ondeck" || id == "home.up_next" ||
                       title == "up next" || title == "returning shows" ||
                       title == "returning_shows";
            };
            const auto buildHomeCard = [this, &scope](const ether::TitleCard& item, bool upNextBadge) {
                ui::HomeCard card;
                card.id = item.contentId;
                card.title = item.title.empty() ? item.contentId : item.title;
                card.overview = item.overview;
                card.year = item.year;
                card.runtimeMinutes = item.runtimeMinutes;
                card.contentType = item.type;
                card.posterUrl = item.posterUrl;
                card.backdropUrl = item.backdropUrl;
                card.logoUrl = item.logoUrl;
                card.stillUrl = item.stillUrl;
                card.ratings = buildRatingChips(item.ratings, item.ratingImdb, item.ratingTmdb,
                                                item.ratingRtCritic, item.ratingRtAudience,
                                                item.ratingMal, item.ratingAnilist);
                const auto hasRichRating = [](const std::vector<ui::RatingChip>& chips) {
                    for (const auto& c : chips)
                        if (c.source != "tmdb") return true;
                    return false;
                };
                if (!hasRichRating(card.ratings) || card.logoUrl.empty()) {
                    const auto checkDetail = [&](const std::string& cid) {
                        if (cid.empty() || !catalogue_) return;
                        if (const auto d = catalogue_->cachedDetailShared(cid)) {
                            if (card.logoUrl.empty() && !d->logoUrl.empty())
                                card.logoUrl = d->logoUrl;
                            if (!hasRichRating(card.ratings)) {
                                auto dr = buildRatingChips(d->ratings, d->ratingImdb, d->ratingTmdb,
                                                           d->ratingRtCritic, d->ratingRtAudience,
                                                           d->ratingMal, d->ratingAnilist);
                                if (hasRichRating(dr) ||
                                    (card.ratings.empty() && !dr.empty()))
                                    card.ratings = std::move(dr);
                            }
                        }
                    };
                    checkDetail(item.contentId);
                    if ((!hasRichRating(card.ratings) || card.logoUrl.empty()) &&
                        !item.seriesId.empty())
                        checkDetail(item.seriesId);
                }
                if (!item.seriesTitle.empty()) card.seriesLabel = item.seriesTitle;
                if (item.seasonNumber > 0 && item.episodeNumber > 0) {
                    if (!card.seriesLabel.empty()) card.seriesLabel += " ";
                    card.seriesLabel += "S" + std::to_string(item.seasonNumber) + " E" +
                                        std::to_string(item.episodeNumber);
                }
                card.positionSeconds = static_cast<int>(item.positionSeconds);
                card.durationSeconds = static_cast<int>(item.durationSeconds);
                if (card.positionSeconds <= 0 && library_) {
                    for (const media::LibraryEntry& entry : library_->entries()) {
                        if (entry.watched || entry.positionNs <= 0) continue;
                        const auto selector = etherSelectorForItem(entry.id);
                        if (!selector || selector->scopeKey != scope ||
                            selector->itemId != item.contentId)
                            continue;
                        card.positionSeconds =
                            static_cast<int>(entry.positionNs / 1'000'000'000LL);
                        if (card.durationSeconds <= 0 && entry.durationNs > 0)
                            card.durationSeconds =
                                static_cast<int>(entry.durationNs / 1'000'000'000LL);
                        break;
                    }
                }
                if (card.durationSeconds > 0 && card.positionSeconds > 0)
                    card.progressFraction = static_cast<float>(card.positionSeconds) /
                                            static_cast<float>(card.durationSeconds);
                else if (upNextBadge || lowerAscii(item.itemSource) == "next_up")
                    card.badge = "UP NEXT";
                if (item.year > 0)
                    card.subtitle = std::to_string(item.year);
                else if (!item.type.empty())
                    card.subtitle = item.type;
                return card;
            };

            // Unified Apple TV Continue Watching rail: in-progress items first,
            // followed immediately by deduplicated Up Next (home.ondeck) episodes
            // so marking an episode watched brings the next episode straight in.
            ui::HomeRow cwRow;
            cwRow.kind = ui::HomeRowKind::Ether;
            cwRow.sectionId = "home.continue";
            cwRow.title = "Continue Watching";
            cwRow.thumbnail = true;
            std::set<std::string> cwSeen;
            for (const ether::HomeSection& section : page->sections) {
                if (droppedEtherSection(section) || !isContinueSection(section)) continue;
                for (const ether::TitleCard& item : section.items) {
                    if (item.contentId.empty() || !cwSeen.insert(item.contentId).second) continue;
                    cwRow.cards.push_back(buildHomeCard(item, false));
                    if (cwRow.cards.size() >= 20) break;
                }
                if (cwRow.cards.size() >= 20) break;
            }
            for (const ether::HomeSection& section : page->sections) {
                if (droppedEtherSection(section) || !isUpNextSection(section)) continue;
                for (const ether::TitleCard& item : section.items) {
                    if (cwRow.cards.size() >= 20) break;
                    if (item.contentId.empty() || !cwSeen.insert(item.contentId).second) continue;
                    cwRow.cards.push_back(buildHomeCard(item, true));
                }
            }
            if (!cwRow.cards.empty()) model.etherSections.push_back(std::move(cwRow));

            for (const ether::HomeSection& section : page->sections) {
                if (droppedEtherSection(section) || isContinueSection(section) ||
                    isUpNextSection(section)) {
                    continue;
                }
                ui::HomeRow row;
                row.kind = ui::HomeRowKind::Ether;
                row.sectionId = section.id.empty() ? section.sectionType : section.id;
                if (row.sectionId.empty()) row.sectionId = "section";
                row.title = etherSectionTitle(section);
                row.thumbnail = false;
                std::set<std::string> seen;
                for (const ether::TitleCard& item : section.items) {
                    if (item.contentId.empty() || !seen.insert(item.contentId).second) continue;
                    row.cards.push_back(buildHomeCard(item, false));
                    if (row.cards.size() >= 20) break;
                }
                if (!row.cards.empty()) model.etherSections.push_back(std::move(row));
            }
        }
    }
    // No rail is built from rank: the saved model carries no ranking and the
    // catalogue is not connected, so a "Top 10" would be a made-up order.
    return model;
}

void ShellRuntime::refreshHome(ui::FrameTime now) {
    homeDirty_ = false;
    if (!homeScreen_) return;
    if (route_ == "libraries" || route_ == "collections") {
        refreshActiveShelf(now);
        return;
    }
    const ui::HomeModel model = homeModel();
    const std::uint64_t signature = homeInteractionSignature(model);
    const bool topologyChanged = signature != homeInteractionSignature_;
    homeInteractionSignature_ = signature;
    homeScreen_->refresh(model, now);
    prefetchHomeArtwork();
    invalidateChrome();
    publishPresentedInteraction(topologyChanged);
}

void ShellRuntime::prefetchHomeArtwork() {
    if (!homeScreen_) return;
    artwork_.clearPrefetch();
    for (const auto& t : homeScreen_->prefetchTargets()) {
        artwork_.prefetch(t.url, t.hero);
    }
}

ui::HomeModel ShellRuntime::librariesModel() const {
    ui::HomeModel model;
    model.etherStatus = catalogueStatusText();
    model.etherSaveStatus = etherSettingsSaveText();
    if (!catalogue_) {
        model.homeStatus = "Connect Ether to browse libraries";
        return model;
    }
    const auto libs = catalogue_->cachedLibraries();
    if (!libs) {
        model.homeStatus = etherLibrariesError_.empty()
                               ? "Loading libraries\xE2\x80\xA6"
                               : etherLibrariesError_;
        return model;
    }
    if (libs->empty()) {
        model.homeStatus = "No libraries available";
        return model;
    }
    for (const ether::UserLibrary& lib : *libs) {
        const auto page = catalogue_->cachedLibrarySections(lib.id);
        if (!page) continue;
        for (const ether::HomeSection& section : page->sections) {
            if (section.items.empty()) continue;
            ui::HomeRow row;
            row.kind = ui::HomeRowKind::Ether;
            row.sectionId = "lib:" + lib.id + ":" + section.id;
            const std::string secTitle = etherSectionTitle(section);
            row.title = secTitle.empty() ? lib.name : (lib.name + " \xC2\xB7 " + secTitle);
            row.thumbnail = false;
            std::set<std::string> seen;
            for (const ether::TitleCard& item : section.items) {
                if (item.contentId.empty() || !seen.insert(item.contentId).second) continue;
                ui::HomeCard card;
                card.id = item.contentId;
                card.title = item.title.empty() ? item.contentId : item.title;
                card.overview = item.overview;
                card.year = item.year;
                card.runtimeMinutes = item.runtimeMinutes;
                card.contentType = item.type;
                card.posterUrl = item.posterUrl;
                card.backdropUrl = item.backdropUrl;
                card.logoUrl = item.logoUrl;
                card.stillUrl = item.stillUrl;
                card.ratings = buildRatingChips(item.ratings, item.ratingImdb, item.ratingTmdb,
                                                item.ratingRtCritic, item.ratingRtAudience,
                                                item.ratingMal, item.ratingAnilist);
                if (const auto d = catalogue_->cachedDetailShared(item.contentId)) {
                    if (card.logoUrl.empty() && !d->logoUrl.empty()) card.logoUrl = d->logoUrl;
                    bool hasRich = false;
                    for (const auto& c : card.ratings)
                        if (c.source != "tmdb") { hasRich = true; break; }
                    if (!hasRich) {
                        auto dr = buildRatingChips(d->ratings, d->ratingImdb, d->ratingTmdb,
                                                   d->ratingRtCritic, d->ratingRtAudience,
                                                   d->ratingMal, d->ratingAnilist);
                        if (!dr.empty()) card.ratings = std::move(dr);
                    }
                }
                if (item.year > 0) card.subtitle = std::to_string(item.year);
                else if (!item.type.empty()) card.subtitle = item.type;
                row.cards.push_back(std::move(card));
                if (row.cards.size() >= 20) break;
            }
            if (!row.cards.empty()) model.etherSections.push_back(std::move(row));
        }
    }
    if (model.etherSections.empty()) {
        model.homeStatus = "Loading library shelves\xE2\x80\xA6";
    }
    return model;
}

ui::HomeModel ShellRuntime::collectionsModel() const {
    ui::HomeModel model;
    model.etherStatus = catalogueStatusText();
    model.etherSaveStatus = etherSettingsSaveText();
    if (!catalogue_) {
        model.homeStatus = "Connect Ether to browse collections";
        return model;
    }
    if (!activeCollectionId_.empty()) {
        const auto items = catalogue_->cachedCollectionItems(activeCollectionId_);
        if (!items) {
            model.homeStatus = "Loading collection\xE2\x80\xA6";
            return model;
        }
        ui::HomeRow row;
        row.kind = ui::HomeRowKind::Ether;
        row.sectionId = "collection-items:" + activeCollectionId_;
        row.title = activeCollectionTitle_.empty() ? "Collection" : activeCollectionTitle_;
        row.thumbnail = false;
        for (const ether::TitleCard& item : *items) {
            ui::HomeCard card;
            card.id = item.contentId;
            card.title = item.title.empty() ? item.contentId : item.title;
            card.overview = item.overview;
            card.year = item.year;
            card.runtimeMinutes = item.runtimeMinutes;
            card.contentType = item.type;
            card.posterUrl = item.posterUrl;
            card.backdropUrl = item.backdropUrl;
            card.logoUrl = item.logoUrl;
            card.stillUrl = item.stillUrl;
            card.ratings = buildRatingChips(item.ratings, item.ratingImdb, item.ratingTmdb,
                                            item.ratingRtCritic, item.ratingRtAudience,
                                            item.ratingMal, item.ratingAnilist);
            if (const auto d = catalogue_->cachedDetailShared(item.contentId)) {
                if (card.logoUrl.empty() && !d->logoUrl.empty()) card.logoUrl = d->logoUrl;
                bool hasRich = false;
                for (const auto& c : card.ratings)
                    if (c.source != "tmdb") { hasRich = true; break; }
                if (!hasRich) {
                    auto dr = buildRatingChips(d->ratings, d->ratingImdb, d->ratingTmdb,
                                               d->ratingRtCritic, d->ratingRtAudience,
                                               d->ratingMal, d->ratingAnilist);
                    if (!dr.empty()) card.ratings = std::move(dr);
                }
            }
            if (item.year > 0) card.subtitle = std::to_string(item.year);
            else if (!item.type.empty()) card.subtitle = item.type;
            row.cards.push_back(std::move(card));
        }
        if (!row.cards.empty()) model.etherSections.push_back(std::move(row));
        else model.homeStatus = "This collection is empty";
        return model;
    }
    const auto server = catalogue_->cachedServerCollections();
    const auto personal = catalogue_->cachedPersonalCollections();
    if (!server && !personal) {
        model.homeStatus = etherCollectionsError_.empty()
                               ? "Loading collections\xE2\x80\xA6"
                               : etherCollectionsError_;
        return model;
    }
    std::map<std::string, ui::HomeRow> byLibrary;
    const auto addCol = [&](const ether::CollectionSummary& col) {
        const std::string group =
            col.libraryName.empty() ? (col.personal ? "My Collections" : "Collections")
                                    : col.libraryName;
        ui::HomeRow& row = byLibrary[group];
        if (row.sectionId.empty()) {
            row.kind = ui::HomeRowKind::Ether;
            row.sectionId = "collections:" + group;
            row.title = group;
            row.thumbnail = false;
        }
        ui::HomeCard card;
        card.id = (col.personal ? "col-user:" : "col-srv:") + col.libraryId + ":" + col.id;
        card.title = col.title.empty() ? "Collection" : col.title;
        card.overview = col.overview;
        card.posterUrl = col.posterUrl;
        card.backdropUrl = col.backdropUrl;
        if (col.itemCount > 0)
            card.badge = std::to_string(col.itemCount) +
                         (col.itemCount == 1 ? " title" : " titles");
        row.cards.push_back(std::move(card));
    };
    if (personal)
        for (const auto& c : *personal) addCol(c);
    if (server)
        for (const auto& c : *server) addCol(c);
    for (auto& [_, row] : byLibrary) {
        if (!row.cards.empty()) model.etherSections.push_back(std::move(row));
    }
    if (model.etherSections.empty()) {
        model.homeStatus = "No collections yet";
    }
    return model;
}

void ShellRuntime::refreshActiveShelf(ui::FrameTime now) {
    if (!homeScreen_) return;
    ui::HomeModel model = route_ == "libraries"     ? librariesModel()
                          : route_ == "collections" ? collectionsModel()
                                                    : homeModel();
    const std::uint64_t signature = homeInteractionSignature(model);
    const bool topologyChanged = signature != homeInteractionSignature_;
    homeInteractionSignature_ = signature;
    homeScreen_->refresh(model, now);
    prefetchHomeArtwork();
    invalidateChrome();
    publishPresentedInteraction(topologyChanged);
}

std::string ShellRuntime::catalogueStatusText() const {
    if (!catalogue_) return "Ether: not configured";
    const ether::CatalogueStatus status = catalogue_->status();
    switch (status.state) {
        case ether::CatalogueState::Unconfigured:
            return status.reason.empty() ? "Ether: not configured"
                                         : "Ether: not configured (" + status.reason + ")";
        case ether::CatalogueState::Loading:
            return "Ether: loading";
        case ether::CatalogueState::Loaded:
            return "Ether: loaded(" + std::to_string(status.count) + ")";
        case ether::CatalogueState::Offline:
            return "Ether: offline (" + status.reasonCode + ")";
        case ether::CatalogueState::Unauthorized:
            return "Ether: unauthorized (" + status.reasonCode + ")";
    }
    return "Ether: offline";
}

std::string ShellRuntime::selectedTabId() const {
    if (route_ == "sources") return std::string(ui::kTopBarSourcesId);
    if (route_ == "libraries") return std::string(ui::kTopBarLibrariesId);
    if (route_ == "collections") return std::string(ui::kTopBarCollectionsId);
    return std::string(ui::kTopBarHomeId);
}

ui::TopBarState ShellRuntime::topBarState() const {
    ui::TopBarState state;
    state.selectedTab = (route_ == "sources" || route_ == "libraries" || route_ == "collections")
                            ? route_
                            : "home";
    state.focusedId = topBarFocused_ ? topBarFocusId_ : std::string();
    state.dimmed = !topBarFocused_;
    ether::CatalogueState status = ether::CatalogueState::Unconfigured;
    if (catalogue_) status = catalogue_->status().state;
    switch (status) {
        case ether::CatalogueState::Unconfigured:
            state.etherState = std::string(ui::strings::kTopBarEtherNotConfigured);
            state.etherStateColor = ui::theme::kStatusUnconfigured;
            break;
        case ether::CatalogueState::Loading:
            state.etherState = std::string(ui::strings::kTopBarEtherLoading);
            state.etherStateColor = ui::theme::kStatusLoading;
            break;
        case ether::CatalogueState::Loaded:
            state.etherState = std::string(ui::strings::kTopBarEtherLoaded);
            state.etherStateColor = ui::theme::kStatusLoaded;
            break;
        case ether::CatalogueState::Unauthorized:
            state.etherState = std::string(ui::strings::kTopBarEtherUnauthorized);
            state.etherStateColor = ui::theme::kStatusOffline;
            break;
        case ether::CatalogueState::Offline:
            state.etherState = std::string(ui::strings::kTopBarEtherOffline);
            state.etherStateColor = ui::theme::kStatusOffline;
            break;
    }
    return state;
}

void ShellRuntime::ensureChrome() const {
    if (!isRootRoute() || chromeValid_) return;
    const ui::Element& base =
        route_ == "sources" ? sourcesScreen_->root() : homeScreen_->root();
    chromeRoot_ = base;
    if (topBarFocused_) {
        const auto* status = ui::findElement(chromeRoot_, "home-marquee-synopsis");
        if (status && status->text == "Loading…") {
            if (auto* add = ui::findElement(chromeRoot_, ui::HomeScreen::kAddCardId))
                add->style.visible = false;
        }
    }
    if (ui::Element* slot = ui::findElement(chromeRoot_, ui::kTopBarSlotId)) {
        slot->children.clear();
        slot->children.push_back(ui::buildTopBar(topBarState()));
    }
    ui::solveLayout(chromeRoot_,
                    ui::LayoutConstraints{ui::theme::kCanvasWidth, ui::theme::kCanvasHeight});
    chromeValid_ = true;
}

void ShellRuntime::focusTopBar() {
    topBarFocused_ = true;
    topBarFocusId_ = selectedTabId();
    invalidateChrome();
}

void ShellRuntime::backToHomeBookmark() {
    enterRoute("home");
    topBarFocused_ = homeBookmarkTopBar_;
    topBarFocusId_ = topBarFocused_ ? homeBookmarkTopBarId_ : selectedTabId();
    invalidateChrome();
}

void ShellRuntime::openEtherSettings() {
    if (!isRootRoute()) return;
    etherSettingsReturnRoute_ = route_;
    etherSettingsReturnViaBar_ = topBarFocused_;
    etherSettingsBarFocusId_ = topBarFocused_ ? topBarFocusId_ : std::string(ui::kTopBarEtherId);
    resetEtherDeviceAuth();
    etherSettingsScreen_ =
        std::make_unique<ui::EtherSettingsScreen>(etherSettings_, nativeImeAvailable_);
    enterRoute("ether-settings");
    if (etherSettingsScreen_->isQrModeActive() &&
        ether::checkSettings(etherSettings_).ok) {
        startEtherDeviceAuth(etherSettings_, std::chrono::steady_clock::now());
    }
}

void ShellRuntime::resetEtherDeviceAuth() {
    activeAuthStartId_ = 0;
    activeAuthPollId_ = 0;
    activeAuthPasswordId_ = 0;
    activeDeviceAuth_ = {};
    deviceAuthActive_ = false;
    deviceAuthLastShownSec_ = -1;
}

void ShellRuntime::startEtherDeviceAuth(const ether::EtherSettings& settings, ui::FrameTime now) {
    resetEtherDeviceAuth();
    if (!authFlow_ && artworkTransport_) {
        authFlow_ = std::make_unique<ether::AuthFlowService>(artworkTransport_);
    }
    if (!authFlow_) {
        if (etherSettingsScreen_) {
            ui::EtherSettingsScreen::QrPairingView v;
            v.errorText = "Network transport unavailable";
            etherSettingsScreen_->setQrState(std::move(v));
        }
        return;
    }
    activeAuthStartId_ = authFlow_->requestDeviceStart(settings);
    if (etherSettingsScreen_) {
        ui::EtherSettingsScreen::QrPairingView v;
        v.loading = true;
        v.statusText = "Requesting pairing code\xE2\x80\xA6";
        etherSettingsScreen_->setQrState(std::move(v));
    }
    (void)now;
}

void ShellRuntime::applyAuthFlowUpdates(ui::FrameTime now) {
    if (!authFlow_) return;
    auto completeSignIn = [&](const ether::AuthTokens& tok) {
        resetEtherDeviceAuth();
        ether::EtherSettings next = etherSettings_;
        next.baseUrl = tok.baseUrl;
        next.token = tok.accessToken;
        next.refreshToken = tok.refreshToken;
        next.username = tok.username;
        if (!tok.profileId.empty()) next.profileId = tok.profileId;
        if (etherSettingsScreen_) {
            const ui::theme::DisplaySettings disp = etherSettingsScreen_->display();
            ui::theme::setDisplaySettings(disp);
            if (!displaySettingsPath_.empty()) {
                std::string displayError;
                (void)ui::display_store::save(displaySettingsPath_, disp, displayError);
            }
            etherSettingsScreen_.reset();
        }
        applyEtherSettings(next);
        enterRoute("home");
        topBarFocused_ = false;
        refreshHome(now);
        refreshSearch();
        invalidateChrome();
    };

    while (std::optional<ether::AuthEvent> ev = authFlow_->poll()) {
        switch (ev->kind) {
            case ether::AuthEvent::Kind::DeviceStarted:
                if (ev->requestId != activeAuthStartId_) break;
                activeAuthStartId_ = 0;
                activeDeviceAuth_ = ev->device;
                deviceAuthActive_ = true;
                deviceAuthExpiresAt_ =
                    now + std::chrono::seconds(std::max(30, ev->device.expiresInSeconds));
                deviceAuthNextPollAt_ =
                    now + std::chrono::seconds(std::max(2, ev->device.pollIntervalSeconds));
                deviceAuthLastShownSec_ = ev->device.expiresInSeconds;
                if (etherSettingsScreen_) {
                    ui::EtherSettingsScreen::QrPairingView v;
                    v.active = true;
                    v.userCode = ev->device.userCode;
                    v.verificationUri = ev->device.verificationUri;
                    v.verificationUriComplete = ev->device.verificationUriComplete;
                    v.statusText = "Waiting for approval";
                    v.remainingSeconds = ev->device.expiresInSeconds;
                    etherSettingsScreen_->setQrState(std::move(v));
                }
                break;
            case ether::AuthEvent::Kind::DeviceStartFailed:
                if (ev->requestId != activeAuthStartId_) break;
                activeAuthStartId_ = 0;
                if (etherSettingsScreen_) {
                    ui::EtherSettingsScreen::QrPairingView v;
                    v.errorText = ev->error.empty() ? "Could not start pairing" : ev->error;
                    etherSettingsScreen_->setQrState(std::move(v));
                }
                break;
            case ether::AuthEvent::Kind::DevicePending:
                if (ev->requestId != activeAuthPollId_) break;
                activeAuthPollId_ = 0;
                deviceAuthNextPollAt_ =
                    now + std::chrono::seconds(std::max(2, ev->pollAfterSeconds));
                break;
            case ether::AuthEvent::Kind::DevicePollError:
                if (ev->requestId != activeAuthPollId_) break;
                activeAuthPollId_ = 0;
                deviceAuthNextPollAt_ = now + std::chrono::seconds(5);
                break;
            case ether::AuthEvent::Kind::DeviceExpired:
                if (ev->requestId != activeAuthPollId_) break;
                resetEtherDeviceAuth();
                if (etherSettingsScreen_) {
                    ui::EtherSettingsScreen::QrPairingView v;
                    v.errorText =
                        ev->error.empty() ? "Pairing code expired — press Generate Code" : ev->error;
                    etherSettingsScreen_->setQrState(std::move(v));
                }
                break;
            case ether::AuthEvent::Kind::DeviceApproved:
                if (ev->requestId != activeAuthPollId_) break;
                completeSignIn(ev->tokens);
                break;
            case ether::AuthEvent::Kind::PasswordSucceeded:
                if (ev->requestId != activeAuthPasswordId_) break;
                completeSignIn(ev->tokens);
                break;
            case ether::AuthEvent::Kind::PasswordFailed:
                if (ev->requestId != activeAuthPasswordId_) break;
                activeAuthPasswordId_ = 0;
                if (etherSettingsScreen_)
                    etherSettingsScreen_->setAuthError(
                        ev->error.empty() ? "Sign-in failed" : ev->error);
                break;
            case ether::AuthEvent::Kind::LogoutCompleted:
                break;
        }
    }

    // Drive countdown ticker and periodic poll while QR pairing is on screen.
    if (deviceAuthActive_ && route_ == "ether-settings" && etherSettingsScreen_ &&
        etherSettingsScreen_->isQrModeActive()) {
        const int remSec = static_cast<int>(
            std::chrono::duration_cast<std::chrono::seconds>(deviceAuthExpiresAt_ - now).count());
        if (remSec <= 0) {
            resetEtherDeviceAuth();
            ui::EtherSettingsScreen::QrPairingView v;
            v.errorText = "Code expired — press Generate Code";
            etherSettingsScreen_->setQrState(std::move(v));
            return;
        }
        if (remSec != deviceAuthLastShownSec_) {
            deviceAuthLastShownSec_ = remSec;
            ui::EtherSettingsScreen::QrPairingView v;
            v.active = true;
            v.userCode = activeDeviceAuth_.userCode;
            v.verificationUri = activeDeviceAuth_.verificationUri;
            v.verificationUriComplete = activeDeviceAuth_.verificationUriComplete;
            v.statusText = "Waiting for approval";
            v.remainingSeconds = remSec;
            etherSettingsScreen_->setQrState(std::move(v));
        }
        if (activeAuthPollId_ == 0 && now >= deviceAuthNextPollAt_) {
            ether::EtherSettings pollSettings = etherSettings_;
            pollSettings.baseUrl = activeDeviceAuth_.baseUrl;
            activeAuthPollId_ =
                authFlow_->requestDevicePoll(pollSettings, activeDeviceAuth_.deviceCode);
        }
    }
}

void ShellRuntime::applyEtherSettings(const ether::EtherSettings& submitted) {
    ether::EtherSettings next = etherSettings_;
    const ether::SettingsCheck previousCheck = ether::checkSettings(next);
    next.baseUrl = submitted.baseUrl;
    next.token = submitted.token;
    next.refreshToken = submitted.refreshToken;
    next.username = submitted.username;
    if (!submitted.profileId.empty()) next.profileId = submitted.profileId;
    if (submitted.baseUrl.empty()) {
        next.token.clear();
        next.refreshToken.clear();
        next.username.clear();
    }
    const ether::SettingsCheck nextCheck = ether::checkSettings(next);
    if (previousCheck.ok && nextCheck.ok &&
        previousCheck.normalizedBaseUrl != nextCheck.normalizedBaseUrl) {
        // A different server never reuses another server's persisted scope ids
        // (server/account/profile), or a cached profile could cross origins.
        next.serverId.clear();
        next.accountId.clear();
        next.profileId.clear();
    }
    const ui::FrameTime now = std::chrono::steady_clock::now();
    if (settingsPersistenceConfigured_) {
        // Never write settings on the frame thread: enqueue the bounded atomic
        // writer and publish a visible pending state until its result lands.
        const std::uint64_t id = settingsWriter_ ? settingsWriter_->save(next) : 0;
        pendingEtherSettings_ = next;
        if (id == 0) {
            activeSettingsSaveId_ = 0;
            settingsSavePending_ = false;
            settingsSaveState_ = EtherSettingsSaveState::Failed;
            settingsSaveError_ = "Ether settings save queue is full";
        } else {
            activeSettingsSaveId_ = id;
            settingsSavePending_ = true;
            settingsSaveState_ = EtherSettingsSaveState::Saving;
            settingsSaveError_.clear();
        }
        refreshHome(now);
        invalidateChrome();
        return;
    }
    // Legacy synchronous callback path (tests or an embedding without a
    // durable state directory). The production main.cpp binds persistence.
    applyEtherSettingsNow(next);
}

void ShellRuntime::cancelEtherDetailRequest() {
    if (catalogue_ && etherDetailRequestId_ != 0) {
        catalogue_->cancel(etherDetailRequestId_);
    }
    etherDetailRequestId_ = 0;
}

void ShellRuntime::cancelPendingEtherGrant() {
    if (catalogue_ && pendingEtherGrant_ && pendingEtherGrant_->requestId != 0)
        catalogue_->cancel(pendingEtherGrant_->requestId);
    pendingEtherGrant_.reset();
}

void ShellRuntime::invalidatePlayIntent() {
    ++playIntentGeneration_;
    pendingPlay_.reset();
    cancelPendingEtherGrant();
}

void ShellRuntime::stagePendingPlay(const media::MediaSource& source, media::PlayIntent intent,
                                    std::optional<std::int64_t> checkpointNs) {
    PendingPlay pending;
    pending.source = source;
    pending.intent = intent;
    pending.checkpointNs = checkpointNs;
    pending.generation = playIntentGeneration_;
    pendingPlay_ = std::move(pending);
}

void ShellRuntime::cancelPendingEtherRenewals() {
    if (catalogue_) {
        for (const auto& [id, pending] : pendingEtherRenewals_) {
            (void)pending;
            catalogue_->cancel(id);
        }
    }
    pendingEtherRenewals_.clear();
}

void ShellRuntime::maybeAutoLoadLiveVersions(const std::string& itemId) {
    if (!autoLiveVersions_ || !catalogue_ || itemId.empty()) return;
    if (catalogue_->liveVersionsLoaded(itemId) || etherLiveVersionsLoadingId_ == itemId) return;
    if (etherAutoLiveAttempted_.count(itemId) > 0) return;
    const std::shared_ptr<const ether::ItemDetail> detail = catalogue_->cachedDetailShared(itemId);
    if (!detail) return;
    if (detail->type != "movie" && detail->type != "episode") return;
    for (const ether::MediaVersion& v : detail->versions) {
        if (!v.fileId.empty() && !v.autoSlot) return;
    }
    etherAutoLiveAttempted_.insert(itemId);
    if (catalogue_->requestLiveVersions(itemId) != 0)
        etherLiveVersionsLoadingId_ = itemId;
}

void ShellRuntime::clearEtherDetailTracking() {
    etherDetailContentId_.clear();
    etherDetailState_ = ether::CatalogueState::Unconfigured;
    etherDetailReasonCode_ = "unconfigured";
    etherDetailReason_.clear();
    detailEtherFileIds_.clear();
    etherSeasonsRequestedId_.clear();
    etherSeriesSeason_.reset();
    etherSeriesSeasonTitle_.clear();
    etherEpisodesRequestedKey_ = {{}, -1};
    etherReturnSeriesId_.clear();
    etherFocusEpisodeId_.clear();
    etherReturnSeriesSeason_.reset();
    etherReturnSeriesSeasonTitle_.clear();
}

void ShellRuntime::applyEtherSettingsNow(const ether::EtherSettings& next) {
    const std::string staleDetailId = etherDetailContentId_;
    const bool wasShowingEtherDetail =
        route_ == "detail" && detailScreen_ && !staleDetailId.empty() &&
        (detailItemId_ == staleDetailId || detailItemId_.rfind("ether-direct|", 0) == 0);
    etherSettings_ = next;
    artwork_.configure(etherSettings_, artworkTransport_);
    cancelPendingEtherGrant();
    pendingPlay_.reset();
    cancelPendingEtherRenewals();
    activePlaybackItemId_.clear();
    nextEpisodeRequestId_ = 0;
    nextEpisode_.reset();
    nextPrewarmRequestId_ = 0;
    nextPrewarmItemId_.clear();
    prewarmedNextBinding_.reset();
    prewarmedNextItemId_.clear();
    etherGrantStatus_.clear();
    etherGrantReasonCode_.clear();
    cancelEtherDetailRequest();
    if (catalogue_) catalogue_->applySettings(etherSettings_);
    clearEtherDetailTracking();
    lastCatalogueRevision_ = 0;
    if (wasShowingEtherDetail) {
        detailScreen_.reset();
        detailItemId_.clear();
        detailVersions_.clear();
        detailSources_.clear();
        enterRoute(detailReturnRoute_);
    }
    if (etherSettingsSink_) etherSettingsSink_(etherSettings_);
    const ui::FrameTime now = std::chrono::steady_clock::now();
    refreshHome(now);
    refreshSearch();
    if (detailScreen_) refreshDetail(now);
    invalidateChrome();
}

void ShellRuntime::applyEtherSettingsSaveUpdates(ui::FrameTime now) {
    if (!settingsWriter_) return;
    while (std::optional<ether::SettingsWriteResult> result = settingsWriter_->poll()) {
        if (!settingsSavePending_ || result->id != activeSettingsSaveId_) continue;
        settingsSavePending_ = false;
        activeSettingsSaveId_ = 0;
        const ether::EtherSettings applied = pendingEtherSettings_;
        pendingEtherSettings_ = {};
        switch (result->outcome) {
            case ether::SettingsWriteOutcome::Applied:
                settingsSaveState_ = EtherSettingsSaveState::Saved;
                settingsSaveError_.clear();
                applyEtherSettingsNow(applied);
                break;
            case ether::SettingsWriteOutcome::SessionOnly:
                settingsSaveState_ = EtherSettingsSaveState::SessionOnly;
                settingsSaveError_ = result->error;
                applyEtherSettingsNow(applied);
                break;
            case ether::SettingsWriteOutcome::DurabilityUncertain:
                settingsSaveState_ = EtherSettingsSaveState::DurabilityUncertain;
                settingsSaveError_ = result->error;
                applyEtherSettingsNow(applied);
                break;
            case ether::SettingsWriteOutcome::Failed:
                settingsSaveState_ = EtherSettingsSaveState::Failed;
                settingsSaveError_ = result->error.empty() ? "ether settings write failed"
                                                           : result->error;
                refreshHome(now);
                invalidateChrome();
                break;
        }
    }
}

bool ShellRuntime::handleRootChromeKey(ui::RemoteKey key, ui::FrameTime now) {
    if (!isRootRoute()) return false;
    if (!topBarFocused_) {
        if (key == ui::RemoteKey::Up && route_ == "sources" && sourcesScreen_ &&
            sourcesScreen_->focusedId() == ui::SourcesScreen::kAddRowId) {
            focusTopBar();
            return true;
        }
        return false;
    }
    const std::string barIds[] = {std::string(ui::kTopBarSearchId),
                                  std::string(ui::kTopBarHomeId),
                                  std::string(ui::kTopBarLibrariesId),
                                  std::string(ui::kTopBarCollectionsId),
                                  std::string(ui::kTopBarSourcesId),
                                  std::string(ui::kTopBarEtherId)};
    constexpr int kBarCount = 6;
    int current = 1;
    for (int i = 0; i < kBarCount; ++i)
        if (barIds[i] == topBarFocusId_) current = i;
    if (topBarFocusId_.rfind("topbar-", 0) != 0) {
        topBarFocusId_ = selectedTabId();
        current = 1;
        for (int i = 0; i < kBarCount; ++i)
            if (barIds[i] == topBarFocusId_) current = i;
    }
    switch (key) {
        case ui::RemoteKey::Left:
            if (current > 0) topBarFocusId_ = barIds[current - 1];
            invalidateChrome();
            return true;
        case ui::RemoteKey::Right:
            if (current < kBarCount - 1) topBarFocusId_ = barIds[current + 1];
            invalidateChrome();
            return true;
        case ui::RemoteKey::Down:
            topBarFocused_ = false;
            invalidateChrome();
            return true;
        case ui::RemoteKey::Up:
            return true;
        case ui::RemoteKey::Back:
            if (route_ == "home") {
                // Owner ruling 9 + H5: native Exit confirmation, Cancel restores.
                if (!exitConfirmed_) exitConfirm_ = std::make_unique<ui::ExitConfirm>(now);
            } else {
                backToHomeBookmark();
                refreshActiveShelf(now);
            }
            return true;
        case ui::RemoteKey::Enter: {
            const std::string id = topBarFocusId_;
            if (id == ui::kTopBarSearchId) {
                searchReturnRoute_ = route_;
                searchReturnViaBar_ = true;
                searchReturnBarFocusId_ = id;
                refreshSearch();
                enterRoute("search");
                if (nativeImeAvailable_ && searchScreen_ && searchScreen_->query().empty() &&
                    voiceInputHandler_) {
                    imePanelRequested_ = true;
                    voiceInputHandler_();
                }
            } else if (id == ui::kTopBarHomeId) {
                if (route_ != "home") {
                    enterRoute("home");
                    refreshActiveShelf(now);
                }
                topBarFocused_ = true;
                topBarFocusId_ = std::string(ui::kTopBarHomeId);
                invalidateChrome();
            } else if (id == ui::kTopBarLibrariesId) {
                if (route_ != "libraries") {
                    enterRoute("libraries");
                    if (catalogue_) catalogue_->requestLibraries();
                    refreshActiveShelf(now);
                    homeBookmarkTopBar_ = false;
                }
                topBarFocused_ = true;
                topBarFocusId_ = std::string(ui::kTopBarLibrariesId);
                invalidateChrome();
            } else if (id == ui::kTopBarCollectionsId) {
                if (route_ != "collections") {
                    activeCollectionId_.clear();
                    activeCollectionTitle_.clear();
                    enterRoute("collections");
                    if (catalogue_) catalogue_->requestCollections();
                    refreshActiveShelf(now);
                    homeBookmarkTopBar_ = false;
                }
                topBarFocused_ = true;
                topBarFocusId_ = std::string(ui::kTopBarCollectionsId);
                invalidateChrome();
            } else if (id == ui::kTopBarSourcesId) {
                if (route_ != "sources") {
                    enterRoute("sources");
                    // Back from the Sources root returns to Home's content
                    // bookmark rather than a transient tab focus.
                    homeBookmarkTopBar_ = false;
                }
                topBarFocused_ = true;
                topBarFocusId_ = std::string(ui::kTopBarSourcesId);
                invalidateChrome();
            } else if (id == ui::kTopBarEtherId) {
                topBarFocusId_ = std::string(ui::kTopBarEtherId);
                openEtherSettings();
            }
            return true;
        }
        default:
            return true;
    }
}

std::vector<ui::SearchItem> ShellRuntime::searchItems() const {
    std::vector<ui::SearchItem> items;
    for (const media::MediaSource& source : sourcesModel_.sources()) {
        ui::SearchItem item;
        const std::string sourceId =
            source.sourceId.empty() ? media::sourceIdFor(source.uri) : source.sourceId;
        item.key = "source:" + sourceId;
        item.title = media::displayTitle(source.uri);
        item.detail = std::string(ui::strings::kLocalScope) + " saved source - " +
                      media::SourceResolver::typeName(source.type);
        if (!source.versionId.empty()) item.detail += " - " + source.versionId;
        if (!source.available) {
            item.detail += " - unavailable";
        } else {
            item.detail += " - " + media::redactUri(source.uri);
        }
        items.push_back(std::move(item));
    }
    if (library_) {
        for (const media::LibraryEntry& entry : library_->entries()) {
            const auto selector = media::parseDirectPlaySelector(entry.id);
            if (selector && selector->scopeKey != etherProfileScope()) continue;
            // Internal Ether direct-play resume checkpoints (one per played
            // edition/representation) are not separate local titles; hide them
            // from Search when Ether is connected so played versions don't
            // duplicate the catalog card as posterless "local library" entries.
            if (catalogue_ && (selector || entry.sourceUri.rfind("ether:", 0) == 0)) continue;
            ui::SearchItem item;
            item.key = "library:" + entry.id;
            item.title = entry.title.empty() ? media::displayTitle(entry.sourceUri) : entry.title;
            item.detail = std::string(ui::strings::kLocalScope) + " library";
            if (!entry.sourceUri.empty()) item.detail += " - " + media::redactUri(entry.sourceUri);
            if (entry.watched) item.detail += " - watched";
            items.push_back(std::move(item));
        }
    }
    // Cached Ether Home/Detail titles are searchable locally as ether:<id>
    // (P0-10). No server-wide query is issued; the scope label says cached.
    if (catalogue_) {
        std::set<std::string> seenEther;
        auto addEther = [&](const std::string& contentId, const std::string& title, int year,
                            const std::string& type, int season = 0, int episode = 0,
                            const std::string& posterUrl = {}) {
            if (contentId.empty() || !seenEther.insert(contentId).second) return;
            ui::SearchItem item;
            item.key = "ether:" + contentId;
            item.title = title.empty() ? contentId : title;
            item.posterUrl = posterUrl;
            item.isEpisode = (type == "episode" || episode > 0);
            item.detail = std::string(ui::strings::kRemoteScope);
            if (year > 0) item.detail += " - " + std::to_string(year);
            if (!type.empty()) item.detail += " - " + type;
            if (season > 0 && episode > 0)
                item.detail += " - S" + std::to_string(season) + " E" + std::to_string(episode);
            else if (episode > 0)
                item.detail += " - E" + std::to_string(episode);
            if (year > 0) item.subtitle = std::to_string(year);
            if (!type.empty()) {
                std::string t = type;
                t[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(t[0])));
                if (!item.subtitle.empty()) item.subtitle += " \xC2\xB7 ";
                item.subtitle += t;
            }
            if (season > 0 && episode > 0) {
                if (!item.subtitle.empty()) item.subtitle += " \xC2\xB7 ";
                item.subtitle += "S" + std::to_string(season) + " E" + std::to_string(episode);
            }
            items.push_back(std::move(item));
        };
        if (const auto home = catalogue_->cachedHomeShared()) {
            for (const ether::HomeSection& section : home->sections) {
                for (const ether::TitleCard& card : section.items) {
                    if (card.contentId.empty() || seenEther.count(card.contentId) != 0) continue;
                    std::string title = card.title;
                    int year = card.year;
                    std::string type = card.type;
                    std::string poster = card.posterUrl;
                    if (const auto detail = catalogue_->cachedDetailShared(card.contentId)) {
                        if (!detail->title.empty()) title = detail->title;
                        if (detail->year > 0) year = detail->year;
                        if (!detail->type.empty()) type = detail->type;
                    }
                    addEther(card.contentId, title, year, type, card.seasonNumber,
                             card.episodeNumber, poster);
                }
            }
        }
        if (!etherDetailContentId_.empty()) {
            if (const auto detail = catalogue_->cachedDetailShared(etherDetailContentId_)) {
                addEther(detail->contentId.empty() ? etherDetailContentId_ : detail->contentId,
                         detail->title, detail->year, detail->type);
            }
        }
        // Merge live Ether server search results (GET /api/v2/catalog?q=...).
        for (const ether::SeriesChild& item : etherSearchResults_) {
            const std::string id =
                !item.playContentId.empty() ? item.playContentId : item.contentId;
            if (id.empty()) continue;
            etherEpisodeMeta_[id] = item;
            addEther(id, item.title, item.year, item.type, item.seasonNumber, item.episodeNumber,
                     item.posterUrl);
        }
    }
    return items;
}

void ShellRuntime::syncEtherSearch() {
    if (!searchScreen_ || !catalogue_) return;
    std::string q = searchScreen_->query();
    while (!q.empty() && std::isspace(static_cast<unsigned char>(q.front()))) q.erase(q.begin());
    while (!q.empty() && std::isspace(static_cast<unsigned char>(q.back()))) q.pop_back();
    if (q == etherSearchQuery_) return;
    if (etherSearchRequestId_ != 0) {
        catalogue_->cancel(etherSearchRequestId_);
        etherSearchRequestId_ = 0;
    }
    etherSearchQuery_ = q;
    if (q.size() < 2) {
        etherSearchResults_.clear();
        searchScreen_->setStatus({});
        refreshSearch();
        return;
    }
    etherSearchRequestId_ = catalogue_->requestSearch(q);
    if (etherSearchRequestId_ != 0) {
        searchScreen_->setStatus("Searching Ether\xE2\x80\xA6");
    }
}

void ShellRuntime::refreshSearch() {
    searchDirty_ = false;
    if (!searchScreen_) return;
    searchScreen_->refresh(searchItems(), std::chrono::steady_clock::now());
}

bool ShellRuntime::openSearch() {
    if (!searchScreen_) return false;
    if (route_ != "home" && route_ != "detail" && route_ != "sources") return false;
    searchReturnRoute_ = route_;
    searchReturnViaBar_ = isRootRoute() && topBarFocused_;
    searchReturnBarFocusId_ = searchReturnViaBar_ ? topBarFocusId_ : std::string();
    refreshSearch();
    enterRoute("search");
    if (nativeImeAvailable_ && searchScreen_ && searchScreen_->query().empty() &&
        voiceInputHandler_) {
        imePanelRequested_ = true;
        voiceInputHandler_();
    }
    return true;
}

bool ShellRuntime::hasVersionsForSource(const std::string& sourceId,
                                       const std::string& uri) const {
    if (sourceId.empty() && uri.empty()) return false;
    if (route_ == "detail")
        for (const media::MediaSource& source : detailSources_) {
            if (!sourceId.empty() && sourceStableId(source) == sourceId) return true;
            if (sourceId.empty() && !uri.empty() && source.uri == uri) return true;
        }
    std::string itemId;
    if (library_) {
        const std::string redacted = media::redactUri(uri);
        for (const media::LibraryEntry& entry : library_->entries()) {
            if (!sourceId.empty() && entry.sourceId == sourceId) {
                itemId = entry.id;
                break;
            }
        }
        if (itemId.empty() && (sourceId.empty() || !uri.empty()))
            for (const media::LibraryEntry& entry : library_->entries()) {
                if (!entry.sourceId.empty() && !sourceId.empty() && entry.sourceId != sourceId)
                    continue;
                if ((entry.sourceUri == redacted || entry.sourceUri == uri) &&
                    (sourceId.empty() || entry.sourceId.empty())) {
                    itemId = entry.id;
                    break;
                }
            }
    }
    if (itemId.empty())
        for (const media::MediaSource& source : sourcesModel_.sources()) {
            if ((!sourceId.empty() && sourceStableId(source) == sourceId) ||
                (sourceId.empty() && !uri.empty() && source.uri == uri)) {
                itemId = source.uri;
                break;
            }
        }
    if (itemId.empty()) return false;
    const std::optional<DetailBuild> built = buildDetail(itemId);
    return built && !built->model.versions.empty();
}

bool ShellRuntime::openVersionsForSource(const std::string& sourceId, const std::string& uri,
                                         ui::FrameTime now) {
    invalidatePlayIntent();
    const auto focusVersions = [this, now] {
        if (route_ != "detail" || !detailScreen_) return;
        // Landing on the primary Play action means Down reaches the version
        // list; if the viewer came from a version row focus is already there.
        if (detailScreen_->focusedId() == std::string(ui::DetailScreen::kPlayId))
            detailScreen_->handleKey(ui::RemoteKey::Down, now);
    };
    if (route_ == "detail" && detailScreen_ && (!uri.empty() || !sourceId.empty())) {
        for (const media::MediaSource& source : detailSources_) {
            if ((!sourceId.empty() && sourceStableId(source) == sourceId) ||
                (sourceId.empty() && !uri.empty() && source.uri == uri)) {
                focusVersions();
                return true;
            }
        }
    }
    std::string itemId;
    if (library_) {
        const std::string redacted = media::redactUri(uri);
        for (const media::LibraryEntry& entry : library_->entries()) {
            if (!sourceId.empty() && entry.sourceId == sourceId) {
                itemId = entry.id;
                break;
            }
        }
        if (itemId.empty() && !uri.empty())
            for (const media::LibraryEntry& entry : library_->entries()) {
                if ((entry.sourceId.empty() || sourceId.empty()) &&
                    (entry.sourceUri == redacted || entry.sourceUri == uri)) {
                    itemId = entry.id;
                    break;
                }
            }
    }
    if (itemId.empty()) {
        for (const media::MediaSource& source : sourcesModel_.sources()) {
            if ((!sourceId.empty() && sourceStableId(source) == sourceId) ||
                (sourceId.empty() && !uri.empty() && source.uri == uri)) {
                itemId = source.uri;
                break;
            }
        }
    }
    if (itemId.empty() || !openDetail(itemId, now)) return false;
    focusVersions();
    return true;
}

bool ShellRuntime::commitSearchText(std::string_view text, std::string& error) {
    if (route_ == "ether-settings" && etherSettingsScreen_ &&
        etherSettingsScreen_->editingWithIme()) {
        if (etherSettingsScreen_->commitImeText(text)) return true;
        error = "invalid text";
        return false;
    }
    if (!searchScreen_ || route_ != "search") {
        error = std::string(ui::strings::kSearchNotOpen);
        return false;
    }
    const bool ok = searchScreen_->commitText(text, error);
    if (ok) syncEtherSearch();
    return ok;
}

bool ShellRuntime::eraseSearchBackward() {
    if (route_ == "ether-settings" && etherSettingsScreen_ &&
        etherSettingsScreen_->editingWithIme()) {
        return etherSettingsScreen_->eraseImeBackward();
    }
    if (!searchScreen_ || route_ != "search") return false;
    const bool ok = searchScreen_->eraseBackward();
    if (ok) syncEtherSearch();
    return ok;
}

void ShellRuntime::submitSearchFromIme() {
    imePanelRequested_ = false;
    if (route_ == "ether-settings" && etherSettingsScreen_) {
        etherSettingsScreen_->finishImeEditing();
        return;
    }
    if (!searchScreen_ || route_ != "search") return;
    syncEtherSearch();
    searchScreen_->focusResults();
}

void ShellRuntime::onImePanelHidden() {
    imePanelRequested_ = false;
    if (route_ == "ether-settings" && etherSettingsScreen_) {
        etherSettingsScreen_->finishImeEditing();
        return;
    }
    if (!searchScreen_ || route_ != "search") return;
    searchScreen_->focusResults();
}

void ShellRuntime::setNativeImeAvailable(bool available) {
    nativeImeAvailable_ = available;
    if (searchScreen_) searchScreen_->setNativeImeMode(available);
    if (etherSettingsScreen_) etherSettingsScreen_->setNativeImeMode(available);
}

std::string ShellRuntime::searchQuery() const {
    if (!searchScreen_ || route_ != "search") return {};
    return searchScreen_->query();
}

std::string ShellRuntime::activeImeText() const {
    if (route_ == "ether-settings" && etherSettingsScreen_)
        return etherSettingsScreen_->activeImeText();
    return searchQuery();
}

void ShellRuntime::setSearchStatus(const std::string& text) {
    if (searchScreen_ && route_ == "search") searchScreen_->setStatus(text);
}

void ShellRuntime::setVoiceInputHandler(std::function<void()> handler) {
    voiceInputHandler_ = std::move(handler);
}

bool ShellRuntime::openSearchResult(const std::string& key, ui::FrameTime now) {
    if (key.rfind("source:", 0) == 0) {
        const std::string expectedId = key.substr(7);
        for (const media::MediaSource& source : sourcesModel_.sources()) {
            const std::string sourceId =
                source.sourceId.empty() ? media::sourceIdFor(source.uri) : source.sourceId;
            if (sourceId != expectedId) continue;
            if (!openSavedSource(source.uri)) {
                searchScreen_->setStatus(std::string(ui::strings::kSearchUnavailable));
                return false;
            }
            searchScreen_->setStatus("");
            return true;
        }
        searchScreen_->setStatus(std::string(ui::strings::kSearchGone));
        return false;
    }
    if (key.rfind("library:", 0) == 0) {
        const std::string itemId = key.substr(8);
        if (!openDetail(itemId, now)) {
            searchScreen_->setStatus(std::string(ui::strings::kSearchLibraryGone));
            return false;
        }
        searchScreen_->setStatus("");
        return true;
    }
    if (key.rfind("ether:", 0) == 0) {
        const std::string contentId = key.substr(6);
        if (!openDetail(contentId, now)) {
            searchScreen_->setStatus(std::string(ui::strings::kSearchEtherGone));
            return false;
        }
        searchScreen_->setStatus("");
        return true;
    }
    return false;
}

std::optional<media::DirectPlaySelector> ShellRuntime::etherSelectorForItem(
    const std::string& itemId) const {
    for (const auto& [key, pin] : durablePins_) {
        (void)key;
        if (pin.pinned() && pin.identityKey() == itemId) {
            media::DirectPlaySelector selector;
            selector.scopeKey = pin.scopeKey;
            selector.itemId = pin.itemId;
            selector.editionId = pin.editionId;
            selector.representationId = pin.representationId;
            return selector;
        }
    }
    if (library_) {
        for (const media::DirectPlayPin& pin : library_->pins()) {
            if (pin.pinned() && pin.identityKey() == itemId) {
                media::DirectPlaySelector selector;
                selector.scopeKey = pin.scopeKey;
                selector.itemId = pin.itemId;
                selector.editionId = pin.editionId;
                selector.representationId = pin.representationId;
                return selector;
            }
        }
    }
    return media::parseDirectPlaySelector(itemId);
}

const media::DirectPlayPin* ShellRuntime::findPinForSelector(
    const media::DirectPlaySelector& selector) const {
    const std::string key = selector.identityKey();
    const auto it = durablePins_.find(key);
    if (it != durablePins_.end() && it->second.pinned() &&
        it->second.scopeKey == selector.scopeKey && it->second.itemId == selector.itemId &&
        it->second.editionId == selector.editionId &&
        it->second.representationId == selector.representationId)
        return &it->second;
    if (library_) {
        for (const media::DirectPlayPin& pin : library_->pins())
            if (pin.pinned() && pin.identityKey() == key) return &pin;
    }
    return nullptr;
}

std::string ShellRuntime::etherEntryTitle(const media::LibraryEntry& entry) const {
    const std::optional<media::DirectPlaySelector> selector = etherSelectorForItem(entry.id);
    if (selector) {
        if (const media::DirectPlayPin* pin = findPinForSelector(*selector);
            pin != nullptr && !pin->title.empty() && !isOpaqueEtherLabel(pin->title))
            return pin->title;
        if (catalogue_) {
            if (const auto detail = catalogue_->cachedDetailShared(selector->itemId))
                if (!detail->title.empty() && !isOpaqueEtherLabel(detail->title))
                    return detail->title;
            if (const auto home = catalogue_->cachedHomeShared()) {
                for (const ether::HomeSection& section : home->sections)
                    for (const ether::TitleCard& card : section.items)
                        if (card.contentId == selector->itemId && !card.title.empty() &&
                            !isOpaqueEtherLabel(card.title))
                            return card.title;
            }
        }
    }
    if (!isOpaqueEtherLabel(entry.title)) return entry.title;
    if (selector) return selector->itemId;
    return std::string(ui::strings::kEtherCatalogueFallback);
}

std::optional<std::int64_t> ShellRuntime::resolveEtherResumeNs(const std::string& scopeKey,
                                                                const std::string& itemId) const {
    if (itemId.empty()) return std::nullopt;
    if (library_ && !scopeKey.empty()) {
        const std::string prefix = "ether-direct|" + scopeKey + "|" + itemId + "|";
        const media::LibraryEntry* latest = nullptr;
        for (const media::LibraryEntry& entry : library_->entries()) {
            if (entry.id.rfind(prefix, 0) != 0) continue;
            if (!latest || entry.updatedAtMs >= latest->updatedAtMs) latest = &entry;
        }
        if (latest) {
            if (latest->watched) return std::nullopt;
            if (latest->positionNs >= kResumeOfferMinNs) return latest->positionNs;
        }
    }
    if (const auto epIt = etherEpisodeMeta_.find(itemId);
        epIt != etherEpisodeMeta_.end() && epIt->second.inProgress &&
        epIt->second.positionSeconds >= 10) {
        return static_cast<std::int64_t>(epIt->second.positionSeconds * 1'000'000'000.0);
    }
    if (catalogue_) {
        if (const auto home = catalogue_->cachedHomeShared()) {
            for (const auto& section : home->sections) {
                for (const auto& card : section.items) {
                    if ((card.contentId == itemId || card.playContentId == itemId) &&
                        card.inProgress && card.positionSeconds >= 10) {
                        return static_cast<std::int64_t>(card.positionSeconds * 1'000'000'000.0);
                    }
                }
            }
        }
    }
    return std::nullopt;
}

bool ShellRuntime::buildEtherDetail(const std::string& itemId,
                                    const media::DirectPlaySelector& selector,
                                    const media::LibraryEntry* entry, DetailBuild& out) const {
    out = DetailBuild{};
    out.model.itemId = itemId;
    out.model.title = entry ? etherEntryTitle(*entry) : selector.itemId;
    const media::DirectPlayPin* pin = findPinForSelector(selector);
    const std::string currentScope = catalogue_ ? catalogue_->scope().key() : "local-only";
    const bool scopeMatches = currentScope == selector.scopeKey;
    const bool hasCheckpoint = entry && resumeOfferable(*entry);

    if (catalogue_ && catalogue_->directPlaySupported()) {
        if (const auto detail = catalogue_->cachedDetailShared(selector.itemId)) {
            if (!out.model.title.empty() && isOpaqueEtherLabel(out.model.title) &&
                !detail->title.empty())
                out.model.title = detail->title;
            if (out.model.overview.empty()) out.model.overview = detail->overview;
            if (out.model.backdropUrl.empty() && !detail->backdropUrl.empty())
                out.model.backdropUrl = detail->backdropUrl;
            if (out.model.logoUrl.empty() && !detail->logoUrl.empty())
                out.model.logoUrl = detail->logoUrl;
            if (out.model.seriesId.empty() && !detail->seriesId.empty())
                out.model.seriesId = detail->seriesId;
            if (out.model.episodeSeasonNumber <= 0 && detail->seasonNumber > 0)
                out.model.episodeSeasonNumber = detail->seasonNumber;
            if (out.model.metadataLine.empty()) {
                std::string meta;
                auto addMeta = [&meta](const std::string& part) {
                    if (part.empty()) return;
                    if (!meta.empty()) meta += "  \xC2\xB7  ";
                    meta += part;
                };
                if (detail->year > 0) addMeta(std::to_string(detail->year));
                if (detail->runtimeMinutes > 0) {
                    const int h = detail->runtimeMinutes / 60;
                    const int m = detail->runtimeMinutes % 60;
                    if (h > 0 && m > 0) addMeta(std::to_string(h) + "h " + std::to_string(m) + "m");
                    else if (h > 0) addMeta(std::to_string(h) + "h");
                    else addMeta(std::to_string(m) + "m");
                }
                for (std::size_t gi = 0; gi < detail->genres.size() && gi < 2; ++gi)
                    addMeta(detail->genres[gi]);
                if (!detail->contentRating.empty()) addMeta(detail->contentRating);
                out.model.metadataLine = std::move(meta);
                auto detailRatings = buildRatingChips(
                    detail->ratings, detail->ratingImdb, detail->ratingTmdb,
                    detail->ratingRtCritic, detail->ratingRtAudience,
                    detail->ratingMal, detail->ratingAnilist);
                if (!detailRatings.empty()) out.model.ratings = std::move(detailRatings);
            }
            int availableExplicit = 0;
            bool hasAutoRow = false;
            for (const ether::MediaVersion& v : detail->versions) {
                if (v.autoSlot) {
                    if (hasAutoRow) continue;
                    hasAutoRow = true;
                    ui::DetailVersion version;
                    version.row.id = "ether:auto";
                    version.row.label = "Auto \xC2\xB7 Best available quality";
                    version.row.available = true;
                    version.row.reason.clear();
                    out.model.versions.push_back(std::move(version));
                    out.etherFileIds.push_back({});
                    if (out.model.preferredVersionId.empty())
                        out.model.preferredVersionId = "ether:auto";
                    continue;
                }
                // Hide unresolved placeholder/non-explicit slot rows so the
                // picker never shows ugly red internal reason codes.
                if (v.placeholder || !ether::isExplicitFileOffer(v.fileId)) continue;
                ui::DetailVersion version;
                version.row.id = "ether:" + selector.itemId + ":" + v.fileId;
                version.row.label = catalogueVersionLabel(v);
                version.row.available = true;
                version.row.reason.clear();
                ++availableExplicit;
                out.model.versions.push_back(std::move(version));
                out.etherFileIds.push_back(v.fileId);
                if (out.model.preferredVersionId.empty())
                    out.model.preferredVersionId = out.model.versions.back().row.id;
            }
            if (!hasAutoRow && (availableExplicit > 1 ||
                                (availableExplicit == 0 && !detail->versions.empty()))) {
                ui::DetailVersion autoVersion;
                autoVersion.row.id = "ether:auto";
                autoVersion.row.label = "Auto (Ether chooses one release)";
                autoVersion.row.available = true;
                out.model.versions.push_back(std::move(autoVersion));
                out.etherFileIds.push_back({});
            }
            if (out.model.versions.empty()) {
                ui::DetailVersion version;
                version.row.id = "ether:empty";
                version.row.label = "Ether catalogue has no versions";
                version.row.available = false;
                version.row.reason = "ether_catalogue_no_versions";
                out.model.versions.push_back(std::move(version));
                out.etherFileIds.push_back({});
            } else if (!catalogue_->liveVersionsLoaded(selector.itemId)) {
                ui::DetailVersion liveRow;
                liveRow.row.id = "ether:live-versions";
                const bool searching = etherLiveVersionsLoadingId_ == selector.itemId;
                liveRow.row.label = searching
                                        ? "Searching all releases\xE2\x80\xA6"
                                        : "Find all versions \xC2\xB7 Browse live releases";
                liveRow.row.available = !searching;
                liveRow.row.reason = searching ? "loading" : "";
                out.model.versions.push_back(std::move(liveRow));
                out.etherFileIds.push_back({});
            }
            if (!scopeMatches) {
                out.model.preferredVersionId.clear();
                out.model.linkProblem = "Saved for a different Ether profile";
                out.model.progressFraction.reset();
                return true;
            }
            if (pin == nullptr) {
                out.model.preferredVersionId.clear();
                out.model.linkProblem = "Pinned version unavailable";
                out.model.progressFraction.reset();
                if (entry && !entry->watched && entry->positionNs >= kResumeOfferMinNs)
                    out.model.alternateResumeNs = entry->positionNs;
                return true;
            }
            bool matched = false;
            if (pin->selection == "auto") {
                for (std::size_t i = 0; i < out.model.versions.size(); ++i) {
                    if (out.model.versions[i].row.id != "ether:auto") continue;
                    if (!out.model.versions[i].row.available) continue;
                    out.model.preferredVersionId = "ether:auto";
                    matched = true;
                    break;
                }
            } else if (!pin->fileId.empty()) {
                for (std::size_t i = 0; i < out.etherFileIds.size(); ++i) {
                    if (out.etherFileIds[i] != pin->fileId) continue;
                    if (i < out.model.versions.size() && out.model.versions[i].row.available) {
                        out.model.preferredVersionId = out.model.versions[i].row.id;
                        matched = true;
                        break;
                    }
                }
            }
            if (!matched) {
                out.model.preferredVersionId.clear();
                out.model.linkProblem = "Pinned version unavailable";
                out.model.progressFraction.reset();
                if (entry && !entry->watched && entry->positionNs >= kResumeOfferMinNs)
                    out.model.alternateResumeNs = entry->positionNs;
                return true;
            }
            if (entry && entry->positionNs > 0 && entry->durationNs > 0)
                out.model.progressFraction = static_cast<float>(entry->positionNs) /
                                             static_cast<float>(entry->durationNs);
            if (hasCheckpoint) {
                out.model.checkpointNs = entry->positionNs;
                out.model.resumePositionNs = entry->positionNs;
                out.model.resumeLabel = std::string(ui::strings::kResumeFromPrefix) +
                                        timestampLabel(entry->positionNs);
            } else {
                out.model.resumeLabel = "Ether direct play";
            }
            return true;
        }
        // Cached detail is not available yet: show known title + honest state;
        // openDetail issues the fetch for selector.itemId.
        ui::DetailVersion version;
        version.row.id = "ether:pending";
        version.row.available = false;
        if (etherDetailState_ == ether::CatalogueState::Loading) {
            version.row.label = "Ether versions loading";
            version.row.reason = "loading";
        } else {
            version.row.label = "Ether versions unavailable";
            version.row.reason = etherDetailReasonCode_.empty() ? "offline"
                                                                : etherDetailReasonCode_;
        }
        out.model.versions.push_back(std::move(version));
        out.etherFileIds.push_back({});
        out.model.resumeLabel = scopeMatches ? out.model.versions.back().row.label
                                             : std::string("Saved for a different Ether profile");
        if (!scopeMatches) out.model.linkProblem = "Saved for a different Ether profile";
        return true;
    }
    // Legacy/unconfigured catalogue: no play action, honest reason.
    ui::DetailVersion version;
    version.row.id = "ether:pending";
    version.row.available = false;
    version.row.label = "Ether versions unavailable";
    version.row.reason = catalogue_ && !catalogue_->directPlaySupported()
                             ? std::string("direct_play_unsupported")
                             : std::string("unconfigured");
    out.model.versions.push_back(std::move(version));
    out.etherFileIds.push_back({});
    out.model.linkProblem = scopeMatches ? "Ether direct play is unavailable"
                                         : "Saved for a different Ether profile";
    return true;
}

std::optional<ShellRuntime::DetailBuild> ShellRuntime::buildDetail(
    const std::string& itemId) const {
    DetailBuild out;
    auto attachCard = [&](const ether::TitleCard& card) -> bool {
        if (out.model.title.empty() && !card.title.empty()) out.model.title = card.title;
        if (out.model.overview.empty() && !card.overview.empty()) out.model.overview = card.overview;
        if (out.model.backdropUrl.empty()) {
            out.model.backdropUrl = card.backdropUrl.empty() ? card.stillUrl : card.backdropUrl;
        }
        if (out.model.logoUrl.empty() && !card.logoUrl.empty()) {
            out.model.logoUrl = card.logoUrl;
        }
        if (out.model.seriesId.empty() && !card.seriesId.empty()) {
            out.model.seriesId = card.seriesId;
        }
        if (out.model.episodeSeasonNumber <= 0 && card.seasonNumber > 0) {
            out.model.episodeSeasonNumber = card.seasonNumber;
        }
        if (out.model.ratings.empty()) {
            out.model.ratings = buildRatingChips(
                card.ratings, card.ratingImdb, card.ratingTmdb,
                card.ratingRtCritic, card.ratingRtAudience,
                card.ratingMal, card.ratingAnilist);
        }
        return !out.model.title.empty() && !out.model.backdropUrl.empty();
    };
    auto attachArtwork = [&](const std::string& contentId) {
        if (const auto home = catalogue_->cachedHomeShared()) {
            for (const auto& section : home->sections)
                for (const auto& card : section.items)
                    if (card.contentId == contentId || card.playContentId == contentId)
                        if (attachCard(card)) return;
            // Fallback when opening a Series Show Page from an episode card on
            // Continue Watching: borrow its series backdrop/logo immediately.
            for (const auto& section : home->sections)
                for (const auto& card : section.items)
                    if (card.seriesId == contentId) {
                        if (out.model.title.empty() && !card.seriesTitle.empty())
                            out.model.title = card.seriesTitle;
                        if (out.model.backdropUrl.empty() && !card.backdropUrl.empty())
                            out.model.backdropUrl = card.backdropUrl;
                        if (out.model.logoUrl.empty() && !card.logoUrl.empty())
                            out.model.logoUrl = card.logoUrl;
                        if (!out.model.backdropUrl.empty() && !out.model.logoUrl.empty()) return;
                    }
        }
        if (const auto libs = catalogue_->cachedLibraries()) {
            for (const ether::UserLibrary& lib : *libs) {
                if (const auto page = catalogue_->cachedLibrarySections(lib.id)) {
                    for (const auto& section : page->sections)
                        for (const auto& card : section.items)
                            if (card.contentId == contentId || card.playContentId == contentId)
                                if (attachCard(card)) return;
                }
            }
        }
        if (!activeCollectionId_.empty()) {
            if (const auto items = catalogue_->cachedCollectionItems(activeCollectionId_)) {
                for (const auto& card : *items)
                    if (card.contentId == contentId || card.playContentId == contentId)
                        if (attachCard(card)) return;
            }
        }
        for (const ether::SeriesChild& c : etherSearchResults_) {
            if (c.contentId != contentId && c.playContentId != contentId) continue;
            if (out.model.title.empty() && !c.title.empty()) out.model.title = c.title;
            if (out.model.overview.empty() && !c.overview.empty()) out.model.overview = c.overview;
            if (out.model.backdropUrl.empty()) {
                out.model.backdropUrl = !c.backdropUrl.empty() ? c.backdropUrl
                                      : (!c.stillUrl.empty() ? c.stillUrl : c.posterUrl);
            }
            if (!out.model.title.empty() && !out.model.backdropUrl.empty()) return;
        }
    };
    const media::LibraryEntry* entry = library_ ? library_->find(itemId) : nullptr;
    if (entry) {
        if (const std::optional<media::DirectPlaySelector> selector =
                etherSelectorForItem(entry->id)) {
            buildEtherDetail(itemId, *selector, entry, out);
            if (selector->scopeKey == etherProfileScope()) attachArtwork(selector->itemId);
            if (out.model.seriesId.empty())
                out.model.seriesId = etherSeriesIdForItem(selector->itemId);
            if (!etherReturnSeriesId_.empty()) out.model.seriesId.clear();
            return out;
        }
    }
    const media::MediaSource* saved = nullptr;
    // WHICH SAVED LINK THIS HISTORY BELONGS TO. A display string never answers
    // this: two signed links redact to the same text, and opening the wrong one
    // plays a different release from someone else's position. The opaque id is
    // the only key; a legacy record without one may be matched by its redacted
    // path only when that path names exactly one saved link.
    const media::MediaSource* entryLink = nullptr;
    std::string linkProblem;
    if (entry) {
        if (!entry->sourceId.empty()) {
            for (const media::MediaSource& source : sourcesModel_.sources())
                if (sourceStableId(source) == entry->sourceId) { entryLink = &source; break; }
            if (!entryLink) linkProblem = "the link this item was watched from is no longer saved";
        } else {
            int matches = 0;
            for (const media::MediaSource& source : sourcesModel_.sources()) {
                if (media::redactUri(source.uri) != entry->sourceUri &&
                    source.uri != entry->sourceUri)
                    continue;
                entryLink = &source;
                ++matches;
            }
            if (matches > 1) {
                // Two links that render identically: refusing is the only honest
                // answer, because either choice could be the wrong release.
                entryLink = nullptr;
                linkProblem = "several saved links look identical; relink to resume";
            } else if (matches == 0) {
                linkProblem = "the link this item was watched from is no longer saved";
            }
        }
    }
    if (entry) {
        out.model.itemId = entry->id;
        // A stored title is the viewer's label. Without one, the saved version
        // still carries the raw delivery URI (the stored sourceUri is already
        // redacted), so the name parameter or basename can name the item.
        if (!entry->title.empty()) {
            out.model.title = entry->title;
        } else if (entryLink) {
            out.model.title = media::displayTitle(entryLink->uri);
        } else {
            out.model.title = media::redactUri(entry->sourceUri);
        }
        if (entry->positionNs > 0 && entry->durationNs > 0)
            out.model.progressFraction = static_cast<float>(entry->positionNs) /
                                         static_cast<float>(entry->durationNs);
        // A resume point is offered only for a link that is still saved and a
        // checkpoint that meets the exact offer rule (known identity, not
        // watched, position >= kResumeOfferMinNs): P0-7.
        if (entryLink && linkProblem.empty() && resumeOfferable(*entry)) {
            out.model.resumeLabel = std::string(ui::strings::kResumeFromPrefix) +
                                    timestampLabel(entry->positionNs);
            if (entry->identityStrength == media::IdentityStrength::Uncertain)
                out.model.resumeLabel += " · unverified link";
            out.model.resumePositionNs = entry->positionNs;
            out.model.checkpointNs = entry->positionNs;
        }
        if (!linkProblem.empty()) out.model.linkProblem = linkProblem;
    } else {
        for (const media::MediaSource& source : sourcesModel_.sources())
            if (source.uri == itemId) saved = &source;
        if (!saved) {
            if (!isCatalogueItem(itemId)) return std::nullopt; // neither store knows this item
            out.model.itemId = itemId;
            attachArtwork(itemId);
            if (const auto detail = catalogue_->cachedDetailShared(itemId)) {
                out.model.title = detail->title;
                if (out.model.overview.empty()) out.model.overview = detail->overview;
                if (out.model.backdropUrl.empty() && !detail->backdropUrl.empty())
                    out.model.backdropUrl = detail->backdropUrl;
                if (out.model.logoUrl.empty() && !detail->logoUrl.empty())
                    out.model.logoUrl = detail->logoUrl;
                if (out.model.seriesId.empty() && !detail->seriesId.empty())
                    out.model.seriesId = detail->seriesId;
                if (out.model.episodeSeasonNumber <= 0 && detail->seasonNumber > 0)
                    out.model.episodeSeasonNumber = detail->seasonNumber;
                std::string meta;
                auto addMeta = [&meta](const std::string& part) {
                    if (part.empty()) return;
                    if (!meta.empty()) meta += "  \xC2\xB7  ";
                    meta += part;
                };
                if (detail->year > 0) addMeta(std::to_string(detail->year));
                if (detail->runtimeMinutes > 0) {
                    const int h = detail->runtimeMinutes / 60;
                    const int m = detail->runtimeMinutes % 60;
                    if (h > 0 && m > 0) addMeta(std::to_string(h) + "h " + std::to_string(m) + "m");
                    else if (h > 0) addMeta(std::to_string(h) + "h");
                    else addMeta(std::to_string(m) + "m");
                }
                for (std::size_t gi = 0; gi < detail->genres.size() && gi < 2; ++gi)
                    addMeta(detail->genres[gi]);
                if (!detail->contentRating.empty()) addMeta(detail->contentRating);
                out.model.metadataLine = std::move(meta);
                auto detailRatings = buildRatingChips(
                    detail->ratings, detail->ratingImdb, detail->ratingTmdb,
                    detail->ratingRtCritic, detail->ratingRtAudience,
                    detail->ratingMal, detail->ratingAnilist);
                if (!detailRatings.empty()) out.model.ratings = std::move(detailRatings);
            }
            if (const auto epIt = etherEpisodeMeta_.find(itemId); epIt != etherEpisodeMeta_.end()) {
                const ether::SeriesChild& ep = epIt->second;
                if (out.model.title.empty()) {
                    out.model.title =
                        (ep.episodeNumber > 0 ? ("E" + std::to_string(ep.episodeNumber) + " \xC2\xB7 ")
                                              : std::string()) +
                        ep.title;
                }
                if (out.model.overview.empty()) out.model.overview = ep.overview;
                if (out.model.backdropUrl.empty())
                    out.model.backdropUrl = !ep.stillUrl.empty() ? ep.stillUrl : ep.posterUrl;
                if (out.model.episodeSeasonNumber <= 0 && ep.seasonNumber > 0)
                    out.model.episodeSeasonNumber = ep.seasonNumber;
            }
            if (out.model.seriesId.empty() && !out.model.isSeriesView)
                out.model.seriesId = etherSeriesIdForItem(itemId);
            if (!etherReturnSeriesId_.empty()) out.model.seriesId.clear();
            if (out.model.title.empty()) {
                if (const auto home = catalogue_->cachedHomeShared()) {
                    for (const ether::HomeSection& section : home->sections) {
                        for (const ether::TitleCard& card : section.items) {
                            if (card.contentId != itemId) continue;
                            out.model.title = card.title;
                            break;
                        }
                        if (!out.model.title.empty()) break;
                    }
                }
            }
            if (out.model.title.empty()) out.model.title = "Loading\xE2\x80\xA6";
            out.model.resumeLabel = "Ether catalogue";
        } else {
            out.model.itemId = saved->uri;
            out.model.title = media::displayTitle(saved->uri);
            // A saved source may already have progress recorded for its bytes:
            // resolve it by stable source id first, falling back to a legacy
            // record only when it carries no source id.
            if (library_) {
                const std::string savedId = sourceStableId(*saved);
                const std::string path = media::redactUri(saved->uri);
                const media::LibraryEntry* matched = nullptr;
                for (const media::LibraryEntry& e : library_->entries()) {
                    if (!e.sourceId.empty() && e.sourceId == savedId) {
                        matched = &e;
                        break;
                    }
                }
                if (matched == nullptr && std::count_if(sourcesModel_.sources().begin(),
                    sourcesModel_.sources().end(), [&](const auto& candidate) {
                        return media::redactUri(candidate.uri) == path;
                    }) == 1) {
                    for (const media::LibraryEntry& e : library_->entries()) {
                        if (!e.sourceId.empty()) continue;
                        if (e.sourceUri != path && e.sourceUri != saved->uri) continue;
                        matched = &e;
                        break;
                    }
                }
                if (matched != nullptr) {
                    if (matched->durationNs > 0)
                        out.model.progressFraction = static_cast<float>(matched->positionNs) /
                                                     static_cast<float>(matched->durationNs);
                    if (resumeOfferable(*matched)) {
                        out.model.resumeLabel = std::string(ui::strings::kResumeFromPrefix) +
                                                timestampLabel(matched->positionNs);
                        if (matched->identityStrength == media::IdentityStrength::Uncertain)
                            out.model.resumeLabel += " · unverified link";
                        out.model.resumePositionNs = matched->positionNs;
                        out.model.checkpointNs = matched->positionNs;
                    }
                }
            }
        }
    }

    // The versions are exactly the saved sources for this item. Nothing about
    // one is invented: an unavailable source keeps its row and its reason.
    const auto addVersion = [&out](const media::MediaSource& source) {
        ui::DetailVersion version;
        version.row.id = versionIdentity(source);
        version.row.label = versionLabel(source);
        version.row.available = source.available;
        if (!source.available) version.row.reason = "source is unavailable";
        version.sourceUri = source.uri;
        if (version.row.available && out.model.preferredVersionId.empty())
            out.model.preferredVersionId = version.row.id;
        out.model.versions.push_back(std::move(version));
        out.etherFileIds.push_back({});
        out.sources.push_back(source);
    };
    if (entry) {
        // Exactly the release this history belongs to. Not "every source that
        // looks like it": that is how a resume lands on the wrong film.
        if (entryLink) addVersion(*entryLink);
    } else if (saved) {
        addVersion(*saved);
    } else {
        // Catalogue entries are read-only metadata unless the session's
        // negotiated capabilities advertise Ether direct-play grant v1. With
        // grants supported, concrete explicit offers become playable; legacy or
        // unknown capabilities stay catalogue-only (never fake Play, never
        // probe playback/start).
        if (const auto detail = catalogue_->cachedDetailShared(itemId)) {
            const bool isSeries = detail->type == "series" || detail->type == "show";
            if (isSeries) {
                // Apple TV-style Series show page: horizontal season pill bar +
                // 16:9 widescreen episode card shelf + focused-episode spotlight.
                out.model.isSeriesView = true;
                out.model.preferredVersionId.clear();

                std::string metaLine;
                if (detail->year > 0) metaLine = std::to_string(detail->year);
                const auto cachedSeasons = catalogue_->cachedSeasons(itemId);
                if (!cachedSeasons) {
                    out.model.seasonsLoading = true;
                    out.model.episodesLoading = true;
                    if (etherSeasonsRequestedId_ != itemId) {
                        catalogue_->requestSeasons(itemId);
                        etherSeasonsRequestedId_ = itemId;
                    }
                    out.model.resumeLabel = metaLine.empty() ? std::string("TV Series")
                                                             : (metaLine + " \xC2\xB7 TV Series");
                    return out;
                }

                // Populate season selector tabs.
                int defaultSeason = -1;
                int nonSpecialCount = 0;
                for (const ether::SeriesChild& s : *cachedSeasons) {
                    const bool specials = s.isSpecials || s.seasonNumber == 0;
                    if (!specials) {
                        ++nonSpecialCount;
                        if (defaultSeason < 0) defaultSeason = s.seasonNumber;
                    }
                    ui::DetailSeasonTab tab;
                    tab.seasonNumber = s.seasonNumber;
                    tab.label = specials ? std::string("Specials")
                                         : ("Season " + std::to_string(s.seasonNumber));
                    tab.episodeCount = s.episodeCount;
                    out.model.seasons.push_back(std::move(tab));
                }
                if (defaultSeason < 0 && !cachedSeasons->empty())
                    defaultSeason = cachedSeasons->front().seasonNumber;

                if (nonSpecialCount > 0) {
                    if (!metaLine.empty()) metaLine += " \xC2\xB7 ";
                    metaLine += std::to_string(nonSpecialCount) +
                                (nonSpecialCount == 1 ? " Season" : " Seasons");
                }
                if (!detail->genres.empty()) {
                    if (!metaLine.empty()) metaLine += " \xC2\xB7 ";
                    metaLine += detail->genres.front();
                    if (detail->genres.size() > 1) metaLine += " \xC2\xB7 " + detail->genres[1];
                }
                out.model.resumeLabel = metaLine.empty() ? std::string("TV Series") : metaLine;

                // Resolve active season: honor user selection if valid, else first non-specials season.
                int activeSeason = defaultSeason;
                if (etherSeriesSeason_.has_value()) {
                    for (const ether::SeriesChild& s : *cachedSeasons) {
                        if (s.seasonNumber == *etherSeriesSeason_) {
                            activeSeason = *etherSeriesSeason_;
                            break;
                        }
                    }
                }
                out.model.selectedSeasonNumber = activeSeason;

                if (activeSeason < 0) return out;

                const auto cachedEps = catalogue_->cachedEpisodes(itemId, activeSeason);
                if (!cachedEps) {
                    out.model.episodesLoading = true;
                    if (etherEpisodesRequestedKey_.first != itemId ||
                        etherEpisodesRequestedKey_.second != activeSeason) {
                        catalogue_->requestEpisodes(itemId, activeSeason);
                        etherEpisodesRequestedKey_ = {itemId, activeSeason};
                    }
                    return out;
                }

                // Populate 16:9 episode cards and compute Smart Next Up CTA.
                std::string focusedId, focusedLabel;
                bool focusedInProgress = false;
                std::string inProgressId, inProgressLabel;
                std::string nextUnwatchedId, nextUnwatchedLabel;
                bool sawWatched = false;
                const std::string scope = etherProfileScope();
                for (const ether::SeriesChild& ep : *cachedEps) {
                    const std::string epId =
                        !ep.playContentId.empty() ? ep.playContentId : ep.contentId;
                    if (epId.empty()) continue;
                    etherEpisodeMeta_[epId] = ep;
                    etherEpisodeSeriesId_[epId] = itemId;
                    if (!ep.contentId.empty()) etherEpisodeSeriesId_[ep.contentId] = itemId;

                    ui::DetailEpisodeCard card;
                    card.id = "ether-episode:" + epId;
                    card.seasonNumber = ep.seasonNumber > 0 ? ep.seasonNumber : activeSeason;
                    card.episodeNumber = ep.episodeNumber;
                    card.title = ep.title.empty()
                                     ? ("Episode " + std::to_string(ep.episodeNumber))
                                     : ep.title;
                    card.overview = ep.overview;
                    card.artworkUrl = !ep.stillUrl.empty()
                                          ? ep.stillUrl
                                          : (!ep.backdropUrl.empty()
                                                 ? ep.backdropUrl
                                                 : (!ep.posterUrl.empty() ? ep.posterUrl
                                                                          : out.model.backdropUrl));
                    card.runtimeMinutes = ep.runtimeMinutes;
                    card.played = ep.played;
                    card.inProgress = ep.inProgress;
                    double posSec = ep.positionSeconds;
                    double durSec = ep.durationSeconds;
                    if (!card.inProgress && library_) {
                        for (const media::LibraryEntry& entry : library_->entries()) {
                            if (entry.watched || entry.positionNs < 10'000'000'000LL) continue;
                            const auto sel = etherSelectorForItem(entry.id);
                            if (!sel || sel->scopeKey != scope || sel->itemId != epId) continue;
                            card.inProgress = true;
                            posSec = static_cast<double>(entry.positionNs) / 1e9;
                            if (durSec <= 0 && entry.durationNs > 0)
                                durSec = static_cast<double>(entry.durationNs) / 1e9;
                            break;
                        }
                    }
                    if (card.inProgress && posSec > 0 && durSec > 0) {
                        card.progressFraction =
                            static_cast<float>(std::clamp(posSec / durSec, 0.0, 1.0));
                        const int leftMin = std::max(1, static_cast<int>((durSec - posSec) / 60.0));
                        card.resumeLabel = std::to_string(leftMin) + "m left";
                    } else if (card.inProgress && posSec >= 10) {
                        const int atMin = std::max(1, static_cast<int>(posSec / 60.0));
                        card.resumeLabel = "At " + std::to_string(atMin) + "m";
                    }

                    const std::string epCode =
                        (card.seasonNumber > 0 ? ("S" + std::to_string(card.seasonNumber) + " \xC2\xB7 ")
                                               : std::string()) +
                        "E" + std::to_string(card.episodeNumber);
                    if (card.played) sawWatched = true;
                    if (!etherFocusEpisodeId_.empty() &&
                        (epId == etherFocusEpisodeId_ || ep.contentId == etherFocusEpisodeId_)) {
                        focusedId = card.id;
                        focusedInProgress = card.inProgress;
                        focusedLabel = (card.inProgress ? "Resume " : "Play ") + epCode;
                    }
                    if (inProgressId.empty() && card.inProgress) {
                        inProgressId = card.id;
                        inProgressLabel = "Resume " + epCode;
                    }
                    if (nextUnwatchedId.empty() && sawWatched && !card.played && !card.inProgress) {
                        nextUnwatchedId = card.id;
                        nextUnwatchedLabel = "Play " + epCode;
                    }

                    ui::DetailVersion versionRow;
                    versionRow.row.id = card.id;
                    versionRow.row.label = card.title;
                    versionRow.row.available = true;
                    out.model.versions.push_back(std::move(versionRow));
                    out.etherFileIds.push_back({});
                    out.model.episodes.push_back(std::move(card));
                }
                if (!focusedId.empty()) {
                    out.model.primaryEpisodeId = std::move(focusedId);
                    out.model.primaryEpisodeLabel = std::move(focusedLabel);
                    out.model.primaryEpisodeInProgress = focusedInProgress;
                } else if (!inProgressId.empty()) {
                    out.model.primaryEpisodeId = std::move(inProgressId);
                    out.model.primaryEpisodeLabel = std::move(inProgressLabel);
                    out.model.primaryEpisodeInProgress = true;
                } else if (!nextUnwatchedId.empty()) {
                    out.model.primaryEpisodeId = std::move(nextUnwatchedId);
                    out.model.primaryEpisodeLabel = std::move(nextUnwatchedLabel);
                    out.model.primaryEpisodeInProgress = false;
                } else if (!out.model.episodes.empty()) {
                    const ui::DetailEpisodeCard& first = out.model.episodes.front();
                    out.model.primaryEpisodeId = first.id;
                    out.model.primaryEpisodeInProgress = first.inProgress;
                    out.model.primaryEpisodeLabel =
                        std::string(first.inProgress ? "Resume " : "Play ") +
                        (first.seasonNumber > 0
                             ? ("S" + std::to_string(first.seasonNumber) + " \xC2\xB7 ")
                             : std::string()) +
                        "E" + std::to_string(first.episodeNumber);
                }
                return out;
            }
            const bool grantsSupported = catalogue_->directPlaySupported();
            const std::string scopeKey = catalogue_->scope().key();
            std::optional<media::DirectPlayPin> pin;
            const auto pinIt = etherPins_.find(scopeKey + "|" + itemId);
            if (pinIt != etherPins_.end() && pinIt->second.scopeKey == scopeKey &&
                pinIt->second.pinned()) {
                pin = media::directPlayPinFromBinding(pinIt->second);
            } else if (const media::DirectPlayPin* durable = lookupPin(scopeKey, itemId);
                       durable != nullptr) {
                pin = *durable;
            }
            if (grantsSupported) {
                int availableExplicit = 0;
                bool hasAutoRow = false;
                for (const ether::MediaVersion& v : detail->versions) {
                    if (v.autoSlot) {
                        if (hasAutoRow) continue;
                        hasAutoRow = true;
                        ui::DetailVersion version;
                        version.row.id = "ether:auto";
                        version.row.label = "Auto \xC2\xB7 Best available quality";
                        version.row.available = true;
                        version.row.reason.clear();
                        out.model.versions.push_back(std::move(version));
                        out.etherFileIds.push_back({});
                        if (out.model.preferredVersionId.empty())
                            out.model.preferredVersionId = "ether:auto";
                        continue;
                    }
                    // Skip unresolved placeholder/logical slots so the viewer
                    // never sees red unselectable "ether_placeholder_slot" rows.
                    if (v.placeholder || !ether::isExplicitFileOffer(v.fileId)) continue;
                    ui::DetailVersion version;
                    version.row.id = "ether:" + itemId + ":" + v.fileId;
                    version.row.label = catalogueVersionLabel(v);
                    version.row.available = true;
                    version.row.reason.clear();
                    ++availableExplicit;
                    out.model.versions.push_back(std::move(version));
                    out.etherFileIds.push_back(v.fileId);
                    if (out.model.preferredVersionId.empty())
                        out.model.preferredVersionId = out.model.versions.back().row.id;
                }
                // Auto is offered when multiple explicit versions exist, when
                // the server returned an auto_slot, or when only unresolved
                // placeholder slots were listed.
                if (!hasAutoRow && (availableExplicit > 1 ||
                                    (availableExplicit == 0 && !detail->versions.empty()))) {
                    ui::DetailVersion autoVersion;
                    autoVersion.row.id = "ether:auto";
                    autoVersion.row.label = "Auto \xC2\xB7 Best available quality";
                    autoVersion.row.available = true;
                    autoVersion.row.reason.clear();
                    out.model.versions.push_back(std::move(autoVersion));
                    out.etherFileIds.push_back({});
                    if (out.model.preferredVersionId.empty())
                        out.model.preferredVersionId = "ether:auto";
                }
                if (out.model.versions.empty()) {
                    ui::DetailVersion version;
                    version.row.id = "ether:empty";
                    version.row.label = "No playable sources yet";
                    version.row.available = false;
                    version.row.reason = "ether_catalogue_no_versions";
                    out.model.versions.push_back(std::move(version));
                    out.etherFileIds.push_back({});
                } else if (!catalogue_->liveVersionsLoaded(itemId)) {
                    ui::DetailVersion liveRow;
                    liveRow.row.id = "ether:live-versions";
                    const bool searching = etherLiveVersionsLoadingId_ == itemId;
                    liveRow.row.label = searching
                                            ? "Searching all releases\xE2\x80\xA6"
                                            : "Find all versions \xC2\xB7 Browse live releases";
                    liveRow.row.available = !searching;
                    liveRow.row.reason = searching ? "loading" : "";
                    out.model.versions.push_back(std::move(liveRow));
                    out.etherFileIds.push_back({});
                }
                auto matchFileId = [&](const std::string& targetFileId) -> bool {
                    if (targetFileId.empty()) return false;
                    for (std::size_t i = 0; i < out.etherFileIds.size(); ++i) {
                        if (out.etherFileIds[i] != targetFileId) continue;
                        if (out.model.versions[i].row.available) {
                            out.model.preferredVersionId = out.model.versions[i].row.id;
                            return true;
                        }
                    }
                    return false;
                };
                auto applyDetailResumeFallback = [&]() {
                    if (detail->inProgress && !detail->played && detail->positionSeconds > 0) {
                        const std::int64_t posNs =
                            static_cast<std::int64_t>(detail->positionSeconds * 1e9);
                        out.model.resumeLabel =
                            std::string(ui::strings::kResumeFromPrefix) + timestampLabel(posNs);
                        out.model.resumePositionNs = posNs;
                        out.model.checkpointNs = posNs;
                        if (detail->runtimeMinutes > 0) {
                            const double durSec = static_cast<double>(detail->runtimeMinutes) * 60.0;
                            out.model.progressFraction = static_cast<float>(
                                std::clamp(detail->positionSeconds / durSec, 0.0, 1.0));
                        }
                    }
                };
                if (pin.has_value() && pin->pinned()) {
                    // Prefer the exact pinned edition for Resume/Retry so a
                    // reranked offer list cannot substitute another release.
                    bool matched = false;
                    if (pin->selection == "auto") {
                        for (std::size_t i = 0; i < out.model.versions.size(); ++i) {
                            if (out.model.versions[i].row.id != "ether:auto") continue;
                            if (!out.model.versions[i].row.available) continue;
                            out.model.preferredVersionId = "ether:auto";
                            matched = true;
                            break;
                        }
                    }
                    if (!matched) matched = matchFileId(pin->fileId);
                    // When an offer's numeric file_id rotates, Ether still matches
                    // the exact previously played release by SHA-256 digest and
                    // reports it in user_data.last_file_id.
                    if (!matched) matched = matchFileId(detail->lastFileId);
                    if (!matched) {
                        // The pinned edition is no longer offered exactly: fail
                        // closed to the versions list, never substitute another.
                        out.model.preferredVersionId.clear();
                        out.model.resumeLabel = "Pinned version unavailable";
                        out.model.resumePositionNs = 0;
                        out.model.checkpointNs.reset();
                        out.model.progressFraction.reset();
                    } else {
                        bool haveResume = false;
                        if (library_) {
                            if (const media::LibraryEntry* entry =
                                    library_->find(pin->identityKey())) {
                                if (!entry->watched && entry->positionNs > 0) {
                                    out.model.resumeLabel =
                                        std::string(ui::strings::kResumeFromPrefix) +
                                        timestampLabel(entry->positionNs);
                                    out.model.resumePositionNs = entry->positionNs;
                                    out.model.checkpointNs = entry->positionNs;
                                    if (entry->durationNs > 0)
                                        out.model.progressFraction =
                                            static_cast<float>(entry->positionNs) /
                                            static_cast<float>(entry->durationNs);
                                    haveResume = true;
                                }
                            }
                        }
                        if (!haveResume) applyDetailResumeFallback();
                    }
                } else if (matchFileId(detail->lastFileId)) {
                    // Server recognized the last-played release even without a
                    // local pin (e.g. rotated offer ID or played on another device).
                    bool haveResume = false;
                    if (library_) {
                        const std::string prefix =
                            "ether-direct|" + scopeKey + "|" + itemId + "|";
                        for (const media::LibraryEntry& entry : library_->entries()) {
                            if (entry.id.rfind(prefix, 0) != 0 || entry.watched ||
                                entry.positionNs <= 0)
                                continue;
                            out.model.resumeLabel =
                                std::string(ui::strings::kResumeFromPrefix) +
                                timestampLabel(entry.positionNs);
                            out.model.resumePositionNs = entry.positionNs;
                            out.model.checkpointNs = entry.positionNs;
                            if (entry.durationNs > 0)
                                out.model.progressFraction =
                                    static_cast<float>(entry.positionNs) /
                                    static_cast<float>(entry.durationNs);
                            haveResume = true;
                            break;
                        }
                    }
                    if (!haveResume) applyDetailResumeFallback();
                } else if (library_ && !pin.has_value()) {
                    // Progress for an Ether direct-play identity whose pinned
                    // selector is missing/expired: catalogue versions only, no
                    // primary action that could substitute another edition.
                    const std::string prefix =
                        "ether-direct|" + scopeKey + "|" + itemId + "|";
                    for (const media::LibraryEntry& entry : library_->entries()) {
                        if (entry.id.rfind(prefix, 0) != 0 || entry.watched) continue;
                        out.model.preferredVersionId.clear();
                        out.model.resumeLabel = "Pinned version unavailable";
                        out.model.resumePositionNs = 0;
                        out.model.checkpointNs.reset();
                        out.model.progressFraction.reset();
                        break;
                    }
                }
                if (out.model.resumeLabel == "Ether catalogue") out.model.resumeLabel = "Ether direct play";
                out.model.alternateResumeNs = out.model.checkpointNs
                                                  ? out.model.checkpointNs
                                                  : resolveEtherResumeNs(scopeKey, itemId);
            } else {
            const bool single = detail->versions.size() == 1;
            for (const ether::MediaVersion& v : detail->versions) {
                ui::DetailVersion version;
                version.row.id = "ether:" + itemId + ":" + v.fileId;
                version.row.label = catalogueVersionLabel(v);
                if (single)
                    version.row.label += " (" + std::string(ui::strings::kMetadataOnly) + ")";
                version.row.available = false;
                version.row.reason = ether::kCataloguePlayReasonCode;
                out.model.versions.push_back(std::move(version));
                out.etherFileIds.push_back({});
            }
            if (out.model.versions.empty()) {
                ui::DetailVersion version;
                version.row.id = "ether:empty";
                version.row.label = "No playable sources yet";
                version.row.available = false;
                version.row.reason = "ether_catalogue_no_versions";
                out.model.versions.push_back(std::move(version));
                out.etherFileIds.push_back({});
            }
            }
        } else {
            ui::DetailVersion version;
            version.row.id = "ether:pending";
            version.row.available = false;
            if (etherDetailState_ == ether::CatalogueState::Loading) {
                version.row.label = "Finding playable sources\xE2\x80\xA6";
                version.row.reason = "loading";
            } else {
                version.row.label = "Sources unavailable";
                version.row.reason = etherDetailReasonCode_.empty() ? "offline"
                                                                    : etherDetailReasonCode_;
            }
            out.model.versions.push_back(std::move(version));
            out.etherFileIds.push_back({});
        }
    }

    // The probe's summary is shown only for the delivery path it actually
    // opened; other versions of the item have proved nothing yet.
    if (probeSummary_.reported) {
        for (std::size_t i = 0; i < out.model.versions.size() && i < out.sources.size(); ++i) {
            if (out.sources[i].uri != probeSummary_.uri) continue;
            ui::DetailProbe probe;
            probe.videoCodec = probeSummary_.videoCodec;
            probe.width = probeSummary_.width;
            probe.height = probeSummary_.height;
            probe.audioTracks = probeSummary_.audioTracks;
            probe.subtitleTracks = probeSummary_.subtitleTracks;
            probe.chaptersKnown = probeSummary_.chaptersKnown;
            probe.chapterCount = probeSummary_.chapterCount;
            out.model.probe = std::move(probe);
            break;
        }
    }
    return out;
}

bool ShellRuntime::isCatalogueItem(const std::string& itemId) const {
    if (!catalogue_ || itemId.empty()) return false;
    if (library_ && library_->find(itemId) != nullptr) return false;
    for (const media::MediaSource& source : sourcesModel_.sources())
        if (source.uri == itemId) return false;
    if (catalogue_->hasCachedDetail(itemId)) return true;
    if (const auto home = catalogue_->cachedHomeShared()) {
        for (const ether::HomeSection& section : home->sections)
            for (const ether::TitleCard& card : section.items)
                if (card.contentId == itemId || card.playContentId == itemId ||
                    card.seriesId == itemId)
                    return true;
    }
    if (const auto libs = catalogue_->cachedLibraries()) {
        for (const ether::UserLibrary& lib : *libs) {
            if (const auto page = catalogue_->cachedLibrarySections(lib.id)) {
                for (const ether::HomeSection& section : page->sections)
                    for (const ether::TitleCard& card : section.items)
                        if (card.contentId == itemId || card.playContentId == itemId ||
                            card.seriesId == itemId)
                            return true;
            }
        }
    }
    if (!activeCollectionId_.empty()) {
        if (const auto items = catalogue_->cachedCollectionItems(activeCollectionId_)) {
            for (const ether::TitleCard& card : *items)
                if (card.contentId == itemId || card.playContentId == itemId ||
                    card.seriesId == itemId)
                    return true;
        }
    }
    for (const auto& [_, sid] : etherEpisodeSeriesId_)
        if (sid == itemId) return true;
    if (const auto cur = catalogue_->cachedDetailShared(etherDetailContentId_);
        cur && cur->seriesId == itemId)
        return true;
    return itemId == etherDetailContentId_ || etherEpisodeMeta_.contains(itemId);
}

bool ShellRuntime::isKnownSeriesItem(const std::string& itemId) const {
    if (!catalogue_ || itemId.empty()) return false;
    auto isShowType = [](std::string_view t) { return t == "series" || t == "show"; };
    if (const auto detail = catalogue_->cachedDetailShared(itemId)) {
        return isShowType(detail->type);
    }
    if (const auto home = catalogue_->cachedHomeShared()) {
        for (const ether::HomeSection& section : home->sections)
            for (const ether::TitleCard& card : section.items)
                if (card.seriesId == itemId ||
                    (card.contentId == itemId && isShowType(card.type)))
                    return true;
    }
    for (const auto& [_, sid] : etherEpisodeSeriesId_)
        if (sid == itemId) return true;
    if (const auto cur = catalogue_->cachedDetailShared(etherDetailContentId_);
        cur && cur->seriesId == itemId)
        return true;
    for (const ether::SeriesChild& c : etherSearchResults_) {
        if (c.contentId == itemId) return isShowType(c.type);
    }
    if (const auto libs = catalogue_->cachedLibraries()) {
        for (const ether::UserLibrary& lib : *libs) {
            if (const auto page = catalogue_->cachedLibrarySections(lib.id)) {
                for (const ether::HomeSection& section : page->sections)
                    for (const ether::TitleCard& card : section.items)
                        if (card.contentId == itemId) return isShowType(card.type);
            }
        }
    }
    if (!activeCollectionId_.empty()) {
        if (const auto items = catalogue_->cachedCollectionItems(activeCollectionId_)) {
            for (const ether::TitleCard& card : *items)
                if (card.contentId == itemId) return isShowType(card.type);
        }
    }
    return false;
}

bool ShellRuntime::openDetail(const std::string& itemId, ui::FrameTime now) {
    if (!catalogue_) return false;
    detailVersionMenu_.reset();
    const std::optional<media::DirectPlaySelector> etherRoute = etherSelectorForItem(itemId);
    const bool catalogueItem = isCatalogueItem(itemId);
    const bool etherDetail = catalogueItem || etherRoute.has_value();
    cancelEtherDetailRequest();
    if (etherDetail) {
        cancelPendingEtherGrant();
        pendingPlay_.reset();
        etherGrantStatus_.clear();
        etherGrantReasonCode_.clear();
        etherDetailContentId_ = etherRoute ? etherRoute->itemId : itemId;
        if (catalogue_->hasCachedDetail(etherDetailContentId_)) {
            etherDetailState_ = ether::CatalogueState::Loaded;
            etherDetailReasonCode_ = "loaded";
            etherDetailReason_.clear();
            maybeAutoLoadLiveVersions(etherDetailContentId_);
        } else {
            etherDetailState_ = ether::CatalogueState::Loading;
            etherDetailReasonCode_ = "loading";
            etherDetailReason_.clear();
        }
    } else {
        clearEtherDetailTracking();
    }
    std::optional<DetailBuild> built = buildDetail(itemId);
    if (!built) return false;
    detailItemId_ = built->model.itemId;
    detailVersions_ = built->model.versions;
    detailSources_ = std::move(built->sources);
    detailEtherFileIds_ = std::move(built->etherFileIds);
    detailInteractionSignature_ = detailInteractionSignature(built->model);
    detailReturnRoute_ = route_; // Home or Search: Back returns there
    detailScreen_ = std::make_unique<ui::DetailScreen>(built->model, now);
    for (std::size_t ei = 0; ei < built->model.episodes.size() && ei < 12; ++ei) {
        artwork_.prefetch(built->model.episodes[ei].artworkUrl, false);
    }
    if (!etherGrantStatus_.empty()) detailScreen_->setStatus(etherGrantStatus_);
    if (etherDetail && !catalogue_->hasCachedDetail(etherDetailContentId_)) {
        etherDetailRequestId_ = catalogue_->requestDetail(etherDetailContentId_);
        if (etherDetailRequestId_ == 0) {
            const ether::CatalogueStatus status = catalogue_->status();
            etherDetailState_ = status.state == ether::CatalogueState::Unauthorized
                                    ? ether::CatalogueState::Unauthorized
                                    : (status.state == ether::CatalogueState::Unconfigured
                                           ? ether::CatalogueState::Unconfigured
                                           : ether::CatalogueState::Offline);
            etherDetailReasonCode_ = status.reasonCode.empty() ? "offline" : status.reasonCode;
            etherDetailReason_ = status.reason;
        }
    }
    // Eliminate the Detail -> Seasons -> Episodes waterfall on TV series: when
    // we already know the clicked card is a series (from Search/Home/Library),
    // queue Seasons and speculative Season 1 Episodes immediately alongside Detail.
    if (etherDetail && isKnownSeriesItem(etherDetailContentId_)) {
        if (!catalogue_->cachedSeasons(etherDetailContentId_) &&
            etherSeasonsRequestedId_ != etherDetailContentId_) {
            catalogue_->requestSeasons(etherDetailContentId_);
            etherSeasonsRequestedId_ = etherDetailContentId_;
        }
        const int targetSeason = etherSeriesSeason_.value_or(1);
        if (targetSeason >= 0 &&
            !catalogue_->cachedEpisodes(etherDetailContentId_, targetSeason)) {
            catalogue_->requestEpisodes(etherDetailContentId_, targetSeason);
        }
    }
    enterRoute("detail");
    return true;
}

void ShellRuntime::applyCatalogueUpdates(ui::FrameTime now) {
    if (!catalogue_) return;
    bool changed = false;
    const std::string currentScope = catalogue_->scope().key();
    const std::uint64_t currentGeneration = catalogue_->generation();
    while (std::optional<ether::CatalogueResult> result = catalogue_->poll()) {
        // Both the scope key and session generation must match, so a same-scope
        // credential replacement cannot let an old result land.
        if (result->scopeKey != currentScope || result->generation != currentGeneration)
            continue;
        if (result->kind == ether::CatalogueRequestKind::Detail) {
            // A Detail result belongs to the exact request id still awaited
            // for the current catalogue item.
            if (etherDetailRequestId_ == 0 ||
                result->requestId != etherDetailRequestId_ ||
                result->contentId != etherDetailContentId_)
                continue;
            etherDetailRequestId_ = 0;
            etherDetailState_ = result->state;
            etherDetailReasonCode_ = result->reasonCode;
            etherDetailReason_ = result->reason;
            if (result->state == ether::CatalogueState::Loaded) {
                homeDirty_ = true;
                maybeAutoLoadLiveVersions(etherDetailContentId_);
                if (result->detail.type == "series" || result->detail.type == "show") {
                    if (!catalogue_->cachedSeasons(etherDetailContentId_) &&
                        etherSeasonsRequestedId_ != etherDetailContentId_) {
                        catalogue_->requestSeasons(etherDetailContentId_);
                        etherSeasonsRequestedId_ = etherDetailContentId_;
                    }
                    if (!catalogue_->cachedEpisodes(etherDetailContentId_, 1)) {
                        catalogue_->requestEpisodes(etherDetailContentId_, 1);
                    }
                }
            }
            changed = true;
        } else if (result->kind == ether::CatalogueRequestKind::DirectPlay) {
            handleEtherGrantResult(*result, now, changed);
        } else if (result->kind == ether::CatalogueRequestKind::Seasons ||
                   result->kind == ether::CatalogueRequestKind::Episodes) {
            if (result->contentId == etherDetailContentId_) changed = true;
        } else if (result->kind == ether::CatalogueRequestKind::LiveVersions) {
            if (etherLiveVersionsLoadingId_ == result->contentId)
                etherLiveVersionsLoadingId_.clear();
            if (result->contentId == etherDetailContentId_) {
                if (detailScreen_) {
                    detailScreen_->setStatus(
                        result->state == ether::CatalogueState::Loaded
                            ? (result->count > 0 ? std::string()
                                                 : "No extra releases found")
                            : ("Could not load live releases (" + result->reasonCode + ")"));
                }
                changed = true;
            }
        } else if (result->kind == ether::CatalogueRequestKind::Libraries ||
                   result->kind == ether::CatalogueRequestKind::LibrarySections ||
                   result->kind == ether::CatalogueRequestKind::ServerCollections ||
                   result->kind == ether::CatalogueRequestKind::PersonalCollections ||
                   result->kind == ether::CatalogueRequestKind::CollectionItems) {
            if (result->kind == ether::CatalogueRequestKind::Libraries) {
                etherLibrariesError_ =
                    result->state == ether::CatalogueState::Loaded
                        ? std::string()
                        : ("Libraries unavailable (" + result->reasonCode + ")");
            } else if (result->kind == ether::CatalogueRequestKind::ServerCollections ||
                       result->kind == ether::CatalogueRequestKind::PersonalCollections) {
                etherCollectionsError_ =
                    result->state == ether::CatalogueState::Loaded
                        ? std::string()
                        : ("Collections unavailable (" + result->reasonCode + ")");
            }
            if (route_ == "libraries" || route_ == "collections") changed = true;
        } else if (result->kind == ether::CatalogueRequestKind::Search) {
            if (result->requestId == etherSearchRequestId_ &&
                result->contentId == etherSearchQuery_) {
                etherSearchRequestId_ = 0;
                if (result->state == ether::CatalogueState::Loaded) {
                    etherSearchResults_ = result->children;
                    if (searchScreen_) {
                        searchScreen_->setStatus(
                            etherSearchResults_.empty()
                                ? "No Ether matches"
                                : (std::to_string(etherSearchResults_.size()) +
                                   (etherSearchResults_.size() == 1 ? " Ether match"
                                                                    : " Ether matches")));
                        if (nativeImeAvailable_ && !imePanelRequested_ &&
                            !etherSearchResults_.empty() &&
                            (searchScreen_->focusedId() == std::string(ui::SearchScreen::kInputKeyId) ||
                             searchScreen_->focusedId() == std::string(ui::SearchScreen::kVoiceKeyId))) {
                            searchScreen_->refresh(searchItems(), now);
                            searchScreen_->focusResults();
                        }
                    }
                } else {
                    etherSearchResults_.clear();
                    if (searchScreen_) searchScreen_->setStatus("Ether search unavailable");
                }
                changed = true;
            }
        } else if (result->kind == ether::CatalogueRequestKind::MarkWatched ||
                   result->kind == ether::CatalogueRequestKind::Dismiss) {
            const bool watched = result->kind == ether::CatalogueRequestKind::MarkWatched;
            if (result->state == ether::CatalogueState::Loaded) {
                homeStatus_ = watched ? "Marked as watched" : "Dismissed from Continue Watching";
            } else {
                homeStatus_ = watched ? "Could not mark watched" : "Could not dismiss item";
            }
            changed = true;
        } else if (result->kind == ether::CatalogueRequestKind::NextEpisode) {
            if (result->requestId == nextEpisodeRequestId_ &&
                result->contentId == activePlaybackItemId_) {
                nextEpisodeRequestId_ = 0;
                if (result->state == ether::CatalogueState::Loaded && result->nextEpisode &&
                    !result->nextEpisode->contentId.empty()) {
                    nextEpisode_ = result->nextEpisode;
                } else {
                    nextEpisode_.reset();
                }
            }
        } else if (result->kind == ether::CatalogueRequestKind::Home) {
            changed = true;
        }
    }
    const std::uint64_t revision = catalogue_->revision();
    if (revision != lastCatalogueRevision_) {
        lastCatalogueRevision_ = revision;
        changed = true;
    }
    if (changed) {
        // Avoid rebuilding off-screen Home (280+ cards) or Search (280+ items)
        // on Detail/Seasons/Episodes/LiveVersions updates: mark them dirty and
        // refresh lazily when returning to those routes.
        if (isShelfRootRoute()) {
            refreshHome(now);
        } else {
            homeDirty_ = true;
        }
        if (route_ == "search") {
            refreshSearch();
        } else {
            searchDirty_ = true;
        }
        if (route_ == "detail" && detailScreen_ && !etherDetailContentId_.empty())
            refreshDetail(now);
    }
}

void ShellRuntime::refreshCatalogueViews(ui::FrameTime now) {
    refreshHome(now);
    refreshSearch();
    if (route_ == "detail" && detailScreen_ && !etherDetailContentId_.empty())
        refreshDetail(now);
}

void ShellRuntime::refreshDetail(ui::FrameTime now) {
    if (!detailScreen_ || detailItemId_.empty()) return;
    std::optional<DetailBuild> built = buildDetail(detailItemId_);
    if (!built) {
        // The saved/library item vanished from the latest committed snapshot:
        // keep the route honest and offer no stale version that could play it.
        detailVersions_.clear();
        detailSources_.clear();
        detailEtherFileIds_.clear();
        ui::DetailModel gone;
        gone.itemId = detailItemId_;
        gone.title = media::displayTitle(detailItemId_);
        gone.linkProblem = "This title is no longer saved";
        detailScreen_->refresh(std::move(gone), now);
        return;
    }
    detailVersions_ = built->model.versions;
    detailSources_ = std::move(built->sources);
    detailEtherFileIds_ = std::move(built->etherFileIds);
    const std::uint64_t signature = detailInteractionSignature(built->model);
    const bool topologyChanged = signature != detailInteractionSignature_;
    detailInteractionSignature_ = signature;
    detailScreen_->refresh(std::move(built->model), now);
    if (detailScreen_) {
        // Prefetch episode stills for Series view so horizontal episode glides are instant.
        if (const auto eps = catalogue_ && etherSeriesSeason_
                                 ? catalogue_->cachedEpisodes(detailItemId_, *etherSeriesSeason_)
                                 : std::nullopt) {
            for (std::size_t ei = 0; ei < eps->size() && ei < 12; ++ei) {
                const auto& ep = (*eps)[ei];
                const std::string& url =
                    !ep.stillUrl.empty() ? ep.stillUrl : (!ep.backdropUrl.empty() ? ep.backdropUrl : ep.posterUrl);
                artwork_.prefetch(url, false);
            }
        }
    }
    if (!etherGrantStatus_.empty()) detailScreen_->setStatus(etherGrantStatus_);
    if (route_ == "detail") publishPresentedInteraction(topologyChanged);
}

bool ShellRuntime::openSavedSource(const std::string& uri) {
    for (const media::MediaSource& source : sourcesModel_.sources()) {
        if (source.uri != uri) continue;
        if (!source.available) return false;
        invalidatePlayIntent();
        stagePendingPlay(source, media::PlayIntent::PlayDefault, std::nullopt);
        SILO_EVENT(EventCode::UiOpenPending,
                   {.routeBefore = routeIdOf(route_),
                    .a = static_cast<std::int64_t>(sourceCategoryOf(source.type))});
        return true;
    }
    return false;
}

bool ShellRuntime::requestEtherGrant(const std::string& itemId, const std::string& fileId,
                                    const std::string& versionRowId, media::PlayIntent intent,
                                    std::optional<std::int64_t> checkpointNs) {
    if (!catalogue_ || !catalogue_->directPlaySupported()) {
        etherGrantReasonCode_ = ether::kCataloguePlayReasonCode;
        etherGrantStatus_ = "Direct play unavailable: " + etherGrantReasonCode_;
        if (detailScreen_) detailScreen_->setStatus(etherGrantStatus_);
        return false;
    }
    const std::string scopeKey = catalogue_->scope().key();
    const auto memIt = etherPins_.find(scopeKey + "|" + itemId);
    const media::DirectPlayBinding* mem =
        memIt != etherPins_.end() && memIt->second.scopeKey == scopeKey &&
                memIt->second.pinned()
            ? &memIt->second
            : nullptr;
    const media::DirectPlayPin* durable = lookupPin(scopeKey, itemId);
    // A title can have several cuts in Continue Watching. Resolve the one
    // selected on screen before considering any title-wide recent choice.
    // Never read a stale detailItemId_ when launching directly from Home.
    const auto selector =
        route_ == "detail" ? etherSelectorForItem(detailItemId_) : std::nullopt;
    const auto* exact = selector && selector->itemId == itemId && selector->scopeKey == scopeKey
                            ? findPinForSelector(*selector) : nullptr;
    if (intent == media::PlayIntent::ResumeExact && selector && !exact) {
        if (detailScreen_) detailScreen_->setStatus("Pinned version unavailable");
        return false;
    }
    const bool useExact = exact && intent == media::PlayIntent::ResumeExact;
    // Exact Retry/Resume uses the pinned selector for the exact same edition
    // row (or the pinned Auto selection when retrying an Auto attempt). An
    // explicit row that does not match the pin is a fresh explicit choice.
    const bool emptyRetry =
        fileId.empty() &&
        ((mem != nullptr && (mem->selection == "auto" || mem->fileId.empty())) ||
         (durable != nullptr && durable->pinned() &&
          (durable->selection == "auto" || durable->fileId.empty())));
    const bool memMatch = mem != nullptr && !fileId.empty() && mem->fileId == fileId;
    const bool durableMatch = !memMatch && durable != nullptr && durable->pinned() &&
                              !fileId.empty() && !durable->fileId.empty() &&
                              durable->fileId == fileId;
    if (!useExact && !emptyRetry && !memMatch && !durableMatch && !ether::isExplicitFileOffer(fileId)) {
        etherGrantReasonCode_ = ether::isAutoPlaceholderFileId(fileId)
                                    ? "ether_auto_placeholder_rejected"
                                    : "ether_explicit_offer_required";
        etherGrantStatus_ = "Direct play unavailable: " + etherGrantReasonCode_;
        if (detailScreen_) detailScreen_->setStatus(etherGrantStatus_);
        return false;
    }
    invalidatePlayIntent();
    PendingEtherGrant pending;
    pending.itemId = itemId;
    pending.fileId = fileId;
    pending.versionRowId = versionRowId;
    pending.generation = playIntentGeneration_;
    pending.intent = intent;
    pending.checkpointNs = checkpointNs;
    pending.title = etherDisplayTitleForItem(itemId);
    for (std::size_t i = 0; i < detailVersions_.size() && i < detailEtherFileIds_.size(); ++i) {
        if (!fileId.empty() && detailEtherFileIds_[i] == fileId) {
            pending.versionLabel = detailVersions_[i].row.label;
            break;
        }
    }
    if (versionRowId == "ether:auto") pending.versionLabel = "Auto";
    uint64_t requestId = 0;
    if (useExact) {
        pending.selection = exact->selection;
        pending.exactPinned = true;
        pending.fileId = exact->fileId;
        pending.oldGrantGeneration = 1;
        requestId = catalogue_->requestDirectPlayExactPinned(
            itemId, exact->editionId, exact->representationId, exact->byteLength,
            exact->strongEtag);
    } else if (emptyRetry || memMatch || durableMatch) {
        // Exact Retry/Resume: pinned selector, never file_id, fresh authorization.
        pending.selection = "explicit";
        pending.exactPinned = true;
        if (emptyRetry && mem != nullptr && (mem->selection == "auto" || mem->fileId.empty())) {
            pending.selection = mem->selection;
            pending.fileId = mem->fileId;
            pending.oldGrantGeneration = mem->grantGeneration;
            requestId = catalogue_->requestDirectPlayExactPinned(
                itemId, mem->editionId, mem->representationId, mem->byteLength,
                mem->strongEtag);
        } else if (emptyRetry && durable != nullptr) {
            pending.selection = durable->selection;
            pending.fileId = durable->fileId;
            pending.oldGrantGeneration = 1;
            requestId = catalogue_->requestDirectPlayExactPinned(
                itemId, durable->editionId, durable->representationId, durable->byteLength,
                durable->strongEtag);
        } else if (memMatch) {
            pending.oldGrantGeneration = mem->grantGeneration;
            requestId = catalogue_->requestDirectPlayExactPinned(
                itemId, mem->editionId, mem->representationId, mem->byteLength,
                mem->strongEtag);
        } else {
            pending.oldGrantGeneration = 1;
            requestId = catalogue_->requestDirectPlayExactPinned(
                itemId, durable->editionId, durable->representationId, durable->byteLength,
                durable->strongEtag);
        }
    } else {
        pending.selection = "explicit";
        requestId = catalogue_->requestDirectPlayExplicit(itemId, fileId);
    }
    if (requestId == 0) {
        etherGrantReasonCode_ = "ether_direct_play_request_refused";
        etherGrantStatus_ = "Direct play unavailable: " + etherGrantReasonCode_;
        if (detailScreen_) detailScreen_->setStatus(etherGrantStatus_);
        return false;
    }
    pending.requestId = requestId;
    pendingEtherGrant_ = std::move(pending);
    etherGrantReasonCode_ = "pending";
    etherGrantStatus_ = "Resolving Ether direct play\xe2\x80\xa6";
    if (detailScreen_) detailScreen_->setStatus(etherGrantStatus_);
    return true;
}

bool ShellRuntime::requestEtherAutoGrant(const std::string& itemId,
                                         const std::string& versionRowId,
                                         media::PlayIntent intent,
                                         std::optional<std::int64_t> checkpointNs) {
    if (!catalogue_ || !catalogue_->directPlaySupported()) {
        etherGrantReasonCode_ = ether::kCataloguePlayReasonCode;
        etherGrantStatus_ = "Direct play unavailable: " + etherGrantReasonCode_;
        if (detailScreen_) detailScreen_->setStatus(etherGrantStatus_);
        return false;
    }
    const std::string scopeKey = catalogue_->scope().key();
    const media::DirectPlayPin* durable = lookupPin(scopeKey, itemId);
    const auto memIt = etherPins_.find(scopeKey + "|" + itemId);
    const media::DirectPlayBinding* mem =
        memIt != etherPins_.end() && memIt->second.scopeKey == scopeKey &&
                memIt->second.pinned()
            ? &memIt->second
            : nullptr;
    // An existing Auto pin is an exact Retry/Resume, not a fresh Auto rerun
    // that could rank a different release.
    const bool autoPinned =
        (mem != nullptr && (mem->selection == "auto" || mem->fileId.empty())) ||
        (durable != nullptr && durable->pinned() &&
         (durable->selection == "auto" || durable->fileId.empty()));
    if (autoPinned)
        return requestEtherGrant(itemId, {}, versionRowId, intent, checkpointNs);
    if (intent == media::PlayIntent::ResumeExact) {
        const std::string pinnedFile =
            (mem != nullptr && !mem->fileId.empty())
                ? mem->fileId
                : (durable != nullptr && durable->pinned() ? durable->fileId : std::string());
        if (!pinnedFile.empty())
            return requestEtherGrant(itemId, pinnedFile,
                                     "ether:" + itemId + ":" + pinnedFile, intent,
                                     checkpointNs);
        // No pin exists on this TV yet (e.g. started on another device):
        // proceed directly with a fresh Auto grant rather than bouncing to Detail.
    }
    invalidatePlayIntent();
    PendingEtherGrant pending;
    pending.itemId = itemId;
    pending.selection = "auto";
    pending.versionRowId = versionRowId;
    pending.versionLabel = "Auto";
    pending.generation = playIntentGeneration_;
    pending.intent = intent;
    pending.checkpointNs = checkpointNs;
    pending.title = etherDisplayTitleForItem(itemId);
    const uint64_t requestId = catalogue_->requestDirectPlayAuto(itemId);
    if (requestId == 0) {
        etherGrantReasonCode_ = "ether_direct_play_request_refused";
        etherGrantStatus_ = "Direct play unavailable: " + etherGrantReasonCode_;
        if (detailScreen_) detailScreen_->setStatus(etherGrantStatus_);
        return false;
    }
    pending.requestId = requestId;
    pendingEtherGrant_ = std::move(pending);
    etherGrantReasonCode_ = "pending";
    etherGrantStatus_ = "Resolving Ether direct play\xe2\x80\xa6";
    if (detailScreen_) detailScreen_->setStatus(etherGrantStatus_);
    return true;
}

void ShellRuntime::handleEtherGrantResult(const ether::CatalogueResult& result, ui::FrameTime now,
                                          bool& changed) {
    if (!catalogue_) return;
    // Background 85% next-episode pre-warm grant: cache the validated binding
    // silently without touching active playback or pendingEtherGrant_.
    if (nextPrewarmRequestId_ != 0 && result.requestId == nextPrewarmRequestId_) {
        const std::string prewarmItemId = nextPrewarmItemId_;
        nextPrewarmRequestId_ = 0;
        if (result.directPlayOk && result.directPlayGrant && nextEpisode_ &&
            nextEpisode_->contentId == prewarmItemId) {
            media::DirectPlayBinding binding;
            if (ether::directPlayBindingFromGrant(*result.directPlayGrant, catalogue_->scope().key(),
                                                  {}, result.directPlayGrantGeneration, binding)) {
                if (result.directPlayDeadline.valid) {
                    binding.grantRemainingNs = result.directPlayDeadline.remaining.count();
                    binding.grantDeadlineSteadyNs =
                        std::chrono::duration_cast<std::chrono::nanoseconds>(
                            result.directPlayDeadline.at.time_since_epoch())
                            .count();
                }
                binding.selection = "auto";
                std::string label;
                if (!nextEpisode_->seriesTitle.empty()) label = nextEpisode_->seriesTitle;
                if (nextEpisode_->seasonNumber > 0 && nextEpisode_->episodeNumber > 0) {
                    if (!label.empty()) label += " \xE2\x80\x94 ";
                    label += "S" + std::to_string(nextEpisode_->seasonNumber) + " E" +
                             std::to_string(nextEpisode_->episodeNumber);
                    if (!nextEpisode_->title.empty()) label += " \xC2\xB7 " + nextEpisode_->title;
                } else if (!nextEpisode_->title.empty()) {
                    if (!label.empty()) label += " \xE2\x80\x94 ";
                    label += nextEpisode_->title;
                }
                binding.displayTitle = label.empty() ? nextEpisode_->contentId : label;
                binding.versionLabel = "Auto";
                prewarmedNextBinding_ = std::move(binding);
                prewarmedNextItemId_ = prewarmItemId;
            }
        }
        return;
    }
    // Live renewal answers are keyed by the renewal request id and never touch
    // the Detail pending-open state.
    if (const auto pendingRenewalIt = pendingEtherRenewals_.find(result.requestId);
        pendingRenewalIt != pendingEtherRenewals_.end()) {
        const PendingEtherRenewal pending = pendingRenewalIt->second;
        pendingEtherRenewals_.erase(pendingRenewalIt);
        changed = true;
        if (result.directPlayOk && result.directPlayGrant) {
            media::DirectPlayBinding binding;
            if (!ether::directPlayBindingFromGrant(*result.directPlayGrant, pending.base.scopeKey,
                                                   pending.base.fileId,
                                                   result.directPlayGrantGeneration, binding)) {
                if (etherRenewalResultSink_) {
                    etherRenewalResultSink_(pending.attempt, pending.oldGeneration, nullptr,
                                            "INVALID_RENEWAL",
                                            "renewal answer failed binding validation");
                }
                return;
            }
            if (result.directPlayDeadline.valid) {
                binding.grantRemainingNs = result.directPlayDeadline.remaining.count();
                binding.grantDeadlineSteadyNs =
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        result.directPlayDeadline.at.time_since_epoch())
                        .count();
            }
            etherPins_[pending.base.scopeKey + "|" + pending.base.itemId] = binding;
            publishDirectPlayPin(binding, pending.title, pending.versionLabel);
            if (etherRenewalResultSink_) {
                etherRenewalResultSink_(pending.attempt, pending.oldGeneration, &binding, {},
                                        {});
            }
        } else {
            const std::string reason = result.directPlayReasonCode.empty()
                                           ? std::string("DIRECT_PLAY_UNAVAILABLE")
                                           : result.directPlayReasonCode;
            if (detailScreen_) detailScreen_->setStatus("Direct play unavailable: " + reason);
            if (etherRenewalResultSink_) {
                etherRenewalResultSink_(pending.attempt, pending.oldGeneration, nullptr, reason,
                                        result.directPlayDetail);
            }
        }
        (void)now;
        return;
    }
    if (!pendingEtherGrant_ || result.requestId != pendingEtherGrant_->requestId) return;
    const PendingEtherGrant pending = *pendingEtherGrant_;
    pendingEtherGrant_.reset();
    if (pending.generation != playIntentGeneration_) {
        // A superseded intent's late grant must not stage an open or publish a
        // pin derived only from the abandoned resolution.
        changed = true;
        return;
    }
    changed = true;
    if (result.directPlayOk && result.directPlayGrant) {
        media::DirectPlayBinding binding;
        if (!ether::directPlayBindingFromGrant(*result.directPlayGrant, catalogue_->scope().key(),
                                               pending.fileId, result.directPlayGrantGeneration,
                                               binding)) {
            etherGrantReasonCode_ = "DIRECT_PLAY_UNAVAILABLE";
            etherGrantStatus_ = "Direct play unavailable: " + etherGrantReasonCode_;
            if (detailScreen_) detailScreen_->setStatus(etherGrantStatus_);
            return;
        }
        if (result.directPlayDeadline.valid) {
            binding.grantRemainingNs = result.directPlayDeadline.remaining.count();
            binding.grantDeadlineSteadyNs =
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    result.directPlayDeadline.at.time_since_epoch())
                    .count();
        }
        if (pending.exactPinned && pending.selection == "auto") binding.selection = "auto";
        binding.displayTitle = pending.title;
        binding.versionLabel = pending.versionLabel;
        media::MediaSource source;
        source.uri = binding.mediaUrl;
        source.type = media::SourceType::Http;
        source.available = true;
        source.versionId = binding.displayLabel();
        source.sourceId = binding.identityKey();
        source.directPlay = binding;
        stagePendingPlay(source, pending.intent, pending.checkpointNs);
        etherPins_[catalogue_->scope().key() + "|" + pending.itemId] = binding;
        publishDirectPlayPin(binding, pending.title, pending.versionLabel);
        etherGrantStatus_.clear();
        homeStatus_.clear();
        etherGrantReasonCode_ = "ready";
        etherDirectResumeFromHome_ = false;
        SILO_EVENT(EventCode::UiOpenPending,
                   {.routeBefore = routeIdOf(route_),
                    .a = static_cast<std::int64_t>(SourceCategory::Ether)});
    } else {
        etherGrantReasonCode_ = result.directPlayReasonCode.empty()
                                    ? std::string("DIRECT_PLAY_UNAVAILABLE")
                                    : result.directPlayReasonCode;
        // If a Continue Watching pin (Auto or Home direct-resume) expired or
        // rotated on the server (EDITION_UNAVAILABLE / OFFER_EXPIRED /
        // OFFER_NOT_FOUND / EDITION_CHANGED), retry once with a fresh Auto
        // grant preserving the resume timestamp. Explicit Detail choices stay
        // strictly pinned.
        const bool staleAutoPin =
            pending.exactPinned && (pending.selection == "auto" || etherDirectResumeFromHome_) &&
            (etherGrantReasonCode_ == "EDITION_UNAVAILABLE" ||
             etherGrantReasonCode_ == "OFFER_EXPIRED" ||
             etherGrantReasonCode_ == "OFFER_NOT_FOUND" ||
             etherGrantReasonCode_ == "EDITION_CHANGED");
        if (staleAutoPin && catalogue_) {
            const uint64_t freshId = catalogue_->requestDirectPlayAuto(pending.itemId);
            if (freshId != 0) {
                PendingEtherGrant retry = pending;
                retry.requestId = freshId;
                retry.exactPinned = false;
                retry.fileId.clear();
                retry.oldGrantGeneration = 0;
                if (retry.intent == media::PlayIntent::ResumeExact && retry.checkpointNs &&
                    *retry.checkpointNs > 0) {
                    retry.intent = media::PlayIntent::StartAtChapter;
                }
                pendingEtherGrant_ = std::move(retry);
                etherGrantStatus_ = "Refreshing stream\xE2\x80\xA6";
                if (detailScreen_) detailScreen_->setStatus(etherGrantStatus_);
                return;
            }
        }
        etherGrantStatus_ = "Direct play unavailable: " + etherGrantReasonCode_;
        if (etherDirectResumeFromHome_) {
            etherDirectResumeFromHome_ = false;
            homeStatus_.clear();
            openDetail(pending.itemId, now);
            if (detailScreen_) detailScreen_->setStatus(etherGrantStatus_);
        } else if (detailScreen_) {
            detailScreen_->setStatus(etherGrantStatus_);
        }
    }
    (void)now;
}

bool ShellRuntime::retryEtherDirectPlay(const std::string& itemId, const std::string& fileId) {
    if (!catalogue_) return false;
    return requestEtherGrant(itemId, fileId, {}, media::PlayIntent::RetryExact, std::nullopt);
}

bool ShellRuntime::retryEtherDirectPlayBinding(const media::DirectPlayBinding& prior,
                                               std::int64_t verifiedPositionNs) {
    if (!catalogue_ || !prior.pinned()) return false;
    if (catalogue_->scope().key() != prior.scopeKey) {
        etherGrantReasonCode_ = "PROFILE_CHANGED";
        etherGrantStatus_ = "Direct play unavailable: " + etherGrantReasonCode_;
        if (detailScreen_) detailScreen_->setStatus(etherGrantStatus_);
        return false;
    }
    return requestEtherExactBinding(prior, verifiedPositionNs);
}

bool ShellRuntime::requestEtherExactBinding(const media::DirectPlayBinding& prior,
                                            std::int64_t verifiedPositionNs) {
    if (!catalogue_ || !catalogue_->directPlaySupported()) {
        etherGrantReasonCode_ = ether::kCataloguePlayReasonCode;
        etherGrantStatus_ = "Direct play unavailable: " + etherGrantReasonCode_;
        if (detailScreen_) detailScreen_->setStatus(etherGrantStatus_);
        return false;
    }
    if (catalogue_->scope().key() != prior.scopeKey) {
        etherGrantReasonCode_ = "PROFILE_CHANGED";
        etherGrantStatus_ = "Direct play unavailable: " + etherGrantReasonCode_;
        if (detailScreen_) detailScreen_->setStatus(etherGrantStatus_);
        return false;
    }
    invalidatePlayIntent();
    PendingEtherGrant pending;
    pending.itemId = prior.itemId;
    pending.fileId = prior.fileId;
    pending.selection = prior.selection;
    pending.exactPinned = true;
    pending.title = prior.displayTitle;
    pending.versionLabel = prior.versionLabel;
    if (pending.title.empty()) {
        if (const auto detail = catalogue_->cachedDetailShared(prior.itemId))
            pending.title = detail->title;
    }
    if (pending.versionLabel.empty()) {
        for (std::size_t i = 0; i < detailVersions_.size() && i < detailEtherFileIds_.size(); ++i) {
            if (!prior.fileId.empty() && detailEtherFileIds_[i] == prior.fileId) {
                pending.versionLabel = detailVersions_[i].row.label;
                break;
            }
        }
    }
    pending.oldGrantGeneration = prior.grantGeneration > 0 ? prior.grantGeneration : 1;
    const uint64_t requestId = catalogue_->requestDirectPlayExactPinned(
        prior.itemId, prior.editionId, prior.representationId, prior.byteLength, prior.strongEtag);
    if (requestId == 0) {
        etherGrantReasonCode_ = "ether_direct_play_request_refused";
        etherGrantStatus_ = "Direct play unavailable: " + etherGrantReasonCode_;
        if (detailScreen_) detailScreen_->setStatus(etherGrantStatus_);
        return false;
    }
    pending.requestId = requestId;
    pending.generation = playIntentGeneration_;
    pending.intent = media::PlayIntent::RetryExact;
    pending.checkpointNs = verifiedPositionNs;
    pendingEtherGrant_ = std::move(pending);
    etherGrantReasonCode_ = "pending";
    etherGrantStatus_ = "Resolving Ether direct play\xe2\x80\xa6";
    if (detailScreen_) detailScreen_->setStatus(etherGrantStatus_);
    return true;
}

bool ShellRuntime::requestEtherGrantRenewal(const media::DirectPlayBinding& binding,
                                            std::uint64_t attempt,
                                            std::uint64_t oldGeneration) {
    if (!catalogue_ || !catalogue_->directPlaySupported() || !binding.pinned() ||
        binding.grantId.empty() || binding.renewalHandle.empty()) {
        return false;
    }
    if (catalogue_->scope().key() != binding.scopeKey) return false;
    // The caller may hold an older captured binding after a prior rotation:
    // renew the active generation's grant id/handle when it matches.
    media::DirectPlayBinding current = binding;
    const auto pinIt = etherPins_.find(binding.scopeKey + "|" + binding.itemId);
    if (pinIt != etherPins_.end() && pinIt->second.pinned() &&
        pinIt->second.scopeKey == binding.scopeKey &&
        pinIt->second.editionId == binding.editionId &&
        pinIt->second.representationId == binding.representationId &&
        pinIt->second.grantGeneration == oldGeneration) {
        current = pinIt->second;
    }
    ether::DirectPlayGrant grant;
    grant.revision = 1;
    grant.grantId = current.grantId;
    grant.kind = "direct_original";
    grant.selection = current.selection;
    grant.itemId = current.itemId;
    grant.editionId = current.editionId;
    grant.representationId = current.representationId;
    grant.byteLength = current.byteLength;
    grant.strongEtag = current.strongEtag;
    grant.contentEncoding = current.contentEncoding;
    grant.mediaUrl = current.mediaUrl;
    grant.expiresAt = current.expiresAt;
    grant.serverTime = current.serverTime;
    grant.renewalHandle = current.renewalHandle;
    const std::uint64_t requestId =
        catalogue_->requestDirectPlayRenew(attempt, oldGeneration, grant);
    if (requestId == 0) return false;
    PendingEtherRenewal pending;
    pending.requestId = requestId;
    pending.attempt = attempt;
    pending.oldGeneration = oldGeneration;
    pending.base = current;
    if (const auto detail = catalogue_->cachedDetailShared(current.itemId)) {
        pending.title = detail->title;
    }
    for (std::size_t i = 0; i < detailVersions_.size() && i < detailEtherFileIds_.size(); ++i) {
        if (!current.fileId.empty() && detailEtherFileIds_[i] == current.fileId) {
            pending.versionLabel = detailVersions_[i].row.label;
            break;
        }
    }
    if (pending.versionLabel.empty() && current.selection == "auto")
        pending.versionLabel = "Auto";
    pendingEtherRenewals_[requestId] = std::move(pending);
    return true;
}

bool ShellRuntime::playVersion(const std::string& versionId, media::PlayIntent intent,
                               std::optional<std::int64_t> checkpointNs) {
    // A new explicit selection supersedes any staged/unresolved previous play.
    const std::string itemId = detailItemId_.rfind("ether-direct|", 0) == 0
                                   ? (etherSelectorForItem(detailItemId_)
                                          ? etherSelectorForItem(detailItemId_)->itemId
                                          : detailItemId_)
                                   : detailItemId_;
    for (std::size_t i = 0; i < detailVersions_.size(); ++i) {
        if (detailVersions_[i].row.id != versionId) continue;
        if (!detailVersions_[i].row.available) return false;
        if (versionId == "ether:auto") {
            return requestEtherAutoGrant(itemId, versionId, intent, checkpointNs);
        }
        if (versionId == "ether:live-versions") {
            if (catalogue_ && catalogue_->requestLiveVersions(itemId) != 0) {
                etherLiveVersionsLoadingId_ = itemId;
                if (detailScreen_)
                    detailScreen_->setStatus("Searching live releases\xE2\x80\xA6");
                refreshDetail(std::chrono::steady_clock::now());
                return true;
            }
            return false;
        }
        if (versionId.rfind("ether-season:", 0) == 0) {
            const std::size_t lastColon = versionId.rfind(':');
            if (lastColon == std::string::npos) return false;
            const int seasonNum = std::atoi(versionId.substr(lastColon + 1).c_str());
            etherSeriesSeason_ = seasonNum;
            etherSeriesSeasonTitle_ =
                seasonNum == 0 ? std::string("Specials") : ("Season " + std::to_string(seasonNum));
            etherEpisodesRequestedKey_ = {{}, -1};
            refreshDetail(std::chrono::steady_clock::now());
            return true;
        }
        if (versionId.rfind("ether-episode:", 0) == 0) {
            const std::string epId = versionId.substr(std::strlen("ether-episode:"));
            if (epId.empty()) return false;
            // Pressing Play/Resume/Start Over on the Series Show Page or an
            // episode card starts playback immediately (just like Apple TV+);
            // Versions is accessed via the Versions button or Long-Press.
            media::PlayIntent playIntent = intent;
            std::optional<std::int64_t> playCheckpoint = checkpointNs;
            if (playIntent != media::PlayIntent::StartOver && !playCheckpoint.has_value()) {
                const std::string scope = etherProfileScope();
                if (library_) {
                    for (const media::LibraryEntry& entry : library_->entries()) {
                        if (entry.watched || entry.positionNs < 10'000'000'000LL) continue;
                        const auto sel = etherSelectorForItem(entry.id);
                        if (!sel || sel->scopeKey != scope || sel->itemId != epId) continue;
                        playCheckpoint = entry.positionNs;
                        break;
                    }
                }
                if (!playCheckpoint.has_value()) {
                    if (const auto it = etherEpisodeMeta_.find(epId);
                        it != etherEpisodeMeta_.end() && !it->second.played &&
                        it->second.inProgress && it->second.positionSeconds >= 10.0) {
                        playCheckpoint = static_cast<std::int64_t>(
                            std::llround(it->second.positionSeconds * 1e9));
                    }
                }
                if (!playCheckpoint.has_value() && catalogue_) {
                    if (const auto home = catalogue_->cachedHomeShared()) {
                        for (const auto& sec : home->sections) {
                            for (const auto& card : sec.items) {
                                if ((card.contentId == epId || card.playContentId == epId) &&
                                    !card.played && card.positionSeconds >= 10.0) {
                                    playCheckpoint = static_cast<std::int64_t>(
                                        std::llround(card.positionSeconds * 1e9));
                                    break;
                                }
                            }
                            if (playCheckpoint.has_value()) break;
                        }
                    }
                }
                if (playCheckpoint && *playCheckpoint > 0) {
                    playIntent = media::PlayIntent::ResumeExact;
                }
            }
            etherDirectResumeFromHome_ = true;
            return requestEtherAutoGrant(epId, "ether:auto", playIntent, playCheckpoint);
        }
        if (i < detailEtherFileIds_.size() && !detailEtherFileIds_[i].empty()) {
            // Ether catalogue row: resolve a grant off-frame; the ordinary
            // PlayerSession open only happens after a verified grant arrives.
            return requestEtherGrant(itemId, detailEtherFileIds_[i], versionId, intent,
                                     checkpointNs);
        }
        if (i >= detailSources_.size()) return false;
        if (sourceStableId(detailSources_[i]) != versionId) return false;
        invalidatePlayIntent();
        stagePendingPlay(detailSources_[i], intent, checkpointNs);
        SILO_EVENT(EventCode::UiOpenPending,
                   {.routeBefore = routeIdOf(route_),
                    .a = static_cast<std::int64_t>(sourceCategoryOf(detailSources_[i].type))});
        return true;
    }
    return false;
}

void ShellRuntime::setSourceStore(media::StateWorker* store) {
    sourceStore_ = store;
    if (!store) return;
    // The store owns the list from the moment it is bound: adopt what it holds
    // instead of the copy this runtime read for its first paint.
    const std::shared_ptr<const media::SourcesModel> committed = store->sourcesSnapshot();
    if (!committed) return;
    sourcesModel_ = *committed;
    const ui::FrameTime now = std::chrono::steady_clock::now();
    sourcesScreen_->refresh(now);
    refreshHome(now);
    refreshSearch();
    publishPresentedInteraction(true);
}

void ShellRuntime::admitSource(CommandOp op, std::string uri, PendingSource pending) {
    const ui::FrameTime now = std::chrono::steady_clock::now();
    const std::uint64_t commandId = pending.commandId;
    if (sourceStore_ == nullptr) {
        // No store bound: nothing can be written, so the change applies in
        // memory and every answer says session-only. This is the only path that
        // mutates the model here, and it touches no filesystem.
        media::SourcesModel next = sourcesModel_;
        std::string error;
        bool ok = false;
        if (op == CommandOp::AddSource) {
            ok = next.add(uri, error);
            if (ok && pending.focusSourceId.empty()) pending.focusSourceId = sourceIdForUri(uri);
        } else {
            ok = next.removeById(uri);
            if (!ok) {
                // Callers pass the stable source id; accept an exact saved URI
                // only as a compatibility fallback, never an index.
                if (const media::MediaSource* target =
                        findSourceByKey(next.sources(), uri)) {
                    ok = next.removeById(sourceStableId(*target));
                }
            }
            if (!ok && error.empty()) error = "source is not registered";
        }
        if (!ok) {
            if (error.empty()) error = "source is not registered";
            if (pending.fromAddForm && activeAddCommandId_ == commandId && addScreen_) {
                activeAddCommandId_ = 0;
                addScreen_->setStatus("Could not add source: " + error);
            }
            sourcesScreen_->setStatus(error);
            lastSourceOutcome_ = SourceOutcome::Rejected;
            lastSourceError_ = error;
            reportedSourceOutcome_ = true;
            homeStatus_ = error;
            refreshHome(now);
            SILO_EVENT(EventCode::StateSourcesRejected, {.level = Level::Warn});
            finishCommand(commandId, CommandResult::State::Rejected, error, routeGeneration_);
            return;
        }
        adoptSourceCommit(media::SourceCommit{0, SourceOutcome::SessionOnly, kSessionOnlyReason,
                                             std::make_shared<const media::SourcesModel>(next)},
                          pending, now);
        return;
    }
    // The worker performs the write; this thread only records which command the
    // answer belongs to and the stable target it acts on.
    const std::uint64_t requestId =
        op == CommandOp::AddSource ? sourceStore_->addSource(std::move(uri))
                                   : sourceStore_->removeSource(std::move(uri));
    pendingSources_[requestId] = pending;
    if (pending.fromAddForm && activeAddCommandId_ == commandId && addScreen_)
        addScreen_->setStatus("Adding source\xe2\x80\xa6");
    markAwaitingStore(commandId);
}

void ShellRuntime::markAwaitingStore(std::uint64_t commandId) {
    std::lock_guard<std::mutex> lock(commandMutex_);
    awaitingStore_.push_back(commandId);
}

void ShellRuntime::clearAwaitingStore(std::uint64_t commandId) {
    std::lock_guard<std::mutex> lock(commandMutex_);
    awaitingStore_.erase(std::remove(awaitingStore_.begin(), awaitingStore_.end(), commandId),
                         awaitingStore_.end());
}

void ShellRuntime::admitReload(std::uint64_t commandId, std::string targetSourceId) {
    const ui::FrameTime now = std::chrono::steady_clock::now();
    if (sourceStore_ == nullptr) {
        const std::string reason = "session only: no stored sources to re-probe";
        sourcesScreen_->setStatus(reason);
        finishCommand(commandId, CommandResult::State::Rejected, reason, routeGeneration_);
        return;
    }
    PendingSource pending;
    pending.commandId = commandId;
    pending.after = PendingSource::After::SettleRecovery;
    pending.targetSourceId = std::move(targetSourceId);
    pendingSources_[sourceStore_->load()] = std::move(pending);
    markAwaitingStore(commandId);
    (void)now;
}

void ShellRuntime::adoptSourceCommits(ui::FrameTime now) {
    if (sourceStore_ == nullptr) return;
    while (std::optional<media::SourceCommit> commit = sourceStore_->takeSourceCommit()) {
        const auto it = pendingSources_.find(commit->requestId);
        if (it == pendingSources_.end()) continue; // another owner's request
        const PendingSource pending = it->second;
        pendingSources_.erase(it);
        clearAwaitingStore(pending.commandId);
        adoptSourceCommit(*commit, pending, now);
    }
}

void ShellRuntime::adoptSourceCommit(const media::SourceCommit& commit,
                                     const PendingSource& pending, ui::FrameTime now) {
    lastSourceOutcome_ = commit.outcome;
    lastSourceError_ = commit.error;
    reportedSourceOutcome_ = true;
    bool sourcesTopologyChanged = false;
    if (commit.sources) {
        // The visible list is the store's state, never a locally guessed one:
        // an uncertain commit carries the state the store was re-read to hold.
        const std::uint64_t beforeSignature = sourcesInteractionSignature_;
        sourcesModel_ = *commit.sources;
        std::uint64_t signature = 1469598103934665603ULL;
        for (const media::MediaSource& source : sourcesModel_.sources()) {
            const std::string stable =
                source.sourceId.empty() ? source.uri : source.sourceId;
            signature = mixHash(signature, hashText(stable));
            signature = mixHash(signature, source.available ? 1 : 0);
        }
        sourcesInteractionSignature_ = signature;
        const bool topologyChanged = beforeSignature != signature;
        sourcesScreen_->refresh(now);
        refreshSearch();
        invalidateChrome();
        if (route_ == "detail" && detailScreen_) refreshDetail(now);
        sourcesTopologyChanged = topologyChanged;
    }
    const std::int64_t count = static_cast<std::int64_t>(sourcesModel_.sources().size());
    std::string outcomeStatus;
    bool addFormSucceeded = false;
    switch (commit.outcome) {
        case SourceOutcome::Applied:
            outcomeStatus.clear();
            addFormSucceeded = true;
            SILO_EVENT(EventCode::StateSourcesApplied, {.a = count});
            break;
        case SourceOutcome::SessionOnly:
            outcomeStatus = kSessionOnlyStatus;
            addFormSucceeded = true;
            SILO_EVENT(EventCode::StateSourcesSessionOnly, {.a = count});
            break;
        case SourceOutcome::DurabilityUncertain:
            // The change may already be on disk, so the list keeps it and the
            // store refuses the next mutation until it is reconciled.
            outcomeStatus = commit.error;
            SILO_EVENT(EventCode::StateSourcesRejected, {.level = Level::Warn});
            break;
        case SourceOutcome::Rejected:
            outcomeStatus = commit.error;
            SILO_EVENT(EventCode::StateSourcesRejected, {.level = Level::Warn});
            break;
    }
    sourcesScreen_->setStatus(outcomeStatus);
    homeStatus_ = outcomeStatus;
    if (route_ == "detail" && detailScreen_ && !outcomeStatus.empty())
        detailScreen_->setStatus(outcomeStatus);
    if (commit.sources) {
        // Rebuild Home after the status is known so an invoker on Home shows it.
        refreshHome(now);
        if (pending.focusSourceId.empty() == false &&
            (commit.outcome == SourceOutcome::Applied ||
             commit.outcome == SourceOutcome::SessionOnly)) {
            const auto& sources = sourcesModel_.sources();
            for (std::size_t i = 0; i < sources.size(); ++i) {
                if (sourceStableId(sources[i]) != pending.focusSourceId) continue;
                sourcesScreen_->focusRow(static_cast<int>(i), now);
                break;
            }
        }
    }

    // An add submitted from the form keeps the form and its typed draft until
    // the durable result lands; a refusal leaves both on screen to retry.
    if (pending.fromAddForm && activeAddCommandId_ == pending.commandId && addScreen_) {
        if (addFormSucceeded) {
            activeAddCommandId_ = 0;
            const std::string returnRoute =
                pending.addReturnRoute.empty() ? addReturnRoute_ : pending.addReturnRoute;
            addScreen_.reset();
            enterRoute(returnRoute);
            topBarFocused_ = false;
            invalidateChrome();
            if (!pending.focusSourceId.empty()) {
                const auto& sources = sourcesModel_.sources();
                for (std::size_t i = 0; i < sources.size(); ++i) {
                    if (sourceStableId(sources[i]) != pending.focusSourceId) continue;
                    sourcesScreen_->focusRow(static_cast<int>(i), now);
                    break;
                }
            }
        } else {
            activeAddCommandId_ = 0;
            const std::string reason =
                commit.error.empty() ? std::string("source was refused") : commit.error;
            addScreen_->setStatus("Could not add source: " + reason);
        }
    }

    if (pending.after == PendingSource::After::SettleRemoval) {
        const media::MediaSource* target =
            findSourceById(sourcesModel_.sources(), pending.targetSourceId);
        if (target == nullptr) sourcesScreen_->closeRecovery(now);
    } else if (pending.after == PendingSource::After::SettleRecovery &&
               commit.outcome != SourceOutcome::Rejected) {
        settleRecovery(pending.targetSourceId, now);
    }

    CommandResult::State finishState = CommandResult::State::Applied;
    switch (commit.outcome) {
        case SourceOutcome::Applied: finishState = CommandResult::State::Applied; break;
        case SourceOutcome::SessionOnly: finishState = CommandResult::State::SessionOnly; break;
        case SourceOutcome::DurabilityUncertain:
            finishState = CommandResult::State::DurabilityUncertain;
            break;
        case SourceOutcome::Rejected: finishState = CommandResult::State::Rejected; break;
    }
    publishPresentedInteraction(sourcesTopologyChanged);
    finishCommand(pending.commandId, finishState, commit.error, routeGeneration_);
}

void ShellRuntime::settleRecovery(const std::string& targetSourceId, ui::FrameTime now) {
    const media::MediaSource* target =
        findSourceById(sourcesModel_.sources(), targetSourceId);
    if (target == nullptr) {
        sourcesScreen_->closeRecovery(now);
        sourcesScreen_->setStatus("Source is no longer saved");
        homeStatus_ = sourcesScreen_->status();
        if (route_ == "home") refreshHome(now);
        return;
    }
    if (target->available) {
        sourcesScreen_->closeRecovery(now);
        sourcesScreen_->setStatus("");
        homeStatus_.clear();
        if (route_ == "home") refreshHome(now);
        return;
    }
    sourcesScreen_->setStatus("Still unavailable: retry again or remove it");
    homeStatus_ = sourcesScreen_->status();
    if (route_ == "home") refreshHome(now);
}

void ShellRuntime::setSourceStatus(const std::string& text) {
    if (route_ == "search" && searchScreen_) searchScreen_->setStatus(text);
    sourcesScreen_->setStatus(text);
    if (detailScreen_) detailScreen_->setStatus(text);
    invalidateChrome();
}

const std::string& ShellRuntime::sourceStatus() const { return sourcesScreen_->status(); }

// The focus pose of the route that owns the screen. The add screen paints its
// own focus visuals (its TextEntry already marks the caret), so it has none.
ui::PoseSource ShellRuntime::poseFor(ui::FrameTime now) const {
    if (exitConfirm_) {
        return [this, now](std::string_view id) { return exitConfirm_->pose(id, now); };
    }
    if (homeContextMenu_) {
        return [this, now](std::string_view id) { return homeContextMenu_->pose(id, now); };
    }
    if (detailVersionMenu_) {
        return [this, now](std::string_view id) { return detailVersionMenu_->pose(id, now); };
    }
    if (isRootRoute()) {
        return [this, now](std::string_view id) {
            if (id.rfind("topbar-", 0) == 0) {
                if (topBarFocused_ && id == topBarFocusId_ && !ui::theme::reducedMotion())
                    return ui::FocusPose{ui::theme::kFocusScale, 4.0f, 4.0f};
                return ui::FocusPose{};
            }
            if (topBarFocused_) return ui::FocusPose{};
            if (isShelfRootRoute()) return homeScreen_->pose(id, now);
            return sourcesScreen_->pose(id, now);
        };
    }
    if (route_ == "detail")
        return [this, now](std::string_view id) { return detailScreen_->pose(id, now); };
    if (route_ == "add-source") return [](std::string_view) { return ui::FocusPose{}; };
    if (route_ == "search" && searchScreen_)
        return [this, now](std::string_view id) { return searchScreen_->pose(id, now); };
    if (route_ == "ether-settings" && etherSettingsScreen_)
        return [this, now](std::string_view id) { return etherSettingsScreen_->pose(id, now); };
    return [this, now](std::string_view id) { return sourcesScreen_->pose(id, now); };
}

std::vector<ui::PaintRect> ShellRuntime::paint(ui::FrameTime now, ui::Rgb clear) const {
    return ui::buildScreenPaint(activeRoot(), activeFocusedId(), poseFor(now), clear);
}

std::optional<media::MediaSource> ShellRuntime::takePendingOpen() {
    std::optional<PendingPlay> pending = takePendingPlay();
    if (!pending) return std::nullopt;
    return pending->source;
}

std::optional<ShellRuntime::PendingPlay> ShellRuntime::takePendingPlay() {
    if (!pendingPlay_) return std::nullopt;
    if (pendingPlay_->generation != playIntentGeneration_) {
        pendingPlay_.reset();
        return std::nullopt;
    }
    std::optional<PendingPlay> out = std::move(pendingPlay_);
    pendingPlay_.reset();
    return out;
}

namespace {

void hashMix(std::uint64_t& h, std::uint64_t v) noexcept {
    h ^= v;
    h *= 1099511628211ULL;
}

void hashBytes(std::uint64_t& h, const void* data, std::size_t n) noexcept {
    const auto* p = static_cast<const unsigned char*>(data);
    for (std::size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
}

void hashStr(std::uint64_t& h, std::string_view s) noexcept {
    hashMix(h, s.size());
    hashBytes(h, s.data(), s.size());
}

void hashOptRgb(std::uint64_t& h, const std::optional<ui::Rgb>& c) noexcept {
    hashMix(h, c.has_value() ? 1ULL : 0ULL);
    if (c) {
        hashMix(h, (std::uint64_t(c->r) << 16) | (std::uint64_t(c->g) << 8) | c->b);
    }
}

void hashElementTree(std::uint64_t& h, const ui::Element& e, const ui::PoseSource& poseFor) noexcept {
    hashMix(h, static_cast<std::uint64_t>(e.type));
    hashMix(h, (e.visible ? 1ULL : 0ULL) | (e.focusable ? 2ULL : 0ULL) | (e.enabled ? 4ULL : 0ULL));
    hashStr(h, e.id);
    if (!e.visible) return;
    hashStr(h, e.text);
    hashStr(h, e.displayText);
    hashMix(h, std::uint64_t(std::uint32_t(e.rect.x)) | (std::uint64_t(std::uint32_t(e.rect.y)) << 32));
    hashMix(h, std::uint64_t(std::uint32_t(e.rect.w)) | (std::uint64_t(std::uint32_t(e.rect.h)) << 32));
    hashMix(h, std::uint64_t(std::uint32_t(e.clip.x)) | (std::uint64_t(std::uint32_t(e.clip.y)) << 32));
    hashMix(h, std::uint64_t(std::uint32_t(e.clip.w)) | (std::uint64_t(std::uint32_t(e.clip.h)) << 32));
    const ui::Style& s = e.style;
    hashMix(h, static_cast<std::uint64_t>(s.decoration));
    hashMix(h, static_cast<std::uint64_t>(s.focusStyle));
    hashMix(h, reinterpret_cast<std::uintptr_t>(s.inlineImage.get()));
    hashMix(h, static_cast<std::uint64_t>(s.gradient));
    hashMix(h, static_cast<std::uint64_t>(s.icon));
    hashMix(h, (s.centered ? 1ULL : 0ULL) | (s.alignRight ? 2ULL : 0ULL) |
                   (s.badgeTopLeft ? 4ULL : 0ULL) | (s.clipChildren ? 8ULL : 0ULL));
    hashMix(h, std::uint64_t(s.opacity) | (std::uint64_t(s.opacity2) << 8) |
                   (std::uint64_t(s.borderAlpha) << 16) | (std::uint64_t(s.borderWidth) << 24));
    hashMix(h, std::uint64_t(std::uint32_t(s.radius)) | (std::uint64_t(std::uint32_t(s.iconSize)) << 32));
    hashOptRgb(h, s.background);
    hashOptRgb(h, s.background2);
    hashOptRgb(h, s.borderColor);
    hashOptRgb(h, s.iconColor);
    hashStr(h, s.artwork);
    hashMix(h, static_cast<std::uint64_t>(s.text.role));
    hashMix(h, static_cast<std::uint64_t>(s.text.weight) | (s.text.weightExplicit ? 16ULL : 0ULL) |
                   (s.text.wrap ? 32ULL : 0ULL) | (s.text.hidden ? 64ULL : 0ULL));
    hashMix(h, std::uint64_t(std::uint32_t(s.text.basePx)) |
                   (std::uint64_t(std::uint32_t(s.text.maxLines)) << 16) |
                   (std::uint64_t(std::uint32_t(s.text.letterSpacingPx)) << 32));
    hashOptRgb(h, s.text.color);
    const ui::FocusPose pose = poseFor(e.id);
    std::uint32_t bits[5]{};
    std::memcpy(&bits[0], &pose.scale, sizeof(float));
    std::memcpy(&bits[1], &pose.liftPx, sizeof(float));
    std::memcpy(&bits[2], &pose.shadowOffsetPx, sizeof(float));
    std::memcpy(&bits[3], &pose.offsetX, sizeof(float));
    std::memcpy(&bits[4], &pose.offsetY, sizeof(float));
    hashMix(h, bits[0]);
    hashMix(h, bits[1]);
    hashMix(h, bits[2]);
    hashMix(h, bits[3]);
    hashMix(h, bits[4]);
    hashMix(h, e.children.size());
    for (const ui::Element& child : e.children) hashElementTree(h, child, poseFor);
}

} // namespace

void ShellRuntime::SceneTransition::apply(RouteFrame& frame, std::string_view next,
                                          ui::FrameTime now, bool overlay, bool changed) {
    if (ui::theme::reducedMotion() || ui::theme::highContrast()) {
        active = false;
        previous = {};
        scene.clear();
        return;
    }
    if (scene != next) {
        active = !scene.empty();
        scene = next;
        start = now;
    }
    const float t = std::clamp(std::chrono::duration<float, std::milli>(now - start).count()
                                   / 200.0f, 0.0f, 1.0f);
    if (!active || t >= 1.0f) {
        if (active || changed) previous = frame;
        active = false;
        return;
    }

    // Keep the hero on its own 340 ms GPU fade. Fade the chrome, including
    // atlas text and icon ink, together. Common transport controls stay still.
    const float u = 1.0f - t;
    const float incoming = 1.0f - u * u * u;
    const int lift = static_cast<int>(std::lround(16 * (1 - incoming)));
    auto fade = [](ui::PaintRect& r, float opacity, int dy) {
        r.rect.y += dy;
        if (r.useFloatRect) r.fy += float(dy);
        r.alpha *= opacity;
        r.alpha2 *= opacity;
        r.borderAlpha *= opacity;
        r.shadowAlpha *= opacity;
        r.iconAlpha *= opacity;
    };
    auto fadeText = [](ui::GlyphQuad& g, float opacity, int dy) {
        g.dest.y += dy;
        g.clip.y += dy;
        g.alpha *= opacity;
    };
    const bool menu = overlay && !previous.rectangles.empty() && !frame.rectangles.empty();
    const bool shelves = next.starts_with("home-") && !previous.rectangles.empty() &&
        std::any_of(previous.rectangles.begin(), previous.rectangles.end(), [](const auto& r) {
            return r.decoration == ui::Decoration::Cover && r.rect.y >= 550;
        });
    const auto fixed = [menu, shelves](const ui::Rect& r) {
        return (menu && (r.y >= 876 || r.x < 1100)) || (shelves && r.y < 130);
    };
    for (std::size_t i = overlay ? 0 : 1; i < frame.rectangles.size(); ++i) {
        auto& r = frame.rectangles[i];
        if (r.decoration != ui::Decoration::Hero && !fixed(r.rect))
            fade(r, incoming, lift);
    }
    for (auto& g : frame.glyphs)
        if (!fixed(g.dest)) fadeText(g, incoming, lift);
    for (std::size_t i = overlay ? 0 : 1; i < previous.rectangles.size(); ++i) {
        auto r = previous.rectangles[i];
        if (r.decoration == ui::Decoration::Hero || fixed(r.rect)) continue;
        fade(r, 1 - incoming, lift - 16);
        frame.rectangles.push_back(std::move(r));
    }
    for (auto g : previous.glyphs) {
        if (fixed(g.dest)) continue;
        fadeText(g, 1 - incoming, lift - 16);
        frame.glyphs.push_back(g);
    }
}

namespace {

// The shelf's tree, glyph positions and artwork do not change as focus
// settles. Transform a copy of the cached draw commands instead of shaping
// every label and re-requesting every image on every animation frame.
void poseShelf(ShellRuntime::RouteFrame& frame, const ui::Element& rows,
               const ui::PoseSource& pose, std::string_view focus) {
    if (rows.children.empty() || rows.children.front().children.empty()) return;
    const auto& rail = rows.children.front();
    const auto& strip = rail.children.back();
    const float fdx = pose(strip.id).offsetX;
    const float fdy = pose(rows.id).offsetY;
    const int dx = static_cast<int>(std::lround(fdx));
    const int dy = static_cast<int>(std::lround(fdy));
    const auto shiftInt = [&](ui::Rect& box) {
        if (box.y < rail.rect.y) return;
        if (box.y >= strip.rect.y && box.y < rail.rect.y + rail.rect.h) box.x += dx;
        box.y += dy;
    };
    const auto shiftRect = [&](ui::PaintRect& r) {
        if (r.rect.y < rail.rect.y) return;
        const bool inStrip = r.rect.y >= strip.rect.y && r.rect.y < rail.rect.y + rail.rect.h;
        const float ox = inStrip ? fdx : 0.0f;
        const float oy = fdy;
        if (ox != 0.0f || oy != 0.0f) {
            r.useFloatRect = true;
            r.fx = float(r.rect.x) + ox;
            r.fy = float(r.rect.y) + oy;
            r.fw = float(r.rect.w);
            r.fh = float(r.rect.h);
        }
        r.rect.x += inStrip ? dx : 0;
        r.rect.y += dy;
    };
    struct TileTransform {
        ui::Rect src;
        float scale = 1.0f;
        float liftPx = 0.0f;
    };
    std::vector<TileTransform> tileTransforms;
    tileTransforms.reserve(strip.children.size());
    for (auto& r : frame.rectangles) {
        if (r.decoration == ui::Decoration::Cover && r.rect.y == strip.rect.y) {
            bool matched = false;
            for (const auto& column : strip.children) {
                if (column.children.empty() || column.rect.x != r.rect.x) continue;
                const auto& tile = column.children.front();
                auto p = pose(tile.id);
                if (tile.id == focus && p.scale == 1.0f && p.liftPx == 0.0f) {
                    // Initial landing and focus restoration have no in-flight spring.
                    p.scale = ui::theme::kFocusScale;
                    p.liftPx = 5.0f;
                }
                const float amount =
                    std::clamp((p.scale - 1.0f) / (ui::theme::kFocusScale - 1.0f), 0.0f, 1.0f);
                const ui::Rect src = r.rect;
                if (p.scale != 1.0f || p.liftPx != 0.0f)
                    tileTransforms.push_back(TileTransform{src, p.scale, p.liftPx});
                const float fw = float(src.w) * p.scale;
                const float fh = float(src.h) * p.scale;
                const float fx = float(src.x) + fdx + (float(src.w) - fw) * 0.5f;
                const float fy = float(src.y) + fdy + (float(src.h) - fh) * 0.5f - p.liftPx;
                r.useFloatRect = true;
                r.fx = fx;
                r.fy = fy;
                r.fw = fw;
                r.fh = fh;
                r.rect.x = static_cast<int>(std::lround(fx));
                r.rect.y = static_cast<int>(std::lround(fy));
                r.rect.w = static_cast<int>(std::lround(fw));
                r.fullHeight = r.rect.h = static_cast<int>(std::lround(fh));
                r.focusAmount = amount;
                r.shadowSize = 30.0f * amount;
                r.shadowAlpha = static_cast<uint8_t>(std::lround(205.0f * amount));
                r.shadowOffsetY = 15.0f * amount;
                matched = true;
                break;
            }
            if (matched) continue;
        }
        // Keep badges and Continue Watching progress pills locked inside their
        // parent tile with sub-pixel precision as it scales and lifts at 60 fps.
        bool insideTile = false;
        for (const auto& tt : tileTransforms) {
            if (r.rect.x >= tt.src.x && r.rect.y >= tt.src.y &&
                r.rect.x + r.rect.w <= tt.src.x + tt.src.w &&
                r.rect.y + r.rect.h <= tt.src.y + tt.src.h) {
                const float cx = tt.src.x + tt.src.w * 0.5f;
                const float cy = tt.src.y + tt.src.h * 0.5f;
                const float fx = cx + (float(r.rect.x) - cx) * tt.scale + fdx;
                const float fy = cy + (float(r.rect.y) - cy) * tt.scale + fdy - tt.liftPx;
                const float fw = std::max(1.0f, float(r.rect.w) * tt.scale);
                const float fh = std::max(1.0f, float(r.rect.h) * tt.scale);
                r.useFloatRect = true;
                r.fx = fx;
                r.fy = fy;
                r.fw = fw;
                r.fh = fh;
                r.rect = ui::Rect{static_cast<int>(std::lround(fx)),
                                  static_cast<int>(std::lround(fy)),
                                  static_cast<int>(std::lround(fw)),
                                  static_cast<int>(std::lround(fh))};
                insideTile = true;
                break;
            }
        }
        if (!insideTile) shiftRect(r);
    }
    if (fdx == 0.0f && fdy == 0.0f && tileTransforms.empty()) return;
    for (auto& g : frame.glyphs) {
        bool insideTile = false;
        for (const auto& tt : tileTransforms) {
            if (g.dest.x >= tt.src.x && g.dest.y >= tt.src.y &&
                g.dest.x + g.dest.w <= tt.src.x + tt.src.w &&
                g.dest.y + g.dest.h <= tt.src.y + tt.src.h) {
                const float cx = tt.src.x + tt.src.w * 0.5f;
                const float cy = tt.src.y + tt.src.h * 0.5f;
                const float fgx = cx + (float(g.dest.x) - cx) * tt.scale + fdx;
                const float fgy = cy + (float(g.dest.y) - cy) * tt.scale + fdy - tt.liftPx;
                const int gx = static_cast<int>(std::lround(fgx));
                const int gy = static_cast<int>(std::lround(fgy));
                const int ox = gx - g.dest.x;
                const int oy = gy - g.dest.y;
                g.dest.x += ox;
                g.dest.y += oy;
                g.clip.x += ox;
                g.clip.y += oy;
                g.offsetX += fgx - float(gx);
                g.offsetY += fgy - float(gy);
                insideTile = true;
                break;
            }
        }
        if (!insideTile) {
            const bool inRail = g.dest.y >= rail.rect.y;
            const bool inStrip =
                inRail && g.dest.y >= strip.rect.y && g.dest.y < rail.rect.y + rail.rect.h;
            shiftInt(g.dest);
            shiftInt(g.clip);
            if (inStrip) g.offsetX += fdx - float(dx);
            if (inRail) g.offsetY += fdy - float(dy);
        }
    }
}

void loadingIndicator(ShellRuntime::RouteFrame& frame, ui::FrameTime now, int x, int y) {
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
    for (int i = 0; i < 3; ++i) {
        const double wave = ui::theme::reducedMotion() ? 1 :
            (1 + std::cos((ms % 1200) * 0.005236 - i * 0.9)) * 0.5;
        ui::PaintRect dot{{x + i * 17, y, 9, 9}, ui::theme::textPrimary()};
        dot.radius = 5;
        dot.alpha = static_cast<uint8_t>(85 + wave * 165);
        frame.rectangles.push_back(dot);
    }
}

} // namespace

ShellRuntime::RouteFrame ShellRuntime::paintFrame(ui::FrameTime now, ui::Rgb clear) {
    crash::setContext(route_.c_str(), focusedId().c_str());
    const ui::PoseSource pose = poseFor(now);
    const ui::Element& tree = root();
    const std::string focus = focusedId();

    std::uint64_t hash = 14695981039346656037ULL;
    hashStr(hash, route_);
    hashStr(hash, focus);
    hashMix(hash, (std::uint64_t(clear.r) << 16) | (std::uint64_t(clear.g) << 8) | clear.b);
    hashMix(hash, reinterpret_cast<std::uintptr_t>(textEngine_));
    hashMix(hash, textEngine_ ? std::uint64_t(textEngine_->atlas().evictionRevision()) : 0ULL);
    hashMix(hash, artwork_.revision());
    hashMix(hash, (ui::theme::largeText() ? 1ULL : 0ULL) |
                      (ui::theme::highContrast() ? 2ULL : 0ULL) |
                      (ui::theme::reducedMotion() ? 4ULL : 0ULL));
    const auto* rows = tree.id == "home-root" ? ui::findElement(tree, "home-rows") : nullptr;
    const bool shelf = rows && !rows->children.empty() && !rows->children.front().children.empty();
    const bool transform = shelf && !topBarFocused_ && textEngine_ &&
                           !ui::theme::reducedMotion() && !ui::theme::highContrast();
    static const ui::PoseSource neutral = [](std::string_view) { return ui::FocusPose{}; };
    const auto& layoutPose = transform ? neutral : pose;
    hashElementTree(hash, tree, layoutPose);
    const auto finish = [&](RouteFrame& result, bool changed) {
        if (!textEngine_) return;
        // Sample inside the first millisecond of a retarget so the neutral
        // start of a spring is distinct from an unanimated landing.
        if (transform) poseShelf(result, *rows, poseFor(now + std::chrono::milliseconds(1)), focus);
        // Home shelves already have their own smooth vertical row glide; keep
        // SceneTransition for true route transitions so it never ghosts or
        // doubles GPU draw work while scrolling rows on Home.
        const std::string_view scene =
            shelf ? std::string_view("home-shelves") : std::string_view(tree.id);
        routeTransition_.apply(result, scene, now, false, changed);
        if (rows) {
            if (const auto* label = ui::findElement(tree, "home-marquee-synopsis");
                label && label->text == "Loading…") {
                loadingIndicator(result, now, label->rect.x + ui::theme::typeScale(98),
                                 label->rect.y + label->rect.h / 2 - 4);
            }
            if (const auto* status = ui::findElement(tree, "home-status");
                status && (status->text.starts_with("Resuming") || status->text.starts_with("Resolving")))
                loadingIndicator(result, now, status->rect.x + ui::theme::typeScale(158),
                                 status->rect.y + status->rect.h / 2 - 4);
        }
    };
    if (hasCachedPaintFrame_ && hash == cachedPaintHash_ && cachedPaintAge_ < 180) {
        ++cachedPaintAge_;
        auto result = cachedPaintFrame_;
        finish(result, false);
        return result;
    }

    RouteFrame frame;
    // The clear comes first, exactly like the software paint list: a screen
    // route owns the whole canvas, a playback overlay never does.
    frame.rectangles.push_back(ui::PaintRect{{0, 0, ui::theme::kCanvasWidth,
                                              ui::theme::kCanvasHeight}, clear});
    ui::PaintContext context;
    context.focusedId = focus;
    context.engine = textEngine_;
    context.text = ui::theme::textPrimary();
    context.background = clear;
    context.pose = &layoutPose;
    artwork_.beginFrame();
    context.artwork = [this](std::string_view path, bool hero) {
        return artwork_.lookup(path, hero);
    };
    painter_.beginFrame();
    painter_.append(tree, context);
    const ui::UiFrame painted = painter_.finish();
    artwork_.endFrame();
    frame.rectangles.insert(frame.rectangles.end(), painted.rectangles.begin(),
                            painted.rectangles.end());
    frame.glyphs.assign(painted.glyphs.begin(), painted.glyphs.end());
    frame.textOk = painter_.textOk();
    frame.textError = painter_.textError();
    cachedPaintFrame_ = frame;
    cachedPaintHash_ = hash;
    cachedPaintAge_ = 0;
    hasCachedPaintFrame_ = true;
    finish(frame, true);
    return frame;
}
void ShellRuntime::reportEtherWatched(const std::string& contentId) {
    if (!catalogue_ || contentId.empty()) return;
    catalogue_->requestMarkWatched(contentId);
}

void ShellRuntime::reportEtherProgress(const std::string& contentId, double positionSeconds,
                                       double durationSeconds, bool played, bool refresh) {
    if (!catalogue_ || contentId.empty()) return;
    catalogue_->requestSaveProgress(contentId, positionSeconds, durationSeconds, played,
                                    refresh);
}

void ShellRuntime::notifyPlaybackStarted(const std::string& itemId) {
    activePlaybackItemId_ = itemId;
    nextEpisodeRequestId_ = 0;
    nextEpisode_.reset();
    nextPrewarmRequestId_ = 0;
    nextPrewarmItemId_.clear();
    prewarmedNextBinding_.reset();
    prewarmedNextItemId_.clear();
    if (!catalogue_ || itemId.empty()) return;
    nextEpisodeRequestId_ = catalogue_->requestNextEpisode(itemId);
    if (!catalogue_->hasCachedDetail(itemId)) {
        catalogue_->requestDetail(itemId);
    }
}

std::vector<ether::SkipMarker> ShellRuntime::markersForPlayback() const {
    if (!catalogue_ || activePlaybackItemId_.empty()) return {};
    if (const auto detail = catalogue_->cachedDetailShared(activePlaybackItemId_)) {
        return detail->markers;
    }
    return {};
}

void ShellRuntime::prewarmNextEpisode() {
    if (!catalogue_ || !catalogue_->directPlaySupported() || !nextEpisode_ ||
        nextEpisode_->contentId.empty())
        return;
    const std::string& nextId = nextEpisode_->contentId;
    if (prewarmedNextBinding_ && prewarmedNextItemId_ == nextId) return;
    if (nextPrewarmRequestId_ != 0 && nextPrewarmItemId_ == nextId) return;
    nextPrewarmItemId_ = nextId;
    nextPrewarmRequestId_ = catalogue_->requestDirectPlayAuto(nextId);
}

bool ShellRuntime::startNextEpisode(ui::FrameTime now) {
    (void)now;
    if (!catalogue_ || !nextEpisode_ || nextEpisode_->contentId.empty()) return false;
    const ether::TitleCard next = *nextEpisode_;
    // Carry over series id so audio/subtitle preferences follow across episodes.
    const std::string currentSeries = etherSeriesIdForItem(activePlaybackItemId_);
    if (!currentSeries.empty()) etherEpisodeSeriesId_[next.contentId] = currentSeries;
    else if (!next.seriesId.empty()) etherEpisodeSeriesId_[next.contentId] = next.seriesId;

    // Zero-RTT handoff when the 85% background pre-warm grant is ready and fresh.
    if (prewarmedNextBinding_ && prewarmedNextItemId_ == next.contentId) {
        const std::int64_t deadlineNs = prewarmedNextBinding_->grantDeadlineSteadyNs;
        const bool stillFresh =
            deadlineNs <= 0 || (deadlineNs - steadyNsNow()) > 15'000'000'000LL;
        if (stillFresh) {
            media::DirectPlayBinding binding = std::move(*prewarmedNextBinding_);
            prewarmedNextBinding_.reset();
            prewarmedNextItemId_.clear();
            invalidatePlayIntent();
            media::MediaSource source;
            source.uri = binding.mediaUrl;
            source.type = media::SourceType::Http;
            source.available = true;
            source.versionId = binding.displayLabel();
            source.sourceId = binding.identityKey();
            source.directPlay = binding;
            stagePendingPlay(source, media::PlayIntent::StartOver, std::nullopt);
            etherPins_[catalogue_->scope().key() + "|" + next.contentId] = binding;
            publishDirectPlayPin(binding, binding.displayTitle, binding.versionLabel);
            etherGrantStatus_.clear();
            homeStatus_.clear();
            etherGrantReasonCode_ = "ready";
            SILO_EVENT(EventCode::UiOpenPending,
                       {.routeBefore = routeIdOf(route_),
                        .a = static_cast<std::int64_t>(SourceCategory::Ether)});
            return true;
        }
    }
    prewarmedNextBinding_.reset();
    prewarmedNextItemId_.clear();
    return requestEtherAutoGrant(next.contentId, "ether:auto", media::PlayIntent::StartOver,
                                 std::nullopt);
}

std::string ShellRuntime::etherSeriesIdForItem(const std::string& itemId) const {
    if (itemId.empty()) return {};
    if (const auto it = etherEpisodeSeriesId_.find(itemId); it != etherEpisodeSeriesId_.end())
        return it->second;
    if (catalogue_) {
        if (const auto home = catalogue_->cachedHomeShared()) {
            for (const ether::HomeSection& section : home->sections) {
                for (const ether::TitleCard& card : section.items) {
                    if ((card.contentId == itemId || card.playContentId == itemId) &&
                        !card.seriesId.empty()) {
                        return card.seriesId;
                    }
                }
            }
        }
    }
    if (!etherReturnSeriesId_.empty() && itemId == etherDetailContentId_)
        return etherReturnSeriesId_;
    return {};
}

std::string ShellRuntime::etherDisplayTitleForItem(const std::string& itemId) const {
    if (itemId.empty()) return {};
    const auto formatEpisode = [](const std::string& series, int season, int episode,
                                  const std::string& epTitle) {
        std::string sub;
        if (season > 0 && episode > 0)
            sub = "S" + std::to_string(season) + " E" + std::to_string(episode);
        else if (episode > 0)
            sub = "E" + std::to_string(episode);
        if (!epTitle.empty()) {
            if (!sub.empty()) sub += " \xC2\xB7 ";
            sub += epTitle;
        }
        if (!series.empty() && !sub.empty()) return series + " \xE2\x80\x94 " + sub;
        return !series.empty() ? series : sub;
    };
    if (catalogue_) {
        if (const auto home = catalogue_->cachedHomeShared()) {
            for (const ether::HomeSection& section : home->sections) {
                for (const ether::TitleCard& card : section.items) {
                    if (card.contentId != itemId && card.playContentId != itemId) continue;
                    if (!card.seriesTitle.empty() || card.seasonNumber > 0 ||
                        card.episodeNumber > 0) {
                        return formatEpisode(card.seriesTitle, card.seasonNumber,
                                             card.episodeNumber, card.title);
                    }
                    if (!card.title.empty()) {
                        return card.year > 0
                                   ? (card.title + " (" + std::to_string(card.year) + ")")
                                   : card.title;
                    }
                }
            }
        }
    }
    if (const auto epIt = etherEpisodeMeta_.find(itemId); epIt != etherEpisodeMeta_.end()) {
        const ether::SeriesChild& ep = epIt->second;
        std::string seriesTitle;
        const std::string seriesId = etherSeriesIdForItem(itemId);
        if (catalogue_ && !seriesId.empty()) {
            if (const auto sDetail = catalogue_->cachedDetailShared(seriesId)) {
                seriesTitle = sDetail->title;
            }
        }
        return formatEpisode(seriesTitle, ep.seasonNumber, ep.episodeNumber, ep.title);
    }
    if (catalogue_) {
        if (const auto detail = catalogue_->cachedDetailShared(itemId)) {
            if (!detail->title.empty()) {
                return detail->year > 0
                           ? (detail->title + " (" + std::to_string(detail->year) + ")")
                           : detail->title;
            }
        }
    }
    return {};
}

void ShellRuntime::reportEtherAudioPref(const std::string& seriesId, const std::string& language) {
    if (!catalogue_ || seriesId.empty() || language.empty()) return;
    catalogue_->requestSaveAudioPref(seriesId, language);
}

void ShellRuntime::reportEtherSubtitlePref(const std::string& seriesId, const std::string& language,
                                           bool explicitOff) {
    if (!catalogue_ || seriesId.empty()) return;
    if (explicitOff) {
        catalogue_->requestSaveSubtitlePref(seriesId, {}, "off");
    } else if (!language.empty()) {
        catalogue_->requestSaveSubtitlePref(seriesId, language, "always");
    }
}

void ShellRuntime::stopAcceptingCommands() { closing_.store(true); }

void ShellRuntime::requestNetworkStop() {
    closing_.store(true);
    artwork_.stop();
    if (catalogue_) catalogue_->requestStop();
    if (authFlow_) authFlow_->requestStop();
    if (settingsWriter_) settingsWriter_->requestStop();
}

bool ShellRuntime::shutdownSettled() const {
    return artwork_.stopped() && (!catalogue_ || catalogue_->stopped()) &&
           (!authFlow_ || authFlow_->stopped()) &&
           (!settingsWriter_ || settingsWriter_->stopped());
}

bool ShellRuntime::joinShutdownIfStopped() {
    bool done = artwork_.stopped();
    if (catalogue_ && !catalogue_->joinIfStopped()) done = false;
    if (authFlow_ && !authFlow_->joinIfStopped()) done = false;
    if (settingsWriter_ && !settingsWriter_->joinIfStopped()) done = false;
    return done;
}

std::uint64_t ShellRuntime::submit(CommandOp op, ui::RemoteKey key, const std::string& uri,
                                  std::string& error) {
    constexpr std::size_t kMaxUriBytes = 2048;
    constexpr std::size_t kMaxCompletions = 256;
    if (closing_.load()) {
        error = "application is closing";
        return 0;
    }
    if (uri.size() > kMaxUriBytes) {
        error = "source uri too long";
        SILO_EVENT(EventCode::CommandRejected,
                   {.level = Level::Warn,
                    .a = static_cast<std::int64_t>(op),
                    .b = static_cast<std::int64_t>(RejectReason::UriTooLong)});
        return 0;
    }
    std::lock_guard<std::mutex> lock(commandMutex_);
    // Back/LongPress (stop) keep reserved room above the ordinary cap; an
    // already-admitted command is never rewritten to make space.
    const bool reserved = op == CommandOp::Key && (key == ui::RemoteKey::Back ||
                                                   key == ui::RemoteKey::LongPress);
    if (commands_.size() >= (reserved ? kMaxQueued + kMaxQueuedBack : kMaxQueued)) {
        error = "command queue full";
        SILO_EVENT(EventCode::CommandRejected,
                   {.level = Level::Warn,
                    .a = static_cast<std::int64_t>(op),
                    .b = static_cast<std::int64_t>(RejectReason::QueueFull)});
        return 0;
    }
    Command cmd;
    cmd.id = nextCommandId_++;
    cmd.op = op;
    cmd.key = key;
    cmd.uri = uri;
    cmd.routeGeneration = routeGeneration_;
    cmd.interactionRevision = presentedInteraction_.revision;
    cmd.interactionOwner = presentedInteraction_.owner;
    cmd.interactionTarget = presentedInteraction_.target;
    cmd.interactionUsable = presentedInteraction_.usable;
    cmd.admittedNs = steadyNsNow();
    commands_.push_back(std::move(cmd));
    // Bound the completion log without dropping an id the caller may still
    // poll: oldest entries expire first.
    while (completions_.size() > kMaxCompletions) completions_.pop_front();
    // route_ is frame-thread owned, so a submitting thread names the command and
    // its op; the applied event carries the route it ran on.
    SILO_EVENT(EventCode::CommandAdmitted,
               {.commandId = commands_.back().id,
                .a = static_cast<std::int64_t>(op),
                .b = static_cast<std::int64_t>(key)});
    return commands_.back().id;
}

ShellRuntime::CommandResult::State ShellRuntime::completion(std::uint64_t id, std::string& error,
                                                           std::uint64_t& routeGeneration) const {
    std::lock_guard<std::mutex> lock(commandMutex_);
    routeGeneration = routeGeneration_;
    for (const CommandResult& r : completions_) {
        if (r.id != id) continue;
        error = r.error;
        routeGeneration = r.routeGeneration;
        return r.state;
    }
    // Admitted but not finished yet: pending, never a claim of expiry.
    error.clear();
    if (id != 0 && id == applyingId_) return CommandResult::State::Pending;
    for (const Command& cmd : commands_)
        if (cmd.id == id) return CommandResult::State::Pending;
    for (const std::uint64_t awaiting : awaitingStore_)
        if (awaiting == id) return CommandResult::State::Pending;
    error = "unknown or expired command";
    return CommandResult::State::Expired;
}

ShellRuntime::CommandResult ShellRuntime::completion(std::uint64_t id) const {
    CommandResult result;
    result.id = id;
    result.state = completion(id, result.error, result.routeGeneration);
    return result;
}

void ShellRuntime::playerInputChanged() {
    ++routeGeneration_;
    if (!playerSurfaceOwned_) {
        // Work admitted for the previous input owner must not leave an
        // unresolved play intent that can open after Back/leaving playback.
        ++playIntentGeneration_;
        pendingPlay_.reset();
        cancelPendingEtherGrant();
    }
}

void ShellRuntime::setPlayerSurfaceOwned(bool owned) {
    if (owned) {
        artwork_.beginFrame();
        artwork_.endFrame();
    }
    playerSurfaceOwned_ = owned;
    ++playIntentGeneration_;
    pendingPlay_.reset();
    cancelPendingEtherGrant();
    publishPresentedInteraction(true);
}

void ShellRuntime::finishCommand(std::uint64_t id, CommandResult::State state, std::string error,
                                 std::uint64_t generation) {
    { // the completion record is the pollable answer; the event is its trace
        std::lock_guard<std::mutex> lock(commandMutex_);
        constexpr std::size_t kMaxCompletions = 256;
        completions_.push_back(CommandResult{id, state, error, generation});
        while (completions_.size() > kMaxCompletions) completions_.pop_front();
    }
    // The command's outcome, named by the code itself; the numbers are the
    // apply cost and the queue delay it actually spent.
    const std::int64_t applyUs =
        applyStartNs_ != 0 ? (steadyNsNow() - applyStartNs_) / 1000 : 0;
    if (state == CommandResult::State::Rejected ||
        state == CommandResult::State::DurabilityUncertain ||
        state == CommandResult::State::NoEffect) {
        SILO_EVENT(EventCode::CommandRejected,
                   {.level = Level::Warn,
                    .routeAfter = routeIdOf(route_),
                    .commandId = id,
                    .a = applyUs});
        publishPresentedInteraction();
        return;
    }
    if (state == CommandResult::State::Cancelled) {
        SILO_EVENT(EventCode::CommandCancelled,
                   {.routeAfter = routeIdOf(route_), .commandId = id, .a = applyUs});
        publishPresentedInteraction();
        return;
    }
    SILO_EVENT(EventCode::CommandCompleted,
               {.routeAfter = routeIdOf(route_),
                .commandId = id,
                .a = applyQueueDelayUs_,
                .b = applyUs});
    publishPresentedInteraction();
}

void ShellRuntime::enterRoute(std::string route) {
    if (route_ == route) return;
    invalidatePlayIntent();
    const RouteId previous = routeIdOf(route_);
    if (route_ == "home") {
        homeBookmarkTopBar_ = topBarFocused_;
        homeBookmarkTopBarId_ =
            topBarFocused_ ? topBarFocusId_ : std::string(ui::kTopBarHomeId);
    }
    route_ = std::move(route);
    if (route_ == "home" &&
        (homeStatus_.rfind("Resuming", 0) == 0 || homeStatus_.rfind("Resolving", 0) == 0)) {
        homeStatus_.clear();
    }
    if (route_ != "home" && route_ != "libraries" && route_ != "collections" &&
        route_ != "sources") {
        topBarFocused_ = false;
    }
    if (isShelfRootRoute() && homeDirty_) {
        refreshHome(std::chrono::steady_clock::now());
    }
    chromeValid_ = false;
    ++routeGeneration_; // queued work for the old screen must not run here
    SILO_EVENT(EventCode::UiRouteChanged,
               {.routeBefore = previous,
                .routeAfter = routeIdOf(route_),
                .a = static_cast<std::int64_t>(routeGeneration_.load())});
    publishPresentedInteraction(true);
}

void ShellRuntime::applyCommand(const Command& cmd, ui::FrameTime now) {
    if (cmd.routeGeneration != routeGeneration_) {
        finishCommand(cmd.id, CommandResult::State::Cancelled, "route changed",
                      routeGeneration_);
        return;
    }
    switch (cmd.op) {
        case CommandOp::Key: {
            const bool activation = cmd.key == ui::RemoteKey::Enter;
            const int activationCode = activation ? 0 : -1;
            const auto guardShellActivation = [&]() -> bool {
                // Only guard Enter against stale/double activations; Back and
                // LongPress must ALWAYS work immediately and never be swallowed
                // by a background catalogue update.
                if (!activation) return true;
                if (!interactionStillPresented(cmd)) {
                    finishCommand(cmd.id, CommandResult::State::Cancelled,
                                  "presented interaction changed", routeGeneration_);
                    return false;
                }
                // Never repeat the same OK/Back against one presented layer.
                // The player layer's pause/resume pair is guarded by the
                // application's own overlay revision instead.
                if (lastActivationKey_ == activationCode &&
                    lastActivationRevision_ == cmd.interactionRevision &&
                    lastActivationOwner_ == cmd.interactionOwner &&
                    lastActivationTarget_ == cmd.interactionTarget) {
                    finishCommand(cmd.id, CommandResult::State::Cancelled,
                                  "repeated activation", routeGeneration_);
                    return false;
                }
                lastActivationRevision_ = cmd.interactionRevision;
                lastActivationOwner_ = cmd.interactionOwner;
                lastActivationTarget_ = cmd.interactionTarget;
                lastActivationKey_ = activationCode;
                return true;
            };
            // The Home Exit confirmation is modal over the landing route.
            if (exitConfirm_) {
                if (!guardShellActivation()) return;
                switch (exitConfirm_->handleKey(cmd.key, now)) {
                    case ui::ExitConfirm::Choice::Cancel:
                        exitConfirm_.reset();
                        publishPresentedInteraction(true);
                        break;
                    case ui::ExitConfirm::Choice::Confirm:
                        exitConfirm_.reset();
                        exitConfirmed_ = true;
                        publishPresentedInteraction(true);
                        break;
                    case ui::ExitConfirm::Choice::None:
                        break;
                }
                finishCommand(cmd.id, CommandResult::State::Applied, {}, routeGeneration_);
                return;
            }
            if (detailVersionMenu_) {
                if (!guardShellActivation()) return;
                const std::string versionId = detailVersionMenu_->versionId();
                const std::int64_t resumeNs = detailVersionMenu_->resumePositionNs();
                const media::PlayIntent resumeIntent = detailVersionMenu_->resumeIntent();
                const auto choice = detailVersionMenu_->handleKey(cmd.key, now);
                switch (choice) {
                    case ui::DetailVersionMenu::Choice::Resume:
                        detailVersionMenu_.reset();
                        if (!playVersion(versionId, resumeIntent, resumeNs)) {
                            invalidatePlayIntent();
                            if (detailScreen_) detailScreen_->setStatus("That version cannot play");
                        }
                        publishPresentedInteraction(true);
                        break;
                    case ui::DetailVersionMenu::Choice::StartOver:
                        detailVersionMenu_.reset();
                        if (!playVersion(versionId, media::PlayIntent::StartOver, 0)) {
                            invalidatePlayIntent();
                            if (detailScreen_) detailScreen_->setStatus("That version cannot play");
                        }
                        publishPresentedInteraction(true);
                        break;
                    case ui::DetailVersionMenu::Choice::Cancel:
                        detailVersionMenu_.reset();
                        publishPresentedInteraction(true);
                        break;
                    case ui::DetailVersionMenu::Choice::None:
                        break;
                }
                finishCommand(cmd.id, CommandResult::State::Applied, {}, routeGeneration_);
                return;
            }
            if (homeContextMenu_) {
                if (!guardShellActivation()) return;
                const std::string itemId = homeContextMenu_->itemId();
                const auto choice = homeContextMenu_->handleKey(cmd.key, now);
                switch (choice) {
                    case ui::HomeContextMenu::Choice::MarkWatched:
                        homeContextMenu_.reset();
                        {
                            const auto sel = media::parseDirectPlaySelector(itemId);
                            const std::string cid = sel ? sel->itemId : itemId;
                            if (catalogue_ && (sel.has_value() || isCatalogueItem(cid))) {
                                catalogue_->requestMarkWatched(cid);
                                homeStatus_ = "Marking as watched\xE2\x80\xA6";
                            } else {
                                homeStatus_ = "Marked as watched";
                            }
                        }
                        refreshHome(now);
                        publishPresentedInteraction(true);
                        break;
                    case ui::HomeContextMenu::Choice::Dismiss:
                        homeContextMenu_.reset();
                        {
                            const auto sel = media::parseDirectPlaySelector(itemId);
                            const std::string cid = sel ? sel->itemId : itemId;
                            if (catalogue_ && (sel.has_value() || isCatalogueItem(cid))) {
                                catalogue_->requestDismiss(cid);
                                homeStatus_ = "Dismissing\xE2\x80\xA6";
                            }
                        }
                        refreshHome(now);
                        publishPresentedInteraction(true);
                        break;
                    case ui::HomeContextMenu::Choice::Details:
                        homeContextMenu_.reset();
                        {
                            const auto sel = media::parseDirectPlaySelector(itemId);
                            const std::string cid = sel ? sel->itemId : itemId;
                            std::string seriesId;
                            int epSeason = 0;
                            if (catalogue_) {
                                if (const auto home = catalogue_->cachedHomeShared()) {
                                    for (const auto& sec : home->sections) {
                                        for (const auto& card : sec.items) {
                                            if (card.contentId == cid || card.playContentId == cid) {
                                                if (!card.seriesId.empty()) seriesId = card.seriesId;
                                                if (card.seasonNumber > 0) epSeason = card.seasonNumber;
                                                break;
                                            }
                                        }
                                        if (!seriesId.empty()) break;
                                    }
                                }
                                if (seriesId.empty()) {
                                    if (const auto d = catalogue_->cachedDetailShared(cid)) {
                                        if (!d->seriesId.empty()) seriesId = d->seriesId;
                                        if (d->seasonNumber > 0) epSeason = d->seasonNumber;
                                    }
                                }
                            }
                            if (seriesId.empty()) seriesId = etherSeriesIdForItem(cid);
                            if (!seriesId.empty()) {
                                // Open the unified Series Show Page anchored to this
                                // episode & season: Resume/Versions at top, Seasons &
                                // Episodes directly below on Down.
                                etherReturnSeriesId_.clear();
                                etherReturnSeriesSeason_.reset();
                                etherReturnSeriesSeasonTitle_.clear();
                                etherFocusEpisodeId_ = cid;
                                if (epSeason > 0) {
                                    etherSeriesSeason_ = epSeason;
                                    etherSeriesSeasonTitle_ = "Season " + std::to_string(epSeason);
                                } else {
                                    etherSeriesSeason_.reset();
                                    etherSeriesSeasonTitle_.clear();
                                }
                                etherEpisodesRequestedKey_ = {{}, -1};
                                openDetail(seriesId, now);
                            } else {
                                openDetail(itemId, now);
                            }
                        }
                        publishPresentedInteraction(true);
                        break;
                    case ui::HomeContextMenu::Choice::Cancel:
                        homeContextMenu_.reset();
                        publishPresentedInteraction(true);
                        break;
                    case ui::HomeContextMenu::Choice::None:
                        break;
                }
                finishCommand(cmd.id, CommandResult::State::Applied, {}, routeGeneration_);
                return;
            }
            // The player comes first: while it owns the input, its keys are
            // applied through it instead of the screen underneath. A key it
            // consumed but did not apply reports that with the reason, never a
            // bare "applied".
            if (playerInput_) {
                const KeyResult handled = playerInput_(cmd.key, now);
                if (handled.kind == KeyResult::Kind::Applied) {
                    finishCommand(cmd.id, CommandResult::State::Applied, {}, routeGeneration_);
                    return;
                }
                if (handled.kind == KeyResult::Kind::Refused) {
                    finishCommand(cmd.id, CommandResult::State::NoEffect,
                                  handled.reason.empty() ? "the player refused the key"
                                                         : handled.reason,
                                  routeGeneration_);
                    return;
                }
            }
            if (!guardShellActivation()) return;
            if (route_ == "ether-settings" && etherSettingsScreen_) {
                const ui::EtherSettingsScreen::Result r =
                    etherSettingsScreen_->handleKey(cmd.key, now);
                if (r.kind == ui::EtherSettingsScreen::Result::Kind::Submit) {
                    resetEtherDeviceAuth();
                    etherSettingsScreen_.reset();
                    ui::theme::setDisplaySettings(r.display);
                    if (!displaySettingsPath_.empty()) {
                        std::string displayError;
                        if (!ui::display_store::save(displaySettingsPath_, r.display,
                                                     displayError))
                            std::cerr << "silo: display settings not saved: " << displayError
                                      << std::endl;
                    }
                    applyEtherSettings(r.settings);
                    enterRoute(etherSettingsReturnRoute_);
                    if (isRootRoute() && etherSettingsReturnViaBar_) {
                        topBarFocused_ = true;
                        topBarFocusId_ = etherSettingsBarFocusId_;
                    }
                    const ui::FrameTime displayNow = std::chrono::steady_clock::now();
                    refreshHome(displayNow);
                    if (sourcesScreen_) sourcesScreen_->refresh(displayNow);
                    refreshSearch();
                    if (detailScreen_) refreshDetail(displayNow);
                    invalidateChrome();
                } else if (r.kind == ui::EtherSettingsScreen::Result::Kind::StartDeviceAuth) {
                    startEtherDeviceAuth(r.settings, now);
                } else if (r.kind == ui::EtherSettingsScreen::Result::Kind::SubmitPasswordLogin) {
                    resetEtherDeviceAuth();
                    if (!authFlow_ && artworkTransport_)
                        authFlow_ = std::make_unique<ether::AuthFlowService>(artworkTransport_);
                    if (authFlow_) {
                        activeAuthPasswordId_ = authFlow_->requestPasswordLogin(
                            r.settings, r.username, r.password);
                    } else {
                        etherSettingsScreen_->setAuthError("Network transport unavailable");
                    }
                } else if (r.kind == ui::EtherSettingsScreen::Result::Kind::SignOut) {
                    resetEtherDeviceAuth();
                    if (authFlow_ && !etherSettings_.token.empty())
                        (void)authFlow_->requestLogout(etherSettings_);
                    ether::EtherSettings cleared = etherSettings_;
                    cleared.token.clear();
                    cleared.refreshToken.clear();
                    cleared.username.clear();
                    applyEtherSettings(cleared);
                    etherSettingsScreen_->markSignedOut();
                    if (ether::checkSettings(cleared).ok)
                        startEtherDeviceAuth(cleared, now);
                } else if (r.kind == ui::EtherSettingsScreen::Result::Kind::OpenIme) {
                    imePanelRequested_ = true;
                    if (voiceInputHandler_) voiceInputHandler_();
                } else if (r.kind == ui::EtherSettingsScreen::Result::Kind::Cancel) {
                    resetEtherDeviceAuth();
                    etherSettingsScreen_.reset();
                    enterRoute(etherSettingsReturnRoute_);
                    if (isRootRoute() && etherSettingsReturnViaBar_) {
                        topBarFocused_ = true;
                        topBarFocusId_ = etherSettingsBarFocusId_;
                    }
                    invalidateChrome();
                }
                finishCommand(cmd.id, CommandResult::State::Applied, {}, routeGeneration_);
                return;
            }
            if (addScreen_) {
                if (activeAddCommandId_ != 0) {
                    if (cmd.key == ui::RemoteKey::Back) {
                        activeAddCommandId_ = 0;
                        addScreen_.reset();
                        enterRoute(addReturnRoute_);
                        topBarFocused_ = false;
                        invalidateChrome();
                        finishCommand(cmd.id, CommandResult::State::Applied, {},
                                      routeGeneration_);
                        return;
                    }
                    finishCommand(cmd.id, CommandResult::State::NoEffect,
                                  "source save is pending", routeGeneration_);
                    return;
                }
                const ui::AddSourceScreen::Result r = addScreen_->handleKey(cmd.key, now);
                if (r.kind == ui::AddSourceScreen::Result::Kind::Submit) {
                    // Admission only: the form and its typed draft stay on
                    // screen until the store's durable answer lands. A refusal
                    // keeps them open with the reason visible to retry.
                    PendingSource pending;
                    pending.commandId = cmd.id;
                    pending.focusSourceId = sourceIdForUri(r.uri);
                    pending.fromAddForm = true;
                    pending.addReturnRoute = addReturnRoute_;
                    activeAddCommandId_ = cmd.id;
                    addScreen_->setStatus("Adding source\xe2\x80\xa6");
                    admitSource(CommandOp::AddSource, r.uri, std::move(pending));
                    return;
                }
                if (r.kind == ui::AddSourceScreen::Result::Kind::Cancel) {
                    activeAddCommandId_ = 0;
                    addScreen_.reset();
                    enterRoute(addReturnRoute_);
                    topBarFocused_ = false;
                    invalidateChrome();
                }
                finishCommand(cmd.id, CommandResult::State::Applied, {}, routeGeneration_);
                return;
            }
            if (route_ == "detail" && detailScreen_) {
                const ui::DetailScreen::Result r = detailScreen_->handleKey(cmd.key, now);
                switch (r.kind) {
                    case ui::DetailScreen::Result::Kind::Play:
                    case ui::DetailScreen::Result::Kind::StartOver:
                        detailVersionMenu_.reset();
                        // The row names the exact version: play/start that one
                        // or report the refusal, never a substitute. Play with
                        // an offerable checkpoint still goes through the
                        // ResumePrompt decision; there is no direct-to-resume
                        // shortcut here.
                        if (!playVersion(r.versionId, r.intent, r.checkpointNs)) {
                            if (pendingPlay_) {
                                SILO_EVENT(EventCode::UiOpenCancelled,
                                           {.routeBefore = routeIdOf(route_),
                                            .commandId = cmd.id});
                            }
                            invalidatePlayIntent();
                            detailScreen_->setStatus("That version cannot play");
                        }
                        break;
                    case ui::DetailScreen::Result::Kind::VersionOptions:
                        if (r.checkpointNs && *r.checkpointNs > 0) {
                            detailVersionMenu_ = std::make_unique<ui::DetailVersionMenu>(
                                r.versionId, r.versionLabel, *r.checkpointNs, r.intent, now);
                            publishPresentedInteraction(true);
                        }
                        break;
                    case ui::DetailScreen::Result::Kind::SelectSeason:
                        if (r.seasonNumber >= 0 &&
                            etherSeriesSeason_ != r.seasonNumber) {
                            etherSeriesSeason_ = r.seasonNumber;
                            etherSeriesSeasonTitle_ =
                                r.seasonNumber == 0
                                    ? std::string("Specials")
                                    : ("Season " + std::to_string(r.seasonNumber));
                            etherEpisodesRequestedKey_ = {{}, -1};
                            refreshDetail(now);
                        }
                        break;
                    case ui::DetailScreen::Result::Kind::OpenVersions:
                        if (r.versionId.rfind("ether-episode:", 0) == 0) {
                            const std::string epId =
                                r.versionId.substr(std::strlen("ether-episode:"));
                            if (!epId.empty()) {
                                detailVersionMenu_.reset();
                                invalidatePlayIntent();
                                etherReturnSeriesId_ = etherDetailContentId_;
                                etherReturnSeriesSeason_ = etherSeriesSeason_;
                                etherReturnSeriesSeasonTitle_ = etherSeriesSeasonTitle_;
                                etherFocusEpisodeId_ = epId;
                                const std::string savedReturnRoute = detailReturnRoute_;
                                etherSeriesSeason_.reset();
                                etherSeriesSeasonTitle_.clear();
                                etherEpisodesRequestedKey_ = {{}, -1};
                                openDetail(epId, now);
                                detailReturnRoute_ = savedReturnRoute;
                            }
                        }
                        break;
                    case ui::DetailScreen::Result::Kind::OpenSeries:
                        if (!r.seriesId.empty()) {
                            detailVersionMenu_.reset();
                            invalidatePlayIntent();
                            const std::string savedReturnRoute = detailReturnRoute_;
                            etherReturnSeriesId_.clear();
                            etherReturnSeriesSeason_.reset();
                            etherReturnSeriesSeasonTitle_.clear();
                            if (r.seasonNumber >= 0) {
                                etherSeriesSeason_ = r.seasonNumber;
                                etherSeriesSeasonTitle_ =
                                    r.seasonNumber == 0
                                        ? std::string("Specials")
                                        : ("Season " + std::to_string(r.seasonNumber));
                            } else {
                                etherSeriesSeason_.reset();
                                etherSeriesSeasonTitle_.clear();
                            }
                            etherEpisodesRequestedKey_ = {{}, -1};
                            openDetail(r.seriesId, now);
                            detailReturnRoute_ = savedReturnRoute;
                        }
                        break;
                    case ui::DetailScreen::Result::Kind::Back:
                        detailVersionMenu_.reset();
                        invalidatePlayIntent();
                        if (!etherReturnSeriesId_.empty()) {
                            // Unwind Episode Detail -> Series Show Page (same season).
                            const std::string seriesId = etherReturnSeriesId_;
                            const std::optional<int> season = etherReturnSeriesSeason_;
                            const std::string seasonTitle = etherReturnSeriesSeasonTitle_;
                            const std::string savedReturnRoute = detailReturnRoute_;
                            etherReturnSeriesId_.clear();
                            etherReturnSeriesSeason_.reset();
                            etherReturnSeriesSeasonTitle_.clear();
                            etherSeriesSeason_ = season;
                            etherSeriesSeasonTitle_ = seasonTitle;
                            etherEpisodesRequestedKey_ = {{}, -1};
                            openDetail(seriesId, now);
                            detailReturnRoute_ = savedReturnRoute;
                            break;
                        }
                        cancelEtherDetailRequest();
                        clearEtherDetailTracking();
                        detailItemId_.clear();
                        enterRoute(detailReturnRoute_);
                        if (isRootRoute()) topBarFocused_ = false;
                        invalidateChrome();
                        break;
                    case ui::DetailScreen::Result::Kind::None:
                        break;
                }
                finishCommand(cmd.id, CommandResult::State::Applied, {}, routeGeneration_);
                return;
            }
            if (isShelfRootRoute() && homeScreen_) {
                if (handleRootChromeKey(cmd.key, now)) {
                    finishCommand(cmd.id, CommandResult::State::Applied, {}, routeGeneration_);
                    return;
                }
                const ui::HomeScreen::Result r = homeScreen_->handleKey(cmd.key, now);
                switch (r.kind) {
                    case ui::HomeScreen::Result::Kind::Open:
                        // Drill into a collection card when browsing Collections.
                        if (route_ == "collections" &&
                            (r.id.rfind("col-srv:", 0) == 0 || r.id.rfind("col-user:", 0) == 0)) {
                            const bool personal = r.id.rfind("col-user:", 0) == 0;
                            const std::size_t firstColon = r.id.find(':');
                            const std::size_t secondColon = r.id.find(':', firstColon + 1);
                            if (secondColon != std::string::npos) {
                                const std::string libId =
                                    r.id.substr(firstColon + 1, secondColon - firstColon - 1);
                                const std::string colId = r.id.substr(secondColon + 1);
                                activeCollectionId_ = colId;
                                activeCollectionTitle_ = r.title;
                                if (catalogue_)
                                    catalogue_->requestCollectionItems(colId, libId, personal);
                                refreshActiveShelf(now);
                                break;
                            }
                        }
                        // Apple TV parity: short click on Continue Watching
                        // resumes the exact last-chosen stream (or Auto) directly
                        // with zero version picker; falls back to Detail on error.
                        if (route_ == "home" && r.fromContinueWatching && catalogue_ &&
                            catalogue_->directPlaySupported()) {
                            const auto sel = media::parseDirectPlaySelector(r.id);
                            const std::string cid = sel ? sel->itemId : r.id;
                            if (sel.has_value() || isCatalogueItem(cid)) {
                                std::optional<std::int64_t> localResumeNs;
                                std::optional<std::int64_t> etherResumeNs;
                                if (library_) {
                                    if (const media::LibraryEntry* e = library_->find(r.id);
                                        e && !e->watched && e->positionNs >= 10'000'000'000LL) {
                                        localResumeNs = e->positionNs;
                                    }
                                }
                                if (!localResumeNs && catalogue_) {
                                    if (const auto home = catalogue_->cachedHomeShared()) {
                                        for (const auto& sec : home->sections) {
                                            for (const auto& card : sec.items) {
                                                if ((card.contentId == cid ||
                                                     card.playContentId == cid) &&
                                                    card.inProgress && card.positionSeconds >= 10) {
                                                    etherResumeNs = static_cast<std::int64_t>(
                                                        card.positionSeconds * 1'000'000'000.0);
                                                    break;
                                                }
                                            }
                                            if (etherResumeNs) break;
                                        }
                                    }
                                }
                                const std::string scopeKey = catalogue_->scope().key();
                                const media::DirectPlayPin* durable = lookupPin(scopeKey, cid);
                                const auto memIt = etherPins_.find(scopeKey + "|" + cid);
                                const media::DirectPlayBinding* mem =
                                    memIt != etherPins_.end() &&
                                            memIt->second.scopeKey == scopeKey &&
                                            memIt->second.pinned()
                                        ? &memIt->second
                                        : nullptr;
                                const std::string pinnedFile =
                                    (mem != nullptr && mem->selection != "auto" &&
                                     !mem->fileId.empty())
                                        ? mem->fileId
                                        : (durable != nullptr && durable->pinned() &&
                                                   durable->selection != "auto" &&
                                                   !durable->fileId.empty()
                                               ? durable->fileId
                                               : std::string());
                                etherDirectResumeFromHome_ = true;
                                homeStatus_ = "Resuming\xE2\x80\xA6";
                                // For one-click Continue Watching resume from Home, jump
                                // straight to the saved timestamp via StartAtChapter so
                                // edition rotations or minor timestamp ticks never trip a
                                // false EDITION_CHANGED wall (explicit Detail Resume still
                                // enforces ResumeExact).
                                const std::optional<std::int64_t> resumeNs =
                                    localResumeNs ? localResumeNs : etherResumeNs;
                                const media::PlayIntent intent =
                                    resumeNs ? media::PlayIntent::StartAtChapter
                                             : media::PlayIntent::PlayDefault;
                                const bool ok =
                                    !pinnedFile.empty()
                                        ? requestEtherGrant(cid, pinnedFile,
                                                            "ether:" + cid + ":" + pinnedFile,
                                                            intent, resumeNs)
                                        : requestEtherAutoGrant(cid, "ether:auto", intent,
                                                                resumeNs);
                                if (!ok) {
                                    const std::string reason = etherGrantStatus_;
                                    etherGrantStatus_.clear();
                                    etherDirectResumeFromHome_ = false;
                                    homeStatus_.clear();
                                    if (!openDetail(r.id, now))
                                        sourcesScreen_->setStatus("That title is no longer saved");
                                    else if (detailScreen_ && !reason.empty())
                                        detailScreen_->setStatus(reason);
                                } else {
                                    refreshHome(now);
                                }
                                break;
                            }
                        }
                        if (!openDetail(r.id, now))
                            sourcesScreen_->setStatus("That title is no longer saved");
                        break;
                    case ui::HomeScreen::Result::Kind::ContextMenu:
                        homeContextMenu_ = std::make_unique<ui::HomeContextMenu>(
                            r.id, r.title, r.fromContinueWatching, now);
                        publishPresentedInteraction(true);
                        break;
                    case ui::HomeScreen::Result::Kind::AddSource:
                        addReturnRoute_ = "home";
                        addReturnFocusId_ = std::string(ui::HomeScreen::kAddCardId);
                        addScreen_ = std::make_unique<ui::AddSourceScreen>();
                        enterRoute("add-source");
                        break;
                    case ui::HomeScreen::Result::Kind::Sources:
                        enterRoute("sources");
                        break;
                    case ui::HomeScreen::Result::Kind::TopBar:
                        focusTopBar();
                        break;
                    case ui::HomeScreen::Result::Kind::Back:
                        if (route_ == "collections" && !activeCollectionId_.empty()) {
                            activeCollectionId_.clear();
                            activeCollectionTitle_.clear();
                            refreshActiveShelf(now);
                        } else if (route_ != "home") {
                            enterRoute("home");
                            refreshActiveShelf(now);
                            topBarFocused_ = true;
                            topBarFocusId_ = std::string(ui::kTopBarHomeId);
                            invalidateChrome();
                        } else if (!exitConfirmed_) {
                            // Home is the landing route: Back opens the native
                            // Exit confirmation instead of trapping the viewer.
                            exitConfirm_ = std::make_unique<ui::ExitConfirm>(now);
                            publishPresentedInteraction(true);
                        }
                        break;
                    case ui::HomeScreen::Result::Kind::None:
                        prefetchHomeArtwork();
                        break;
                }
                invalidateChrome();
                finishCommand(cmd.id, CommandResult::State::Applied, {}, routeGeneration_);
                return;
            }
            if (route_ == "search" && searchScreen_) {
                const ui::SearchScreen::Result r = searchScreen_->handleKey(cmd.key, now);
                if (r.kind == ui::SearchScreen::Result::Kind::None) syncEtherSearch();
                switch (r.kind) {
                    case ui::SearchScreen::Result::Kind::Open:
                        openSearchResult(r.key, now);
                        break;
                    case ui::SearchScreen::Result::Kind::Back:
                        if (pendingPlay_) {
                            SILO_EVENT(EventCode::UiOpenCancelled,
                                       {.routeBefore = routeIdOf(route_), .commandId = cmd.id});
                        }
                        invalidatePlayIntent();
                        enterRoute(searchReturnRoute_);
                        if (isRootRoute()) {
                            topBarFocused_ = searchReturnViaBar_;
                            if (topBarFocused_) topBarFocusId_ = searchReturnBarFocusId_;
                        }
                        invalidateChrome();
                        break;
                    case ui::SearchScreen::Result::Kind::VoiceInput:
                        imePanelRequested_ = true;
                        if (voiceInputHandler_) voiceInputHandler_();
                        break;
                    case ui::SearchScreen::Result::Kind::None:
                        break;
                }
                finishCommand(cmd.id, CommandResult::State::Applied, {}, routeGeneration_);
                return;
            }
            if (handleRootChromeKey(cmd.key, now)) {
                finishCommand(cmd.id, CommandResult::State::Applied, {}, routeGeneration_);
                return;
            }
            switch (sourcesScreen_->handleKey(cmd.key, now)) {
                case ui::SourcesScreen::Action::Back:
                    // Sources root Back returns to Home with its bookmark; a
                    // pending open must never start after Back.
                    if (pendingPlay_) {
                        SILO_EVENT(EventCode::UiOpenCancelled,
                                   {.routeBefore = routeIdOf(route_), .commandId = cmd.id});
                    }
                    invalidatePlayIntent();
                    backToHomeBookmark();
                    break;
                case ui::SourcesScreen::Action::AddSource:
                    addReturnRoute_ = "sources";
                    addReturnFocusId_ = std::string(ui::SourcesScreen::kAddRowId);
                    addScreen_ = std::make_unique<ui::AddSourceScreen>();
                    enterRoute("add-source");
                    break;
                case ui::SourcesScreen::Action::OpenSelected: {
                    // Open the focused row, never a stale model selection.
                    const int focused = sourcesScreen_->focusedIndex();
                    if (focused >= 0) sourcesModel_.select(focused);
                    if (const media::MediaSource* selected = sourcesModel_.selected()) {
                        invalidatePlayIntent();
                        stagePendingPlay(*selected, media::PlayIntent::PlayDefault,
                                         std::nullopt);
                        // The source category names the path taken; the link
                        // itself is a capability and never enters the recorder.
                        SILO_EVENT(EventCode::UiOpenPending,
                                   {.routeBefore = routeIdOf(route_),
                                    .commandId = cmd.id,
                                    .a = static_cast<std::int64_t>(
                                        sourceCategoryOf(selected->type))});
                    }
                    break;
                }
                case ui::SourcesScreen::Action::Retry: {
                    // Confirm against the latest committed snapshot by stable
                    // source id; a vanished row is closed/refused, not retried
                    // against whichever source now occupies its old index.
                    const std::string targetId = sourcesScreen_->recoverySourceId();
                    if (findSourceById(sourcesModel_.sources(), targetId) == nullptr) {
                        sourcesScreen_->closeRecovery(now);
                        sourcesScreen_->setStatus("Source is no longer saved");
                        homeStatus_ = sourcesScreen_->status();
                        refreshHome(now);
                        finishCommand(cmd.id, CommandResult::State::Rejected,
                                      "source is no longer saved", routeGeneration_);
                        return;
                    }
                    admitReload(cmd.id, targetId);
                    return;
                }
                case ui::SourcesScreen::Action::Remove: {
                    // The armed confirmation targets one stable source id. Keep
                    // the confirmation until the store answers; confirm against
                    // the latest committed snapshot and refuse if it vanished.
                    const std::string targetId = sourcesScreen_->recoverySourceId();
                    if (findSourceById(sourcesModel_.sources(), targetId) == nullptr) {
                        sourcesScreen_->closeRecovery(now);
                        sourcesScreen_->setStatus("Source is no longer saved");
                        homeStatus_ = sourcesScreen_->status();
                        refreshHome(now);
                        finishCommand(cmd.id, CommandResult::State::Rejected,
                                      "source is no longer saved", routeGeneration_);
                        return;
                    }
                    PendingSource pending;
                    pending.commandId = cmd.id;
                    pending.after = PendingSource::After::SettleRemoval;
                    pending.targetSourceId = targetId;
                    admitSource(CommandOp::RemoveSource, targetId, std::move(pending));
                    return;
                }
                case ui::SourcesScreen::Action::None:
                    break;
            }
            invalidateChrome();
            finishCommand(cmd.id, CommandResult::State::Applied, {}, routeGeneration_);
            return;
        }
        case CommandOp::OpenSource: {
            // Opening is applied or refused here; playback itself is later and
            // is only ever reported by the attempt's own evidence.
            if (openSavedSource(cmd.uri)) {
                finishCommand(cmd.id, CommandResult::State::Applied, {}, routeGeneration_);
            } else {
                finishCommand(cmd.id, CommandResult::State::Rejected,
                              "not a saved, available source", routeGeneration_);
            }
            return;
        }
        case CommandOp::AddSource: {
            PendingSource pending;
            pending.commandId = cmd.id;
            pending.focusSourceId = sourceIdForUri(cmd.uri);
            admitSource(CommandOp::AddSource, cmd.uri, std::move(pending));
            return;
        }
        case CommandOp::RemoveSource: {
            const media::MediaSource* target = findSourceByKey(sourcesModel_.sources(), cmd.uri);
            if (target == nullptr) {
                const std::string reason =
                    "no such source: " + media::redactText(cmd.uri);
                sourcesScreen_->setStatus(reason);
                homeStatus_ = reason;
                refreshHome(now);
                finishCommand(cmd.id, CommandResult::State::Rejected, reason,
                              routeGeneration_);
                return;
            }
            const std::string targetId = sourceStableId(*target);
            PendingSource pending;
            pending.commandId = cmd.id;
            pending.targetSourceId = targetId;
            admitSource(CommandOp::RemoveSource, targetId, std::move(pending));
            return;
        }
    }
}

bool ShellRuntime::enqueue(ui::RemoteKey key) {
    std::string error;
    return submit(CommandOp::Key, key, {}, error) != 0;
}

void ShellRuntime::step(ui::FrameTime now) {
    if (closing_.load()) return; // no work is admitted or applied during close
    // A new presented frame: the same OK/Back control may be activated again
    // once the viewer has seen the resulting frame; within one input batch it
    // is never repeated.
    lastActivationKey_ = -1;
    // A source mutation's result is the store's, not this thread's guess: adopt
    // whatever the worker committed before this frame's commands run.
    adoptSourceCommits(now);
    applyEtherSettingsSaveUpdates(now);
    applyAuthFlowUpdates(now);
    applyCatalogueUpdates(now);
    // Bounded per-frame work. Each command leaves the queue under the mutex and
    // is applied without it (callbacks may call back into the runtime); work
    // submitted meanwhile lands behind the unapplied remainder, so FIFO holds.
    for (int applied = 0; applied < kMaxCommandsPerFrame; ++applied) {
        Command cmd;
        {
            std::lock_guard<std::mutex> lock(commandMutex_);
            if (commands_.empty()) {
                // No input this frame: still refresh the published interaction
                // snapshot if model/session updates changed what is presented.
                break;
            }
            cmd = std::move(commands_.front());
            commands_.pop_front();
            applyingId_ = cmd.id; // stays Pending until it finishes
        }
        // Admission and application are separate facts: the delay between them
        // is what a "Back felt slow" report is actually about.
        applyStartNs_ = steadyNsNow();
        applyQueueDelayUs_ = (applyStartNs_ - cmd.admittedNs) / 1000;
        SILO_EVENT(EventCode::CommandApplyStarted,
                   {.commandId = cmd.id, .a = applyQueueDelayUs_});
        applyCommand(cmd, now);
        std::lock_guard<std::mutex> lock(commandMutex_);
        applyingId_ = 0;
    }
    publishPresentedInteraction();
}

void ShellRuntime::setPlayerDiagnostics(PlayerDiagnostics diagnostics) {
    diagnostics_ = std::move(diagnostics);
}

void ShellRuntime::setPipelineStats(const player::PipelineStats& stats) { stats_ = stats; }

debugapi::State ShellRuntime::snapshot(std::uint64_t frames, std::uint64_t presentErrors,
                                       bool includePlayer, bool includeElements) {
    debugapi::State s;
    s.route = route_;
    s.state = route_;
    s.focusedElement = focusedId();
    if (exitConfirm_) {
        s.ui.topLayer = "exit-confirm";
        s.ui.topLayerFocus = exitConfirm_->focusedId();
    } else if (homeContextMenu_) {
        s.ui.topLayer = "cw-menu";
        s.ui.topLayerFocus = homeContextMenu_->focusedId();
    } else if (detailVersionMenu_) {
        s.ui.topLayer = "ver-menu";
        s.ui.topLayerFocus = detailVersionMenu_->focusedId();
    } else {
        s.ui.topLayer = "none";
        s.ui.topLayerFocus.clear();
    }
    // The rails actually drawn on Home, in screen order; no other route has
    // rails, so it publishes none rather than a stale list.
    if (route_ == "home" && homeScreen_) s.rails = homeScreen_->visibleRailIds();
    s.width = 1920;
    s.height = 1080;
    s.frames = frames;
    s.presentErrors = presentErrors;
    if (includeElements) debugapi::appendElementTree(root(), s.elements);
    if (includePlayer) s.player = playerSnapshotJson(stats_, diagnostics_);
    if (includePlayer && catalogue_) {
        try {
            nlohmann::json player = nlohmann::json::parse(s.player);
            if (!player.is_object()) player = nlohmann::json::object();
            const ether::CatalogueStatus status = catalogue_->status();
            nlohmann::json node{
                {"state", ether::catalogueStateName(status.state)},
                {"reasonCode", status.reasonCode},
                {"reason", status.reason},
                {"count", status.count},
                {"scopeKey", status.scope.key()},
            };
            const char* saveState = "idle";
            switch (settingsSaveState_) {
                case EtherSettingsSaveState::Idle: saveState = "idle"; break;
                case EtherSettingsSaveState::Saving: saveState = "saving"; break;
                case EtherSettingsSaveState::Saved: saveState = "saved"; break;
                case EtherSettingsSaveState::Failed: saveState = "failed"; break;
                case EtherSettingsSaveState::SessionOnly: saveState = "session-only"; break;
                case EtherSettingsSaveState::DurabilityUncertain:
                    saveState = "durability-uncertain"; break;
            }
            node["settingsSave"] = {{"state", saveState}, {"error", settingsSaveError_}};
            node["capabilities"] = {
                {"known", catalogue_->capabilitiesKnown()},
                {"directPlaySupported", catalogue_->directPlaySupported()},
                {"reason", status.capabilitiesReason}};
            if (!etherDetailContentId_.empty()) {
                node["detail"] = {{"contentId", etherDetailContentId_},
                                  {"state", ether::catalogueStateName(etherDetailState_)},
                                  {"reasonCode", etherDetailReasonCode_},
                                  {"reason", etherDetailReason_}};
            }
            if (pendingEtherGrant_) {
                node["directPlay"] = {
                    {"state", "pending"},
                    {"requestId", pendingEtherGrant_->requestId},
                    {"itemId", pendingEtherGrant_->itemId},
                    {"selection", pendingEtherGrant_->selection},
                    {"exactPinned", pendingEtherGrant_->exactPinned}};
            } else if (!etherGrantStatus_.empty()) {
                node["directPlay"] = {{"state", "refused"},
                                      {"reasonCode", etherGrantReasonCode_},
                                      {"detail", etherGrantStatus_}};
            } else if (etherGrantReasonCode_ == "ready") {
                node["directPlay"] = {{"state", "resolved"}};
            }
            player["catalogue"] = std::move(node);
            s.player = player.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
        } catch (const std::exception&) {
        }
    }
    // The last committed source mutation with its durability bit: a session-only
    // or uncertain change can never be read here as stored.
    s.sources.outcome = reportedSourceOutcome_ ? media::sourceOutcomeName(lastSourceOutcome_)
                                               : "none";
    s.sources.durable = reportedSourceOutcome_ && lastSourceOutcome_ == SourceOutcome::Applied;
    s.sources.count = static_cast<int>(sourcesModel_.sources().size());
    s.sources.selectedIndex = sourcesModel_.selectedIndex();
    s.sources.error = lastSourceError_;
    if (textEngine_ != nullptr && textEngine_->ready()) {
        s.font = debugapi::FontState{"freetype", std::nullopt};
    } else {
        // The baked bitmap font is the fallback, and the reason is published
        // instead of a silent substitution.
        const std::string reason =
            textEngine_ == nullptr
                ? std::string("no text engine")
                : (textEngine_->error().empty() ? std::string("font not loaded")
                                                : textEngine_->error());
        s.font = debugapi::FontState{"bitmap", reason};
    }
    return s;
}

} // namespace platform
