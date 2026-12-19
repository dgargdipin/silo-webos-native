#include "platform/shell_runtime.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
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
    append(version.resolution);
    if (version.hdr) append("HDR");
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
    const auto decimal = [](int64_t n, int64_t unit) {
        const auto tenth = (n % unit) * 10 / unit;
        return std::to_string(n / unit) + (tenth ? "." + std::to_string(tenth) : "");
    };
    if (version.fileSize >= 1'000'000'000)
        append(decimal(version.fileSize, 1'000'000'000) + " GB");
    else if (version.fileSize >= 1'000'000)
        append(decimal(version.fileSize, 1'000'000) + " MB");
    else if (version.fileSize > 0)
        append(std::to_string(version.fileSize) + " bytes");
    if (version.bitrateKbps > 0) append(decimal(version.bitrateKbps, 1000) + " Mbps");
    append(version.fileName);
    return label.empty() ? "Ether edition" : label;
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
    const std::string type = lowerAscii(section.sectionType);
    return type == "continue_watching" || type == "returning_shows";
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
    if (section.title.empty()) return fallback();
    const std::string lower = lowerAscii(section.title);
    if (lower == "continue watching" || lower == "continue_watching" ||
        lower == "returning shows" || lower == "returning_shows")
        return fallback();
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

std::uint64_t detailInteractionSignature(
    const ui::DetailModel& model,
    const std::optional<ShellRuntime::CheckpointEdition>& checkpointEdition) {
    std::uint64_t h = 1469598103934665603ULL;
    h = mixHash(h, hashText("item:" + model.itemId));
    h = mixHash(h, hashText("pref:" + model.preferredVersionId));
    h = mixHash(h, hashText("link:" + model.linkProblem));
    h = mixHash(h, model.checkpointNs.value_or(model.resumePositionNs));
    if (checkpointEdition) {
        h = mixHash(h, hashText(checkpointEdition->identity));
        h = mixHash(h, static_cast<std::uint64_t>(checkpointEdition->strength));
    }
    h = mixHash(h, model.versions.size());
    for (const ui::DetailVersion& version : model.versions) {
        h = mixHash(h, hashText("v:" + version.row.id));
        h = mixHash(h, version.row.available ? 1 : 0);
    }
    return h;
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
    if (route_ == "home") {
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
    else if (addScreen_) out.owner = "add-source";
    else if (route_ == "detail" && detailScreen_)
        out.owner = detailScreen_->versionsOpen() ? "detail-versions" : "detail";
    else if (route_ == "search" && searchScreen_) out.owner = "search";
    else if (route_ == "ether-settings" && etherSettingsScreen_) out.owner = "ether-settings";
    else if (route_ == "sources") out.owner = topBarFocused_ ? "topbar" : "sources";
    else if (route_ == "home") out.owner = topBarFocused_ ? "topbar" : "home";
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

void ShellRuntime::setEtherSession(ether::EtherSession session) {
    if (!catalogue_) catalogue_ = std::make_unique<ether::CatalogueService>();
    const std::string staleDetailId = etherDetailContentId_;
    const bool wasShowingEtherDetail =
        route_ == "detail" && detailScreen_ && !staleDetailId.empty() &&
        (detailItemId_ == staleDetailId || detailItemId_.rfind("ether-direct|", 0) == 0);
    cancelPendingEtherGrant();
    pendingPlay_.reset();
    cancelPendingEtherRenewals();
    etherGrantStatus_.clear();
    etherGrantReasonCode_.clear();
    etherSettings_ = session.settings();
    artworkTransport_ = session.transport();
    artwork_.configure(etherSettings_, artworkTransport_);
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
    if (route_ == "add-source" && addScreen_) return addScreen_->focusedId();
    if (route_ == "detail" && detailScreen_) return detailScreen_->focusedId();
    if (route_ == "search" && searchScreen_) return searchScreen_->focusedId();
    if (route_ == "ether-settings" && etherSettingsScreen_) return etherSettingsScreen_->focusedId();
    if (route_ == "sources") {
        if (topBarFocused_) return topBarFocusId_;
        return sourcesScreen_->focusedId();
    }
    if (route_ == "home") {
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
    const auto page = catalogue_ ? catalogue_->cachedHome() : std::nullopt;
    const auto scope = etherProfileScope();
    // Continue Watching: unfinished entries with an observed position, most
    // recent first (the library already orders by its last update). A watched
    // entry is retired from the rail, not merely drawn at 100%.
    if (library_) {
        for (const media::LibraryEntry& entry : library_->recent(library_->entries().size())) {
            if (entry.watched || entry.positionNs <= 0) continue;
            ui::HomeCard card;
            card.id = entry.id;
            if (const auto selector = etherSelectorForItem(entry.id)) {
                if (selector->scopeKey != scope) continue;
                card.title = etherEntryTitle(entry);
                if (page) {
                    for (const auto& section : page->sections) {
                        auto match = std::find_if(section.items.begin(), section.items.end(),
                            [&](const auto& item) { return item.contentId == selector->itemId; });
                        if (match == section.items.end()) continue;
                        card.backdropUrl = match->backdropUrl;
                        card.stillUrl = match->stillUrl;
                        card.overview = match->overview;
                        card.year = match->year;
                        card.runtimeMinutes = match->runtimeMinutes;
                        card.seriesLabel = match->seriesTitle;
                        if (!card.backdropUrl.empty()) break;
                    }
                }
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
    for (auto it = sourcesModel_.sources().rbegin(); it != sourcesModel_.sources().rend(); ++it) {
        ui::HomeCard card;
        card.id = it->uri;
        // The viewer's label, not the transport value: a signed link's name
        // parameter (or its basename) is what the card says.
        card.title = media::displayTitle(it->uri);
        if (!it->available) card.subtitle = "unavailable";
        model.recentlyAdded.push_back(std::move(card));
    }
    // Read-only Ether Home rows: preserve server section identity, label and
    // order; drop server watch-state rows (ruling 12) and never label a server
    // row Continue Watching. Deduplication is per row only (P0-4).
    model.etherStatus = catalogueStatusText();
    model.etherSaveStatus = etherSettingsSaveText();
    model.homeStatus = homeStatus_;
    if (catalogue_) {
        if (page) {
            for (const ether::HomeSection& section : page->sections) {
                if (droppedEtherSection(section)) continue;
                ui::HomeRow row;
                row.kind = ui::HomeRowKind::Ether;
                row.sectionId = section.id.empty() ? section.sectionType : section.id;
                if (row.sectionId.empty()) row.sectionId = "section";
                row.title = etherSectionTitle(section);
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
                    if (!item.seriesTitle.empty()) card.seriesLabel = item.seriesTitle;
                    if (item.seasonNumber > 0 && item.episodeNumber > 0) {
                        if (!card.seriesLabel.empty()) card.seriesLabel += " ";
                        card.seriesLabel += "S" + std::to_string(item.seasonNumber) + " E" +
                                            std::to_string(item.episodeNumber);
                    }
                    card.positionSeconds = static_cast<int>(item.positionSeconds);
                    card.durationSeconds = static_cast<int>(item.durationSeconds);
                    if (item.durationSeconds > 0 && item.positionSeconds > 0)
                        card.progressFraction = static_cast<float>(
                            item.positionSeconds / item.durationSeconds);
                    if (item.year > 0)
                        card.subtitle = std::to_string(item.year);
                    else if (!item.type.empty())
                        card.subtitle = item.type;
                    row.cards.push_back(std::move(card));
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
    if (!homeScreen_) return;
    const ui::HomeModel model = homeModel();
    const std::uint64_t signature = homeInteractionSignature(model);
    const bool topologyChanged = signature != homeInteractionSignature_;
    homeInteractionSignature_ = signature;
    homeScreen_->refresh(model, now);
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
    return route_ == "sources" ? std::string(ui::kTopBarSourcesId)
                               : std::string(ui::kTopBarHomeId);
}

ui::TopBarState ShellRuntime::topBarState() const {
    ui::TopBarState state;
    state.selectedTab = route_ == "sources" ? "sources" : "home";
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
    etherSettingsScreen_ = std::make_unique<ui::EtherSettingsScreen>(etherSettings_);
    enterRoute("ether-settings");
}

void ShellRuntime::applyEtherSettings(const ether::EtherSettings& submitted) {
    ether::EtherSettings next = etherSettings_;
    const ether::SettingsCheck previousCheck = ether::checkSettings(next);
    next.baseUrl = submitted.baseUrl;
    next.token = submitted.token;
    if (submitted.baseUrl.empty()) next.token.clear();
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
                                    std::optional<std::int64_t> checkpointNs,
                                    std::optional<CheckpointEdition> checkpointEdition) {
    PendingPlay pending;
    pending.source = source;
    pending.intent = intent;
    pending.checkpointNs = checkpointNs;
    pending.generation = playIntentGeneration_;
    pending.checkpointEdition = std::move(checkpointEdition);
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

void ShellRuntime::clearEtherDetailTracking() {
    etherDetailContentId_.clear();
    etherDetailState_ = ether::CatalogueState::Unconfigured;
    etherDetailReasonCode_ = "unconfigured";
    etherDetailReason_.clear();
    detailEtherFileIds_.clear();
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
                                  std::string(ui::kTopBarSourcesId),
                                  std::string(ui::kTopBarEtherId)};
    int current = 0;
    for (int i = 0; i < 4; ++i)
        if (barIds[i] == topBarFocusId_) current = i;
    if (topBarFocusId_.rfind("topbar-", 0) != 0) {
        topBarFocusId_ = selectedTabId();
        current = topBarFocusId_ == ui::kTopBarSearchId ? 0
                  : topBarFocusId_ == ui::kTopBarSourcesId ? 2
                  : topBarFocusId_ == ui::kTopBarEtherId   ? 3
                                                           : 1;
    }
    switch (key) {
        case ui::RemoteKey::Left:
            if (current > 0) topBarFocusId_ = barIds[current - 1];
            invalidateChrome();
            return true;
        case ui::RemoteKey::Right:
            if (current < 3) topBarFocusId_ = barIds[current + 1];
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
            } else if (route_ == "sources") {
                backToHomeBookmark();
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
            } else if (id == ui::kTopBarHomeId) {
                if (route_ != "home") enterRoute("home");
                topBarFocused_ = true;
                topBarFocusId_ = std::string(ui::kTopBarHomeId);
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
                            const std::string& type) {
            if (contentId.empty() || !seenEther.insert(contentId).second) return;
            ui::SearchItem item;
            item.key = "ether:" + contentId;
            item.title = title.empty() ? contentId : title;
            item.detail = std::string(ui::strings::kRemoteScope);
            if (year > 0) item.detail += " - " + std::to_string(year);
            if (!type.empty()) item.detail += " - " + type;
            items.push_back(std::move(item));
        };
        if (const std::optional<ether::HomePage> home = catalogue_->cachedHome()) {
            for (const ether::HomeSection& section : home->sections) {
                for (const ether::TitleCard& card : section.items) {
                    if (card.contentId.empty() || seenEther.count(card.contentId) != 0) continue;
                    std::string title = card.title;
                    int year = card.year;
                    std::string type = card.type;
                    if (const std::optional<ether::ItemDetail> detail =
                            catalogue_->cachedDetail(card.contentId)) {
                        if (!detail->title.empty()) title = detail->title;
                        if (detail->year > 0) year = detail->year;
                        if (!detail->type.empty()) type = detail->type;
                    }
                    addEther(card.contentId, title, year, type);
                }
            }
        }
        if (!etherDetailContentId_.empty()) {
            if (const std::optional<ether::ItemDetail> detail =
                    catalogue_->cachedDetail(etherDetailContentId_)) {
                addEther(detail->contentId.empty() ? etherDetailContentId_ : detail->contentId,
                         detail->title, detail->year, detail->type);
            }
        }
    }
    return items;
}

void ShellRuntime::refreshSearch() {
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

bool ShellRuntime::openDetailVersions(ui::FrameTime now) {
    if (route_ != "detail" || !detailScreen_) return false;
    if (detailScreen_->versionsOpen()) return true;
    invalidatePlayIntent();
    detailScreen_->openVersions(now);
    ++routeGeneration_;
    publishPresentedInteraction(true);
    return true;
}

bool ShellRuntime::openVersionsForSource(const std::string& sourceId, const std::string& uri,
                                         ui::FrameTime now) {
    invalidatePlayIntent();
    if (route_ == "detail" && detailScreen_ && (!uri.empty() || !sourceId.empty())) {
        for (const media::MediaSource& source : detailSources_) {
            if ((!sourceId.empty() && sourceStableId(source) == sourceId) ||
                (sourceId.empty() && !uri.empty() && source.uri == uri)) {
                return openDetailVersions(now);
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
    return openDetailVersions(now);
}

bool ShellRuntime::commitSearchText(std::string_view text, std::string& error) {
    if (!searchScreen_ || route_ != "search") {
        error = std::string(ui::strings::kSearchNotOpen);
        return false;
    }
    return searchScreen_->commitText(text, error);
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
            if (const std::optional<ether::ItemDetail> detail =
                    catalogue_->cachedDetail(selector->itemId))
                if (!detail->title.empty() && !isOpaqueEtherLabel(detail->title))
                    return detail->title;
            if (const std::optional<ether::HomePage> home = catalogue_->cachedHome()) {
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
        if (const std::optional<ether::ItemDetail> detail =
                catalogue_->cachedDetail(selector.itemId)) {
            if (!out.model.title.empty() && isOpaqueEtherLabel(out.model.title) &&
                !detail->title.empty())
                out.model.title = detail->title;
            int availableExplicit = 0;
            bool hasAutoRow = false;
            for (const ether::MediaVersion& v : detail->versions) {
                ui::DetailVersion version;
                version.row.id = "ether:" + selector.itemId + ":" + v.fileId;
                version.row.label = catalogueVersionLabel(v);
                if (v.autoSlot) {
                    version.row.id = "ether:auto";
                    version.row.label = "Auto (Ether chooses one release)";
                    version.row.available = true;
                    version.row.reason.clear();
                    hasAutoRow = true;
                } else if (v.placeholder || !ether::isExplicitFileOffer(v.fileId)) {
                    version.row.available = false;
                    version.row.reason = v.placeholder
                                             ? "ether_version_slot_unresolved"
                                             : (ether::isAutoPlaceholderFileId(v.fileId)
                                                    ? "ether_auto_placeholder_rejected"
                                                    : "ether_explicit_offer_required");
                } else {
                    version.row.available = true;
                    version.row.reason.clear();
                    ++availableExplicit;
                }
                out.model.versions.push_back(std::move(version));
                out.etherFileIds.push_back(v.autoSlot ? std::string{} : v.fileId);
                if (out.model.versions.back().row.available &&
                    !v.autoSlot && out.model.preferredVersionId.empty())
                    out.model.preferredVersionId = out.model.versions.back().row.id;
            }
            if (hasAutoRow && out.model.preferredVersionId.empty())
                out.model.preferredVersionId = "ether:auto";
            if (availableExplicit > 1 && !hasAutoRow) {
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
                return true;
            }
            if (entry && entry->positionNs > 0 && entry->durationNs > 0)
                out.model.progressFraction = static_cast<float>(entry->positionNs) /
                                             static_cast<float>(entry->durationNs);
            if (hasCheckpoint) {
                out.model.checkpointNs = entry->positionNs;
                out.checkpointEdition = CheckpointEdition{entry->id, entry->identityStrength};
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
            out.model.versionsLoading = true;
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
    auto attachArtwork = [&](const std::string& contentId) {
        if (const auto home = catalogue_->cachedHome()) {
            for (const auto& section : home->sections)
                for (const auto& card : section.items)
                    if (card.contentId == contentId) {
                        out.model.overview = card.overview;
                        out.model.backdropUrl = card.backdropUrl.empty() ? card.stillUrl : card.backdropUrl;
                        if (!out.model.backdropUrl.empty()) return;
                    }
        }
    };
    const media::LibraryEntry* entry = library_ ? library_->find(itemId) : nullptr;
    if (entry) {
        if (const std::optional<media::DirectPlaySelector> selector =
                etherSelectorForItem(entry->id)) {
            buildEtherDetail(itemId, *selector, entry, out);
            if (selector->scopeKey == etherProfileScope()) attachArtwork(selector->itemId);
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
            out.checkpointEdition = CheckpointEdition{entry->id, entry->identityStrength};
        }
        if (!linkProblem.empty()) out.model.linkProblem = linkProblem;
    } else {
        for (const media::MediaSource& source : sourcesModel_.sources())
            if (source.uri == itemId) saved = &source;
        if (!saved) {
            if (!isCatalogueItem(itemId)) return std::nullopt; // neither store knows this item
            out.model.itemId = itemId;
            attachArtwork(itemId);
            if (const std::optional<ether::ItemDetail> detail = catalogue_->cachedDetail(itemId))
                out.model.title = detail->title;
            if (out.model.title.empty()) {
                if (const std::optional<ether::HomePage> home = catalogue_->cachedHome()) {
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
            if (out.model.title.empty()) out.model.title = itemId;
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
                        out.checkpointEdition =
                            CheckpointEdition{matched->id, matched->identityStrength};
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
        if (const std::optional<ether::ItemDetail> detail = catalogue_->cachedDetail(itemId)) {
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
                    ui::DetailVersion version;
                    version.row.id = "ether:" + itemId + ":" + v.fileId;
                    version.row.label = catalogueVersionLabel(v);
                    if (v.autoSlot) {
                        version.row.id = "ether:auto";
                        version.row.label = "Auto (Ether chooses one release)";
                        version.row.available = true;
                        version.row.reason.clear();
                        hasAutoRow = true;
                    } else if (v.placeholder || !ether::isExplicitFileOffer(v.fileId)) {
                        version.row.available = false;
                        version.row.reason = v.placeholder
                                                 ? "ether_version_slot_unresolved"
                                                 : (ether::isAutoPlaceholderFileId(v.fileId)
                                                        ? "ether_auto_placeholder_rejected"
                                                        : "ether_explicit_offer_required");
                    } else {
                        version.row.available = true;
                        version.row.reason.clear();
                        ++availableExplicit;
                    }
                    out.model.versions.push_back(std::move(version));
                    out.etherFileIds.push_back(v.autoSlot ? std::string{} : v.fileId);
                    if (out.model.versions.back().row.available &&
                        !v.autoSlot && out.model.preferredVersionId.empty())
                        out.model.preferredVersionId = out.model.versions.back().row.id;
                }
                if (hasAutoRow && out.model.preferredVersionId.empty())
                    out.model.preferredVersionId = "ether:auto";
                // Auto is an explicit chooser row only when more than one
                // concrete playable version exists. Explicit rows stay exact;
                // Auto is never used to silently substitute another release.
                if (availableExplicit > 1 && !hasAutoRow) {
                    ui::DetailVersion autoVersion;
                    autoVersion.row.id = "ether:auto";
                    autoVersion.row.label = "Auto (Ether chooses one release)";
                    autoVersion.row.available = true;
                    autoVersion.row.reason.clear();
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
                }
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
                    if (!matched) {
                        for (std::size_t i = 0; i < out.etherFileIds.size(); ++i) {
                            if (out.etherFileIds[i] != pin->fileId) continue;
                            if (out.model.versions[i].row.available) {
                                out.model.preferredVersionId = out.model.versions[i].row.id;
                                matched = true;
                                break;
                            }
                        }
                    }
                    if (!matched) {
                        // The pinned edition is no longer offered exactly: fail
                        // closed to the versions list, never substitute another.
                        out.model.preferredVersionId.clear();
                        out.model.resumeLabel = "Pinned version unavailable";
                        out.model.resumePositionNs = 0;
                        out.model.checkpointNs.reset();
                        out.model.progressFraction.reset();
                    } else if (library_) {
                        if (const media::LibraryEntry* entry = library_->find(pin->identityKey())) {
                            if (resumeOfferable(*entry)) {
                                out.model.resumeLabel =
                                    std::string(ui::strings::kResumeFromPrefix) +
                                    timestampLabel(entry->positionNs);
                                out.model.resumePositionNs = entry->positionNs;
                                out.model.checkpointNs = entry->positionNs;
                                out.checkpointEdition =
                                    CheckpointEdition{entry->id, entry->identityStrength};
                                if (entry->durationNs > 0)
                                    out.model.progressFraction =
                                        static_cast<float>(entry->positionNs) /
                                        static_cast<float>(entry->durationNs);
                            }
                        }
                    }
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
                version.row.label = "Ether catalogue has no versions";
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
                out.model.versionsLoading = true;
                version.row.label = "Ether versions loading";
                version.row.reason = "loading";
            } else {
                version.row.label = "Ether versions unavailable";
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
    if (catalogue_->cachedDetail(itemId).has_value()) return true;
    if (const std::optional<ether::HomePage> home = catalogue_->cachedHome()) {
        for (const ether::HomeSection& section : home->sections)
            for (const ether::TitleCard& card : section.items)
                if (card.contentId == itemId) return true;
    }
    return itemId == etherDetailContentId_;
}

bool ShellRuntime::openDetail(const std::string& itemId, ui::FrameTime now) {
    if (!catalogue_) return false;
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
        if (catalogue_->cachedDetail(etherDetailContentId_).has_value()) {
            etherDetailState_ = ether::CatalogueState::Loaded;
            etherDetailReasonCode_ = "loaded";
            etherDetailReason_.clear();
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
    detailCheckpointEdition_ = std::move(built->checkpointEdition);
    detailInteractionSignature_ = detailInteractionSignature(built->model, detailCheckpointEdition_);
    detailReturnRoute_ = route_; // Home or Search: Back returns there
    detailScreen_ = std::make_unique<ui::DetailScreen>(built->model, now);
    if (!etherGrantStatus_.empty()) detailScreen_->setStatus(etherGrantStatus_);
    if (etherDetail && !catalogue_->cachedDetail(etherDetailContentId_).has_value()) {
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
            changed = true;
        } else if (result->kind == ether::CatalogueRequestKind::DirectPlay) {
            handleEtherGrantResult(*result, now, changed);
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
        refreshHome(now);
        refreshSearch();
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
        detailCheckpointEdition_.reset();
        ui::DetailModel gone;
        gone.itemId = detailItemId_;
        gone.title = media::displayTitle(detailItemId_);
        gone.linkProblem = "This title is no longer saved";
        detailScreen_->refresh(std::move(gone), now);
        if (route_ == "detail") publishPresentedInteraction(true);
        return;
    }
    detailVersions_ = built->model.versions;
    detailSources_ = std::move(built->sources);
    detailEtherFileIds_ = std::move(built->etherFileIds);
    detailCheckpointEdition_ = std::move(built->checkpointEdition);
    const std::uint64_t signature = detailInteractionSignature(built->model, detailCheckpointEdition_);
    const bool topologyChanged = signature != detailInteractionSignature_;
    detailInteractionSignature_ = signature;
    detailScreen_->refresh(std::move(built->model), now);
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
    // Resolve the cut attached to the selected checkpoint for both Resume and
    // Start Over. Neither a newer title-wide pin nor a reused offer id may
    // replace it, even when the subsequent playback position is zero.
    const bool useExact = media::isCheckpointIntent(intent);
    std::optional<media::DirectPlayPin> exact;
    if (useExact) {
        if (detailCheckpointEdition_) {
            const std::string& wanted = detailCheckpointEdition_->identity;
            if (const auto selector = etherSelectorForItem(wanted);
                selector && selector->itemId == itemId && selector->scopeKey == scopeKey) {
                if (const auto* selected = findPinForSelector(*selector))
                    exact = *selected;
            }
            if (!exact && mem && mem->identityKey() == wanted)
                exact = media::directPlayPinFromBinding(*mem);
        }
        if (!exact) {
            etherGrantReasonCode_ = "EDITION_UNAVAILABLE";
            etherGrantStatus_ = "Pinned version unavailable";
            if (detailScreen_) detailScreen_->setStatus(etherGrantStatus_);
            return false;
        }
    }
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
    if (const std::optional<ether::ItemDetail> detail = catalogue_->cachedDetail(itemId);
        detail.has_value()) {
        pending.title = detail->title;
    }
    for (std::size_t i = 0; i < detailVersions_.size() && i < detailEtherFileIds_.size(); ++i) {
        if (!fileId.empty() && detailEtherFileIds_[i] == fileId) {
            pending.versionLabel = detailVersions_[i].row.label;
            break;
        }
    }
    if (versionRowId == "ether:auto") pending.versionLabel = "Auto";
    uint64_t requestId = 0;
    if (useExact) {
        pending.checkpointEdition = detailCheckpointEdition_;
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
    if (autoPinned || media::isCheckpointIntent(intent))
        return requestEtherGrant(itemId, {}, versionRowId, intent, checkpointNs);
    invalidatePlayIntent();
    PendingEtherGrant pending;
    pending.itemId = itemId;
    pending.selection = "auto";
    pending.versionRowId = versionRowId;
    pending.versionLabel = "Auto";
    pending.generation = playIntentGeneration_;
    pending.intent = intent;
    pending.checkpointNs = checkpointNs;
    if (const std::optional<ether::ItemDetail> detail = catalogue_->cachedDetail(itemId);
        detail.has_value()) {
        pending.title = detail->title;
    }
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
        // Demand the same selection again at the grant boundary, before
        // staging an open or mutating the durable pin.
        if (pending.checkpointEdition &&
            binding.identityKey() != pending.checkpointEdition->identity) {
            etherGrantReasonCode_ = "EDITION_CHANGED";
            etherGrantStatus_ = "Direct play unavailable: this version changed";
            if (detailScreen_) detailScreen_->setStatus(etherGrantStatus_);
            return;
        }
        stagePendingPlay(source, pending.intent, pending.checkpointNs,
                         pending.checkpointEdition);
        etherPins_[catalogue_->scope().key() + "|" + pending.itemId] = binding;
        publishDirectPlayPin(binding, pending.title, pending.versionLabel);
        etherGrantStatus_.clear();
        etherGrantReasonCode_ = "ready";
        SILO_EVENT(EventCode::UiOpenPending,
                   {.routeBefore = routeIdOf(route_),
                    .a = static_cast<std::int64_t>(SourceCategory::Ether)});
    } else {
        etherGrantReasonCode_ = result.directPlayReasonCode.empty()
                                    ? std::string("DIRECT_PLAY_UNAVAILABLE")
                                    : result.directPlayReasonCode;
        etherGrantStatus_ = "Direct play unavailable: " + etherGrantReasonCode_;
        if (detailScreen_) detailScreen_->setStatus(etherGrantStatus_);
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
        if (const std::optional<ether::ItemDetail> detail =
                catalogue_->cachedDetail(prior.itemId);
            detail.has_value())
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
    if (const std::optional<ether::ItemDetail> detail =
            catalogue_->cachedDetail(current.itemId);
        detail.has_value()) {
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
        if (i < detailEtherFileIds_.size() && !detailEtherFileIds_[i].empty()) {
            // Ether catalogue row: resolve a grant off-frame; the ordinary
            // PlayerSession open only happens after a verified grant arrives.
            return requestEtherGrant(itemId, detailEtherFileIds_[i], versionId, intent,
                                     checkpointNs);
        }
        if (i >= detailSources_.size()) return false;
        if (sourceStableId(detailSources_[i]) != versionId) return false;
        invalidatePlayIntent();
        stagePendingPlay(detailSources_[i], intent, checkpointNs,
                         media::isCheckpointIntent(intent) ? detailCheckpointEdition_
                                                           : std::nullopt);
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
    if (isRootRoute()) {
        return [this, now](std::string_view id) {
            if (id.rfind("topbar-", 0) == 0) {
                if (topBarFocused_ && id == topBarFocusId_ && !ui::theme::reducedMotion())
                    return ui::FocusPose{ui::theme::kFocusScale, 4.0f, 4.0f};
                return ui::FocusPose{};
            }
            if (route_ == "home") return homeScreen_->pose(id, now);
            return sourcesScreen_->pose(id, now);
        };
    }
    if (route_ == "detail")
        return [this, now](std::string_view id) { return detailScreen_->pose(id, now); };
    if (route_ == "add-source") return [](std::string_view) { return ui::FocusPose{}; };
    if (route_ == "search") return [](std::string_view) { return ui::FocusPose{}; };
    if (route_ == "ether-settings") return [](std::string_view) { return ui::FocusPose{}; };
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

ShellRuntime::RouteFrame ShellRuntime::paintFrame(ui::FrameTime now, ui::Rgb clear) {
    RouteFrame frame;
    // The clear comes first, exactly like the software paint list: a screen
    // route owns the whole canvas, a playback overlay never does.
    frame.rectangles.push_back(ui::PaintRect{{0, 0, ui::theme::kCanvasWidth,
                                              ui::theme::kCanvasHeight}, clear});
    ui::PaintContext context;
    context.focusedId = focusedId();
    context.engine = textEngine_;
    context.text = ui::theme::textPrimary();
    context.background = clear;
    const ui::PoseSource pose = poseFor(now);
    context.pose = &pose;
    artwork_.beginFrame();
    context.artwork = [this](std::string_view path, bool hero) {
        return artwork_.lookup(path, hero);
    };
    painter_.beginFrame();
    painter_.append(root(), context);
    const ui::UiFrame painted = painter_.finish();
    artwork_.endFrame();
    frame.rectangles.insert(frame.rectangles.end(), painted.rectangles.begin(),
                            painted.rectangles.end());
    frame.glyphs.assign(painted.glyphs.begin(), painted.glyphs.end());
    frame.textOk = painter_.textOk();
    frame.textError = painter_.textError();
    return frame;
}
void ShellRuntime::stopAcceptingCommands() { closing_.store(true); }

void ShellRuntime::requestNetworkStop() {
    closing_.store(true);
    artwork_.stop();
    if (catalogue_) catalogue_->requestStop();
    if (settingsWriter_) settingsWriter_->requestStop();
}

bool ShellRuntime::shutdownSettled() const {
    return artwork_.stopped() && (!catalogue_ || catalogue_->stopped()) &&
           (!settingsWriter_ || settingsWriter_->stopped());
}

bool ShellRuntime::joinShutdownIfStopped() {
    bool done = artwork_.stopped();
    if (catalogue_ && !catalogue_->joinIfStopped()) done = false;
    if (settingsWriter_ && !settingsWriter_->joinIfStopped()) done = false;
    return done;
}

std::uint64_t ShellRuntime::submit(CommandOp op, ui::RemoteKey key, const std::string& uri,
                                  std::string& error) {
    return submitInternal(op, key, uri, {}, false, error);
}

std::uint64_t ShellRuntime::submitText(std::string text, bool done, std::string& error) {
    constexpr std::size_t kMaxTextBytes = 2048;
    if (closing_.load()) {
        error = "application is closing";
        return 0;
    }
    if (text.size() > kMaxTextBytes) {
        error = "text too long";
        SILO_EVENT(EventCode::CommandRejected,
                   {.level = Level::Warn,
                    .a = static_cast<std::int64_t>(CommandOp::Text),
                    .b = static_cast<std::int64_t>(RejectReason::TextTooLong)});
        return 0;
    }
    return submitInternal(CommandOp::Text, ui::RemoteKey::Enter, {}, std::move(text), done,
                          error);
}

std::uint64_t ShellRuntime::submitInternal(CommandOp op, ui::RemoteKey key,
                                           const std::string& uri, std::string text,
                                           bool textDone, std::string& error) {
    constexpr std::size_t kMaxUriBytes = 2048;
    constexpr std::size_t kMaxCompletions = 256;
    if (closing_.load()) {
        error = "application is closing";
        return 0;
    }
    if (op != CommandOp::Text && uri.size() > kMaxUriBytes) {
        error = "source uri too long";
        SILO_EVENT(EventCode::CommandRejected,
                   {.level = Level::Warn,
                    .a = static_cast<std::int64_t>(op),
                    .b = static_cast<std::int64_t>(RejectReason::UriTooLong)});
        return 0;
    }
    if (op == CommandOp::Text && text.size() > 2048) {
        error = "text too long";
        SILO_EVENT(EventCode::CommandRejected,
                   {.level = Level::Warn,
                    .a = static_cast<std::int64_t>(op),
                    .b = static_cast<std::int64_t>(RejectReason::TextTooLong)});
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
    cmd.text = std::move(text);
    cmd.textDone = textDone;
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
    if (route_ != "home" && route_ != "sources") topBarFocused_ = false;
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
        case CommandOp::Text: {
            if (exitConfirm_ || playerInput_) {
                finishCommand(cmd.id, CommandResult::State::Rejected, "no active text input",
                              routeGeneration_);
                return;
            }
            std::string error;
            bool applied = false;
            if (route_ == "ether-settings" && etherSettingsScreen_) {
                applied = etherSettingsScreen_->commitText(cmd.text, cmd.textDone, error);
            } else if (addScreen_) {
                if (activeAddCommandId_ != 0) {
                    error = "source save is pending";
                } else {
                    applied = addScreen_->commitText(cmd.text, cmd.textDone, error);
                }
            } else if (route_ == "search" && searchScreen_) {
                applied = searchScreen_->commitText(cmd.text, error);
            } else {
                error = "no active text input";
            }
            if (applied) {
                finishCommand(cmd.id, CommandResult::State::Applied, {}, routeGeneration_);
            } else {
                finishCommand(cmd.id, CommandResult::State::Rejected,
                              error.empty() ? std::string("text not applied") : error,
                              routeGeneration_);
            }
            return;
        }
        case CommandOp::Key: {
            const bool activation = cmd.key == ui::RemoteKey::Enter ||
                                    cmd.key == ui::RemoteKey::Back ||
                                    cmd.key == ui::RemoteKey::LongPress;
            const int activationCode = cmd.key == ui::RemoteKey::Enter ? 0 : (activation ? 1 : -1);
            const auto guardShellActivation = [&]() -> bool {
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
                } else if (r.kind == ui::EtherSettingsScreen::Result::Kind::Cancel) {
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
                    case ui::DetailScreen::Result::Kind::OpenVersions:
                    case ui::DetailScreen::Result::Kind::CloseVersions:
                        if (pendingEtherGrant_) {
                            etherGrantStatus_.clear();
                            etherGrantReasonCode_.clear();
                            detailScreen_->setStatus({});
                        }
                        invalidatePlayIntent();
                        ++routeGeneration_; // do not feed keys queued for the previous surface
                        publishPresentedInteraction(true);
                        break;
                    case ui::DetailScreen::Result::Kind::Back:
                        invalidatePlayIntent();
                        cancelEtherDetailRequest();
                        clearEtherDetailTracking();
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
            if (route_ == "home" && homeScreen_) {
                if (handleRootChromeKey(cmd.key, now)) {
                    finishCommand(cmd.id, CommandResult::State::Applied, {}, routeGeneration_);
                    return;
                }
                const ui::HomeScreen::Result r = homeScreen_->handleKey(cmd.key, now);
                switch (r.kind) {
                    case ui::HomeScreen::Result::Kind::Open:
                        if (!openDetail(r.id, now))
                            sourcesScreen_->setStatus("That title is no longer saved");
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
                        // Home is the landing route: Back opens the native
                        // Exit confirmation instead of trapping the viewer.
                        if (!exitConfirmed_) {
                            exitConfirm_ = std::make_unique<ui::ExitConfirm>(now);
                            publishPresentedInteraction(true);
                        }
                        break;
                    case ui::HomeScreen::Result::Kind::None:
                        break;
                }
                invalidateChrome();
                finishCommand(cmd.id, CommandResult::State::Applied, {}, routeGeneration_);
                return;
            }
            if (route_ == "search" && searchScreen_) {
                const ui::SearchScreen::Result r = searchScreen_->handleKey(cmd.key, now);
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
                                       bool includePlayer) {
    debugapi::State s;
    s.route = route_;
    s.state = route_;
    s.focusedElement = focusedId();
    if (exitConfirm_) {
        s.ui.topLayer = "exit-confirm";
        s.ui.topLayerFocus = exitConfirm_->focusedId();
    } else if (route_ == "detail" && detailScreen_ && detailScreen_->versionsOpen()) {
        s.ui.topLayer = "detail-versions";
        s.ui.topLayerFocus = detailScreen_->focusedId();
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
    debugapi::appendElementTree(root(), s.elements);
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
                {"directPlaySupported", catalogue_->directPlaySupported()}};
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
