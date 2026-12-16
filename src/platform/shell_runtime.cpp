#include "platform/shell_runtime.hpp"

#include <algorithm>
#include <cstdio>
#include <set>

#include <nlohmann/json.hpp>

#include "media/media_source.hpp"
#include "media/redact.hpp"
#include "platform/diagnostics.hpp"
#include "ui/element.hpp"
#include "ui/exit_confirm.hpp"
#include "ui/layout.hpp"
#include "ui/theme.hpp"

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

// The saved model's exact identity for one version: its own version id when it
// carries one, otherwise the identity observed for its bytes, otherwise the
// delivery path it was saved as.
std::string versionIdentity(const media::MediaSource& source) {
    if (!source.versionId.empty()) return source.versionId;
    if (!source.resourceIdentity.empty()) return source.resourceIdentity;
    return source.uri;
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
        if (!label.empty()) label += " ";
        label += part;
    };
    append(version.resolution);
    std::string codecs = version.videoCodec;
    if (!version.audioCodec.empty()) {
        if (!codecs.empty()) codecs += "/";
        codecs += version.audioCodec;
    }
    append(codecs);
    if (version.hdr) append("HDR");
    append(version.container);
    if (version.durationSeconds > 0) append(std::to_string(version.durationSeconds) + "s");
    if (version.fileSize > 0) append(std::to_string(version.fileSize) + " bytes");
    if (version.bitrateKbps > 0) append(std::to_string(version.bitrateKbps) + " kbps");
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
const std::string kHomeSearchFocusedId = "home-search";
const std::string kHomeEtherSettingsFocusedId = "home-ether-settings";
constexpr std::string_view kHomeEtherPrefix = "home-ether-";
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
    sourcesScreen_ = std::make_unique<ui::SourcesScreen>(sourcesModel_, now);
    searchScreen_ = std::make_unique<ui::SearchScreen>(searchItems(), now);
    rebuildHomeRoot();
}

void ShellRuntime::setEtherSession(ether::EtherSession session) {
    if (!catalogue_) catalogue_ = std::make_unique<ether::CatalogueService>();
    etherSettings_ = session.settings();
    catalogue_->applySession(std::move(session));
    lastCatalogueRevision_ = 0; // force the next step/frame to rebuild
    const ui::FrameTime now = std::chrono::steady_clock::now();
    refreshHome(now);
    if (detailScreen_) refreshDetail(now);
}

void ShellRuntime::setEtherSettingsSink(
    std::function<void(const ether::EtherSettings&)> sink) {
    etherSettingsSink_ = std::move(sink);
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
    if (route_ == "sources") return sourcesScreen_->root();
    return homeRoot_.id.empty() ? homeScreen_->root() : homeRoot_;
}

std::string ShellRuntime::homeFocusedId() const {
    if (homeEtherSettingsFocused_) return kHomeEtherSettingsFocusedId;
    if (homeSearchFocused_) return kHomeSearchFocusedId;
    if (homeEtherFocused_ && homeEtherIndex_ >= 0 &&
        homeEtherIndex_ < static_cast<int>(homeEtherCards_.size()))
        return std::string(kHomeEtherPrefix) + std::to_string(homeEtherIndex_);
    return homeScreen_->focusedId();
}

const std::string& ShellRuntime::activeFocusedId() const {
    if (exitConfirm_) return exitConfirm_->focusedId();
    if (route_ == "add-source" && addScreen_) return addScreen_->focusedId();
    if (route_ == "detail" && detailScreen_) return detailScreen_->focusedId();
    if (route_ == "search" && searchScreen_) return searchScreen_->focusedId();
    if (route_ == "ether-settings" && etherSettingsScreen_) return etherSettingsScreen_->focusedId();
    if (route_ == "sources") return sourcesScreen_->focusedId();
    if (route_ == "home") {
        // Dynamic Home entries keep their own stable ids; a static string is
        // returned through a small per-runtime cache below.
        static thread_local std::string cached;
        cached = homeFocusedId();
        return cached;
    }
    return homeScreen_->focusedId();
}

const ui::Element& ShellRuntime::root() const { return activeRoot(); }

const std::string& ShellRuntime::focusedId() const { return activeFocusedId(); }

void ShellRuntime::setLibrary(std::shared_ptr<const media::LibraryStore> library) {
    if (library_ == library) return;
    const bool first = !library_;
    library_ = std::move(library);
    const ui::FrameTime now = std::chrono::steady_clock::now();
    // The first committed library is the app's landing state: rebuild Home so
    // Continue Watching leads. Later updates keep the card the viewer is on.
    if (first) {
        homeScreen_ = std::make_unique<ui::HomeScreen>(homeModel(), now);
        rebuildHomeRoot();
    } else {
        refreshHome(now);
    }
    refreshDetail(now);
    refreshSearch();
}

void ShellRuntime::setProbeSummary(ProbeSummary summary) {
    probeSummary_ = std::move(summary);
    refreshDetail(std::chrono::steady_clock::now());
}

ui::HomeModel ShellRuntime::homeModel() const {
    ui::HomeModel model;
    // Continue Watching: unfinished entries with an observed position, most
    // recent first (the library already orders by its last update). A watched
    // entry is retired from the rail, not merely drawn at 100%.
    if (library_) {
        for (const media::LibraryEntry& entry : library_->recent(kMaxContinueWatching)) {
            if (entry.watched || entry.positionNs <= 0) continue;
            ui::HomeCard card;
            card.id = entry.id;
            card.title = entry.title.empty() ? media::redactUri(entry.sourceUri) : entry.title;
            card.subtitle = timestampLabel(entry.positionNs);
            if (entry.durationNs > 0)
                card.progressFraction =
                    static_cast<float>(entry.positionNs) / static_cast<float>(entry.durationNs);
            model.continueWatching.push_back(std::move(card));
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
    // No rail is built from rank: the saved model carries no ranking and the
    // catalogue is not connected, so a "Top 10" would be a made-up order.
    return model;
}

void ShellRuntime::refreshHome(ui::FrameTime now) {
    if (!homeScreen_) return;
    homeScreen_->refresh(homeModel(), now);
    rebuildHomeRoot();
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

void ShellRuntime::rebuildHomeRoot() {
    if (!homeScreen_) return;
    homeRoot_ = homeScreen_->root();
    homeEtherCards_.clear();
    if (catalogue_) {
        if (const std::optional<ether::HomePage> page = catalogue_->cachedHome()) {
            std::set<std::string> seen;
            for (const ether::HomeSection& section : page->sections) {
                for (const ether::TitleCard& item : section.items) {
                    if (item.contentId.empty() || !seen.insert(item.contentId).second) continue;
                    ui::HomeCard card;
                    card.id = item.contentId;
                    card.title = item.title;
                    if (item.year > 0) card.subtitle = std::to_string(item.year);
                    if (!item.type.empty()) {
                        if (!card.subtitle.empty()) card.subtitle += " ";
                        card.subtitle += item.type;
                    }
                    homeEtherCards_.push_back(std::move(card));
                }
            }
        }
    }
    if (homeEtherFocused_ && homeEtherCards_.empty()) homeEtherFocused_ = false;
    if (homeEtherIndex_ >= static_cast<int>(homeEtherCards_.size()))
        homeEtherIndex_ = std::max(0, static_cast<int>(homeEtherCards_.size()) - 1);

    if (ui::Element* hero = ui::findElement(homeRoot_, "home-hero")) {
        ui::Element row;
        row.id = "home-search-row";
        row.style.flow = ui::Flow::Row;
        row.style.height = ui::AxisSize{144};
        ui::Element spacer;
        spacer.id = "home-search-spacer";
        spacer.style.height = ui::AxisSize{144};
        row.children.push_back(std::move(spacer));
        ui::Element search;
        search.type = ui::ElementType::Button;
        search.id = "home-search";
        search.text = "Search";
        search.focusable = true;
        search.style.width = ui::AxisSize{208};
        search.style.height = ui::AxisSize{144};
        row.children.push_back(std::move(search));
        ui::Element etherButton;
        etherButton.type = ui::ElementType::Button;
        etherButton.id = "home-ether-settings";
        etherButton.text = "Ether";
        etherButton.focusable = true;
        etherButton.style.width = ui::AxisSize{208};
        etherButton.style.height = ui::AxisSize{144};
        row.children.push_back(std::move(etherButton));
        hero->children.push_back(std::move(row));
    }

    // The read-only Ether catalogue: a status line in every state and a rail
    // of its titles when loaded. It is always additive to the local links.
    ui::Element section;
    section.id = "home-ether-section";
    section.style.flow = ui::Flow::Column;
    section.style.gap = 8;
    ui::Element status;
    status.type = ui::ElementType::Label;
    status.id = "home-ether-status";
    status.text = catalogueStatusText();
    status.style.height = ui::AxisSize{32};
    section.children.push_back(std::move(status));
    if (!homeEtherCards_.empty()) {
        ui::Element rail;
        rail.id = "home-ether-rail";
        rail.style.flow = ui::Flow::Column;
        rail.style.gap = 8;
        rail.style.height = ui::AxisSize{280};
        ui::Element title;
        title.type = ui::ElementType::Label;
        title.id = "home-ether-title";
        title.text = "Ether catalogue";
        title.style.height = ui::AxisSize{32};
        rail.children.push_back(std::move(title));
        ui::Element cards;
        cards.id = "home-ether-cards";
        cards.style.flow = ui::Flow::Row;
        cards.style.gap = 24;
        cards.style.height = ui::AxisSize{240};
        cards.style.clipChildren = true;
        for (std::size_t i = 0; i < homeEtherCards_.size() && i < 7; ++i) {
            const ui::HomeCard& card = homeEtherCards_[i];
            ui::Element button;
            button.type = ui::ElementType::Button;
            button.id = std::string(kHomeEtherPrefix) + std::to_string(i);
            button.text = card.title;
            button.focusable = true;
            button.style.width = ui::AxisSize{200};
            button.style.height = ui::AxisSize{240};
            button.style.flow = ui::Flow::Column;
            button.style.padding = ui::Insets{0, 168, 0, 0};
            button.style.gap = 4;
            if (!card.subtitle.empty()) {
                ui::Element sub;
                sub.type = ui::ElementType::Label;
                sub.id = button.id + "-subtitle";
                sub.text = card.subtitle;
                sub.style.height = ui::AxisSize{24};
                button.children.push_back(std::move(sub));
            }
            cards.children.push_back(std::move(button));
        }
        rail.children.push_back(std::move(cards));
        section.children.push_back(std::move(rail));
    }
    homeRoot_.children.push_back(std::move(section));
    ui::solveLayout(homeRoot_, ui::LayoutConstraints{1920, 1080});
}

bool ShellRuntime::isCatalogueFocused() const {
    return homeEtherFocused_ && homeEtherIndex_ >= 0 &&
           homeEtherIndex_ < static_cast<int>(homeEtherCards_.size());
}

void ShellRuntime::openEtherSettings() {
    if (route_ != "home") return;
    etherSettingsReturnRoute_ = route_;
    etherSettingsScreen_ = std::make_unique<ui::EtherSettingsScreen>(etherSettings_);
    enterRoute("ether-settings");
}

void ShellRuntime::applyEtherSettings(const ether::EtherSettings& submitted) {
    ether::EtherSettings next = etherSettings_;
    next.baseUrl = submitted.baseUrl;
    next.token = submitted.token;
    if (submitted.baseUrl.empty()) next.token.clear();
    etherSettings_ = next;
    if (catalogue_) catalogue_->applySettings(etherSettings_);
    lastCatalogueRevision_ = 0;
    etherDetailRequestId_ = 0;
    etherDetailState_ = ether::CatalogueState::Unconfigured;
    etherDetailReasonCode_ = "unconfigured";
    etherDetailReason_.clear();
    if (etherSettingsSink_) etherSettingsSink_(etherSettings_);
    const ui::FrameTime now = std::chrono::steady_clock::now();
    refreshHome(now);
    if (detailScreen_) refreshDetail(now);
}

bool ShellRuntime::handleHomeKey(ui::RemoteKey key, ui::FrameTime now,
                                 ui::HomeScreen::Result& out) {
    (void)now;
    if (homeSearchFocused_) {
        switch (key) {
            case ui::RemoteKey::Enter:
                // HomeScreen keeps the card the viewer came from; leaving the
                // search card clears the overlay so Back restores that card.
                homeSearchFocused_ = false;
                openSearch();
                out = {};
                return true;
            case ui::RemoteKey::Right:
                homeSearchFocused_ = false;
                homeEtherSettingsFocused_ = true;
                out = {};
                return true;
            case ui::RemoteKey::Back:
            case ui::RemoteKey::Left:
                homeSearchFocused_ = false;
                out = {};
                return true;
            default:
                return true; // Up/Down clamp on the search card
        }
    }
    if (homeEtherSettingsFocused_) {
        switch (key) {
            case ui::RemoteKey::Enter:
                homeEtherSettingsFocused_ = false;
                openEtherSettings();
                out = {};
                return true;
            case ui::RemoteKey::Left:
                homeEtherSettingsFocused_ = false;
                homeSearchFocused_ = true;
                out = {};
                return true;
            case ui::RemoteKey::Back:
            case ui::RemoteKey::Right:
                homeEtherSettingsFocused_ = false;
                out = {};
                return true;
            default:
                return true;
        }
    }
    if (isCatalogueFocused()) {
        const int count = static_cast<int>(homeEtherCards_.size());
        switch (key) {
            case ui::RemoteKey::Left:
                if (homeEtherIndex_ > 0) --homeEtherIndex_;
                return true;
            case ui::RemoteKey::Right:
                if (homeEtherIndex_ + 1 < count) ++homeEtherIndex_;
                return true;
            case ui::RemoteKey::Enter:
                out = {ui::HomeScreen::Result::Kind::Open,
                       homeEtherCards_[homeEtherIndex_].id};
                return true;
            case ui::RemoteKey::Up:
            case ui::RemoteKey::Back:
                homeEtherFocused_ = false;
                out = {};
                return true;
            default:
                return true; // Down clamps on the bottom Ether rail
        }
    }
    const std::string& focus = homeScreen_->focusedId();
    if (focus == ui::HomeScreen::kAddCardId && key == ui::RemoteKey::Left) {
        homeSearchFocused_ = true; // one move from empty Home's focused Add card
        out = {};
        return true;
    }
    if (focus == ui::HomeScreen::kSourcesCardId && key == ui::RemoteKey::Down) {
        homeSearchFocused_ = true;
        out = {};
        return true;
    }
    if (focus == ui::HomeScreen::kSourcesCardId && key == ui::RemoteKey::Right) {
        homeEtherSettingsFocused_ = true;
        out = {};
        return true;
    }
    // Enter the Ether rail from the bottom of the non-Ether Home view only
    // when a catalogue title exists, so an empty/unconfigured Home behaves
    // exactly as before.
    if (!homeEtherCards_.empty() && key == ui::RemoteKey::Down) {
        const ui::HomeModel model = homeModel();
        const bool onAction = focus == ui::HomeScreen::kAddCardId ||
                              focus == ui::HomeScreen::kSourcesCardId;
        const bool atBottomRail =
            focus.rfind("home-ra-", 0) == 0 ||
            (model.recentlyAdded.empty() && focus.rfind("home-cw-", 0) == 0);
        const bool noRails = model.continueWatching.empty() && model.recentlyAdded.empty();
        if ((onAction && noRails) || atBottomRail) {
            homeEtherFocused_ = true;
            homeEtherIndex_ = 0;
            out = {};
            return true;
        }
    }
    return false;
}

std::vector<ui::SearchItem> ShellRuntime::searchItems() const {
    std::vector<ui::SearchItem> items;
    for (const media::MediaSource& source : sourcesModel_.sources()) {
        ui::SearchItem item;
        const std::string sourceId =
            source.sourceId.empty() ? media::sourceIdFor(source.uri) : source.sourceId;
        item.key = "source:" + sourceId;
        item.title = media::displayTitle(source.uri);
        item.detail = std::string("saved source - ") +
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
            ui::SearchItem item;
            item.key = "library:" + entry.id;
            item.title = entry.title.empty() ? media::displayTitle(entry.sourceUri) : entry.title;
            item.detail = "library";
            if (!entry.sourceUri.empty()) item.detail += " - " + media::redactUri(entry.sourceUri);
            if (entry.watched) item.detail += " - watched";
            items.push_back(std::move(item));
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
    if (route_ != "home" && route_ != "detail") return false;
    searchReturnRoute_ = route_;
    enterRoute("search");
    return true;
}

bool ShellRuntime::openVersionsForSource(const std::string& sourceId, const std::string& uri,
                                         ui::FrameTime now) {
    pendingOpen_.reset();
    const auto focusVersions = [this, now] {
        if (route_ != "detail" || !detailScreen_) return;
        // Landing on the primary Play action means Down reaches the version
        // list; if the viewer came from a version row focus is already there.
        if (detailScreen_->focusedId() == std::string(ui::DetailScreen::kPlayId))
            detailScreen_->handleKey(ui::RemoteKey::Down, now);
    };
    if (route_ == "detail" && detailScreen_ && !uri.empty()) {
        for (const media::MediaSource& source : detailSources_)
            if (source.uri == uri) {
                focusVersions();
                return true;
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
        if (itemId.empty())
            for (const media::LibraryEntry& entry : library_->entries()) {
                if (!uri.empty() && (entry.sourceUri == redacted || entry.sourceUri == uri)) {
                    itemId = entry.id;
                    break;
                }
            }
    }
    if (itemId.empty()) {
        for (const media::MediaSource& source : sourcesModel_.sources())
            if (!uri.empty() && source.uri == uri) {
                itemId = source.uri;
                break;
            }
    }
    if (itemId.empty() || !openDetail(itemId, now)) return false;
    focusVersions();
    return true;
}

bool ShellRuntime::commitSearchText(std::string_view text, std::string& error) {
    if (!searchScreen_ || route_ != "search") {
        error = "Search is not open";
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
                searchScreen_->setStatus("That source is unavailable");
                return false;
            }
            searchScreen_->setStatus("");
            return true;
        }
        searchScreen_->setStatus("That source is no longer saved");
        return false;
    }
    if (key.rfind("library:", 0) == 0) {
        const std::string itemId = key.substr(8);
        if (!openDetail(itemId, now)) {
            searchScreen_->setStatus("That title is no longer in the library");
            return false;
        }
        searchScreen_->setStatus("");
        return true;
    }
    return false;
}

std::optional<ShellRuntime::DetailBuild> ShellRuntime::buildDetail(
    const std::string& itemId) const {
    DetailBuild out;
    const media::LibraryEntry* entry = library_ ? library_->find(itemId) : nullptr;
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
                if (source.sourceId == entry->sourceId) { entryLink = &source; break; }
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
        // A resume point is offered only for a link that is still saved: the
        // position cannot be carried to a different release.
        if (!entry->watched && entry->positionNs > 0 && entryLink)
            out.model.resumeLabel = "Resume from " + timestampLabel(entry->positionNs);
        if (!linkProblem.empty()) out.model.linkProblem = linkProblem;
    } else {
        for (const media::MediaSource& source : sourcesModel_.sources())
            if (source.uri == itemId) saved = &source;
        if (!saved) {
            if (!isCatalogueItem(itemId)) return std::nullopt; // neither store knows this item
            out.model.itemId = itemId;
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
            // A saved source may already have progress recorded for its bytes.
            if (library_) {
                const std::string path = media::redactUri(saved->uri);
                for (const media::LibraryEntry& e : library_->entries()) {
                    if (e.sourceUri != path && e.sourceUri != saved->uri) continue;
                    if (e.positionNs <= 0 || e.watched) break;
                    if (e.durationNs > 0)
                        out.model.progressFraction =
                            static_cast<float>(e.positionNs) / static_cast<float>(e.durationNs);
                    out.model.resumeLabel = "Resume from " + timestampLabel(e.positionNs);
                    break;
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
        out.sources.push_back(source);
    };
    if (entry) {
        // Exactly the release this history belongs to. Not "every source that
        // looks like it": that is how a resume lands on the wrong film.
        if (entryLink) addVersion(*entryLink);
    } else if (saved) {
        addVersion(*saved);
    } else {
        // Catalogue entries are read-only metadata in this build: the contract
        // names file_id but no direct media URL, and a playback session is
        // prohibited (owner ruling 13). Every edition is listed with its own
        // facts and the explicit reason there is no Play action; only a single
        // exact edition is labelled available to try.
        if (const std::optional<ether::ItemDetail> detail = catalogue_->cachedDetail(itemId)) {
            const bool single = detail->versions.size() == 1;
            for (const ether::MediaVersion& v : detail->versions) {
                ui::DetailVersion version;
                version.row.id = "ether:" + itemId + ":" + v.fileId;
                version.row.label = catalogueVersionLabel(v);
                if (single) version.row.label += " (available to try)";
                version.row.available = false;
                version.row.reason = ether::kCataloguePlayReasonCode;
                out.model.versions.push_back(std::move(version));
            }
            if (out.model.versions.empty()) {
                ui::DetailVersion version;
                version.row.id = "ether:empty";
                version.row.label = "Ether catalogue has no versions";
                version.row.available = false;
                version.row.reason = "ether_catalogue_no_versions";
                out.model.versions.push_back(std::move(version));
            }
        } else {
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
    const bool catalogueItem = isCatalogueItem(itemId);
    if (catalogue_ && etherDetailRequestId_ != 0) {
        catalogue_->cancel(etherDetailRequestId_);
        etherDetailRequestId_ = 0;
    }
    if (catalogueItem) {
        etherDetailContentId_ = itemId;
        if (catalogue_->cachedDetail(itemId).has_value()) {
            etherDetailState_ = ether::CatalogueState::Loaded;
            etherDetailReasonCode_ = "loaded";
            etherDetailReason_.clear();
        } else {
            etherDetailState_ = ether::CatalogueState::Loading;
            etherDetailReasonCode_ = "loading";
            etherDetailReason_.clear();
        }
    } else {
        etherDetailContentId_.clear();
        etherDetailState_ = ether::CatalogueState::Unconfigured;
        etherDetailReasonCode_ = "unconfigured";
        etherDetailReason_.clear();
    }
    std::optional<DetailBuild> built = buildDetail(itemId);
    if (!built) return false;
    detailItemId_ = built->model.itemId;
    detailVersions_ = built->model.versions;
    detailSources_ = std::move(built->sources);
    detailReturnRoute_ = route_; // Home or Search: Back returns there
    detailScreen_ = std::make_unique<ui::DetailScreen>(built->model, now);
    if (catalogueItem && !catalogue_->cachedDetail(itemId).has_value()) {
        etherDetailRequestId_ = catalogue_->requestDetail(itemId);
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
    while (std::optional<ether::CatalogueResult> result = catalogue_->poll()) {
        if (result->scopeKey != currentScope) continue; // another scope never lands here
        if (result->kind == ether::CatalogueRequestKind::Detail) {
            if (result->contentId != etherDetailContentId_) continue;
            etherDetailState_ = result->state;
            etherDetailReasonCode_ = result->reasonCode;
            etherDetailReason_ = result->reason;
            changed = true;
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
        if (route_ == "detail" && detailScreen_ && !etherDetailContentId_.empty())
            refreshDetail(now);
    }
}

void ShellRuntime::refreshCatalogueViews(ui::FrameTime now) {
    refreshHome(now);
    if (route_ == "detail" && detailScreen_ && !etherDetailContentId_.empty())
        refreshDetail(now);
}

void ShellRuntime::refreshDetail(ui::FrameTime now) {
    if (!detailScreen_ || detailItemId_.empty()) return;
    std::optional<DetailBuild> built = buildDetail(detailItemId_);
    if (!built) return; // the item vanished from both stores: keep what is shown
    detailVersions_ = built->model.versions;
    detailSources_ = std::move(built->sources);
    detailScreen_->refresh(std::move(built->model), now);
}

bool ShellRuntime::openSavedSource(const std::string& uri) {
    for (const media::MediaSource& source : sourcesModel_.sources()) {
        if (source.uri != uri) continue;
        if (!source.available) return false;
        pendingOpen_ = source;
        SILO_EVENT(EventCode::UiOpenPending,
                   {.routeBefore = routeIdOf(route_),
                    .a = static_cast<std::int64_t>(sourceCategoryOf(source.type))});
        return true;
    }
    return false;
}

bool ShellRuntime::playVersion(const std::string& versionId) {
    for (std::size_t i = 0; i < detailVersions_.size() && i < detailSources_.size(); ++i) {
        if (detailVersions_[i].row.id != versionId) continue;
        if (!detailVersions_[i].row.available) return false;
        pendingOpen_ = detailSources_[i];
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
}

void ShellRuntime::admitSource(CommandOp op, std::string uri, std::uint64_t commandId,
                               int focusRow, PendingSource::After after) {
    const ui::FrameTime now = std::chrono::steady_clock::now();
    if (sourceStore_ == nullptr) {
        // No store bound: nothing can be written, so the change applies in
        // memory and every answer says session-only. This is the only path that
        // mutates the model here, and it touches no filesystem.
        media::SourcesModel next = sourcesModel_;
        std::string error;
        const bool ok = op == CommandOp::AddSource ? next.add(uri, error) : next.remove(uri);
        if (!ok) {
            if (error.empty()) error = "source is not registered";
            sourcesScreen_->setStatus(error);
            SILO_EVENT(EventCode::StateSourcesRejected, {.level = Level::Warn});
            finishCommand(commandId, CommandResult::State::Rejected, error, routeGeneration_);
            return;
        }
        adoptSourceCommit(media::SourceCommit{0, SourceOutcome::SessionOnly, kSessionOnlyReason,
                                             std::make_shared<const media::SourcesModel>(next)},
                          PendingSource{commandId, focusRow, after}, now);
        return;
    }
    // The worker performs the write; this thread only records which command the
    // answer belongs to.
    const std::uint64_t requestId =
        op == CommandOp::AddSource ? sourceStore_->addSource(std::move(uri))
                                   : sourceStore_->removeSource(std::move(uri));
    pendingSources_[requestId] = PendingSource{commandId, focusRow, after};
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

void ShellRuntime::admitReload(std::uint64_t commandId) {
    if (sourceStore_ == nullptr) {
        const std::string reason = "session only: no stored sources to re-probe";
        sourcesScreen_->setStatus(reason);
        finishCommand(commandId, CommandResult::State::Rejected, reason, routeGeneration_);
        return;
    }
    pendingSources_[sourceStore_->load()] =
        PendingSource{commandId, -1, PendingSource::After::SettleRecovery};
    markAwaitingStore(commandId);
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
    if (commit.sources) {
        // The visible list is the store's state, never a locally guessed one:
        // an uncertain commit carries the state the store was re-read to hold.
        sourcesModel_ = *commit.sources;
        sourcesScreen_->refresh(now);
        refreshHome(now);
        refreshSearch();
        if (pending.focusRow >= 0) sourcesScreen_->focusRow(pending.focusRow, now);
    }
    const std::int64_t count = static_cast<std::int64_t>(sourcesModel_.sources().size());
    switch (commit.outcome) {
        case SourceOutcome::Applied:
            sourcesScreen_->setStatus("");
            SILO_EVENT(EventCode::StateSourcesApplied, {.a = count});
            finishCommand(pending.commandId, CommandResult::State::Applied, {}, routeGeneration_);
            break;
        case SourceOutcome::SessionOnly:
            sourcesScreen_->setStatus(kSessionOnlyStatus);
            SILO_EVENT(EventCode::StateSourcesSessionOnly, {.a = count});
            finishCommand(pending.commandId, CommandResult::State::SessionOnly, commit.error,
                          routeGeneration_);
            break;
        case SourceOutcome::DurabilityUncertain:
            // The change may already be on disk, so the list keeps it and the
            // store refuses the next mutation until it is reconciled.
            sourcesScreen_->setStatus(commit.error);
            SILO_EVENT(EventCode::StateSourcesRejected, {.level = Level::Warn});
            finishCommand(pending.commandId, CommandResult::State::DurabilityUncertain,
                          commit.error, routeGeneration_);
            break;
        case SourceOutcome::Rejected:
            sourcesScreen_->setStatus(commit.error);
            SILO_EVENT(EventCode::StateSourcesRejected, {.level = Level::Warn});
            finishCommand(pending.commandId, CommandResult::State::Rejected, commit.error,
                          routeGeneration_);
            break;
    }
    if (pending.after == PendingSource::After::SettleRecovery &&
        commit.outcome != SourceOutcome::Rejected)
        settleRecovery();
}

void ShellRuntime::settleRecovery() {
    const int index = sourcesScreen_->recoveryIndex();
    const auto& sources = sourcesModel_.sources();
    if (index < 0 || index >= (int)sources.size()) {
        sourcesScreen_->closeRecovery(std::chrono::steady_clock::now());
        return;
    }
    if (sources[index].available) {
        sourcesScreen_->closeRecovery(std::chrono::steady_clock::now());
        sourcesScreen_->setStatus("");
        return;
    }
    sourcesScreen_->setStatus("Still unavailable: retry again or remove it");
}

void ShellRuntime::setSourceStatus(const std::string& text) {
    sourcesScreen_->setStatus(text);
    if (detailScreen_) detailScreen_->setStatus(text);
}

const std::string& ShellRuntime::sourceStatus() const { return sourcesScreen_->status(); }

// The focus pose of the route that owns the screen. The add screen paints its
// own focus visuals (its TextEntry already marks the caret), so it has none.
ui::PoseSource ShellRuntime::poseFor(ui::FrameTime now) const {
    if (exitConfirm_) {
        return [this, now](std::string_view id) { return exitConfirm_->pose(id, now); };
    }
    if (route_ == "home") {
        return [this, now](std::string_view id) {
            if (id == kHomeSearchFocusedId || id == kHomeEtherSettingsFocusedId ||
                id.rfind(kHomeEtherPrefix, 0) == 0)
                return ui::FocusPose{1.06f, 8.0f, 8.0f};
            return homeScreen_->pose(id, now);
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
    std::optional<media::MediaSource> out = pendingOpen_;
    pendingOpen_.reset();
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
    const ui::PoseSource pose = poseFor(now);
    context.pose = &pose;
    painter_.beginFrame();
    painter_.append(root(), context);
    const ui::UiFrame painted = painter_.finish();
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
    if (catalogue_) catalogue_->requestStop();
}

bool ShellRuntime::shutdownSettled() const {
    return !catalogue_ || catalogue_->stopped();
}

bool ShellRuntime::joinShutdownIfStopped() {
    return !catalogue_ || catalogue_->joinIfStopped();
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

void ShellRuntime::playerInputChanged() { ++routeGeneration_; }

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
        return;
    }
    if (state == CommandResult::State::Cancelled) {
        SILO_EVENT(EventCode::CommandCancelled,
                   {.routeAfter = routeIdOf(route_), .commandId = id, .a = applyUs});
        return;
    }
    SILO_EVENT(EventCode::CommandCompleted,
               {.routeAfter = routeIdOf(route_),
                .commandId = id,
                .a = applyQueueDelayUs_,
                .b = applyUs});
}

void ShellRuntime::enterRoute(std::string route) {
    if (route_ == route) return;
    const RouteId previous = routeIdOf(route_);
    route_ = std::move(route);
    ++routeGeneration_; // queued work for the old screen must not run here
    SILO_EVENT(EventCode::UiRouteChanged,
               {.routeBefore = previous,
                .routeAfter = routeIdOf(route_),
                .a = static_cast<std::int64_t>(routeGeneration_.load())});
}

void ShellRuntime::applyCommand(const Command& cmd, ui::FrameTime now) {
    if (cmd.routeGeneration != routeGeneration_) {
        finishCommand(cmd.id, CommandResult::State::Cancelled, "route changed",
                      routeGeneration_);
        return;
    }
    switch (cmd.op) {
        case CommandOp::Key: {
            // The Home Exit confirmation is modal over the landing route.
            if (exitConfirm_) {
                switch (exitConfirm_->handleKey(cmd.key, now)) {
                    case ui::ExitConfirm::Choice::Cancel:
                        exitConfirm_.reset();
                        break;
                    case ui::ExitConfirm::Choice::Confirm:
                        exitConfirm_.reset();
                        exitConfirmed_ = true;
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
            if (route_ == "ether-settings" && etherSettingsScreen_) {
                const ui::EtherSettingsScreen::Result r =
                    etherSettingsScreen_->handleKey(cmd.key, now);
                if (r.kind == ui::EtherSettingsScreen::Result::Kind::Submit) {
                    etherSettingsScreen_.reset();
                    applyEtherSettings(r.settings);
                    enterRoute(etherSettingsReturnRoute_);
                } else if (r.kind == ui::EtherSettingsScreen::Result::Kind::Cancel) {
                    etherSettingsScreen_.reset();
                    enterRoute(etherSettingsReturnRoute_);
                }
                finishCommand(cmd.id, CommandResult::State::Applied, {}, routeGeneration_);
                return;
            }
            if (addScreen_) {
                const ui::AddSourceScreen::Result r = addScreen_->handleKey(cmd.key, now);
                if (r.kind == ui::AddSourceScreen::Result::Kind::Submit) {
                    // Admission only: the store's committed answer finishes the
                    // command, which may land on a later frame.
                    const int focusRow = static_cast<int>(sourcesModel_.sources().size());
                    addScreen_.reset();
                    enterRoute(addReturnRoute_);
                    admitSource(CommandOp::AddSource, r.uri, cmd.id, focusRow);
                    return;
                }
                if (r.kind == ui::AddSourceScreen::Result::Kind::Cancel) {
                    addScreen_.reset();
                    enterRoute(addReturnRoute_);
                }
                finishCommand(cmd.id, CommandResult::State::Applied, {}, routeGeneration_);
                return;
            }
            if (route_ == "detail" && detailScreen_) {
                const ui::DetailScreen::Result r = detailScreen_->handleKey(cmd.key, now);
                switch (r.kind) {
                    case ui::DetailScreen::Result::Kind::Play:
                        // The row names the exact version: play that one or
                        // report the refusal, never a substitute.
                        if (!playVersion(r.versionId)) {
                            if (pendingOpen_) {
                                SILO_EVENT(EventCode::UiOpenCancelled,
                                           {.routeBefore = routeIdOf(route_),
                                            .commandId = cmd.id});
                            }
                            pendingOpen_.reset();
                            detailScreen_->setStatus("That version cannot play");
                        }
                        break;
                    case ui::DetailScreen::Result::Kind::Back:
                        pendingOpen_.reset();
                        if (catalogue_ && etherDetailRequestId_ != 0) {
                            catalogue_->cancel(etherDetailRequestId_);
                            etherDetailRequestId_ = 0;
                        }
                        enterRoute(detailReturnRoute_);
                        break;
                    case ui::DetailScreen::Result::Kind::None:
                        break;
                }
                finishCommand(cmd.id, CommandResult::State::Applied, {}, routeGeneration_);
                return;
            }
            if (route_ == "home" && homeScreen_) {
                ui::HomeScreen::Result r;
                if (!handleHomeKey(cmd.key, now, r)) r = homeScreen_->handleKey(cmd.key, now);
                switch (r.kind) {
                    case ui::HomeScreen::Result::Kind::Open:
                        if (!openDetail(r.id, now))
                            sourcesScreen_->setStatus("That title is no longer saved");
                        break;
                    case ui::HomeScreen::Result::Kind::AddSource:
                        addReturnRoute_ = "home";
                        addScreen_ = std::make_unique<ui::AddSourceScreen>();
                        enterRoute("add-source");
                        break;
                    case ui::HomeScreen::Result::Kind::Sources:
                        enterRoute("sources");
                        break;
                    case ui::HomeScreen::Result::Kind::Back:
                        // Home is the landing route: Back opens the native
                        // Exit confirmation instead of trapping the viewer.
                        if (!exitConfirmed_)
                            exitConfirm_ = std::make_unique<ui::ExitConfirm>(now);
                        break;
                    case ui::HomeScreen::Result::Kind::None:
                        break;
                }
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
                        if (pendingOpen_) {
                            SILO_EVENT(EventCode::UiOpenCancelled,
                                       {.routeBefore = routeIdOf(route_), .commandId = cmd.id});
                        }
                        pendingOpen_.reset();
                        enterRoute(searchReturnRoute_);
                        break;
                    case ui::SearchScreen::Result::Kind::None:
                        break;
                }
                finishCommand(cmd.id, CommandResult::State::Applied, {}, routeGeneration_);
                return;
            }
            switch (sourcesScreen_->handleKey(cmd.key, now)) {
                case ui::SourcesScreen::Action::Back:
                    // Back returns to Home, which is the route that opened the
                    // list. A pending open must never start after Back.
                    if (pendingOpen_) {
                        SILO_EVENT(EventCode::UiOpenCancelled,
                                   {.routeBefore = routeIdOf(route_), .commandId = cmd.id});
                    }
                    pendingOpen_.reset();
                    enterRoute("home");
                    break;
                case ui::SourcesScreen::Action::AddSource:
                    addReturnRoute_ = "sources";
                    addScreen_ = std::make_unique<ui::AddSourceScreen>();
                    enterRoute("add-source");
                    break;
                case ui::SourcesScreen::Action::OpenSelected: {
                    // Open the focused row, never a stale model selection.
                    const int focused = sourcesScreen_->focusedIndex();
                    if (focused >= 0) sourcesModel_.select(focused);
                    if (const media::MediaSource* selected = sourcesModel_.selected()) {
                        pendingOpen_ = *selected;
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
                    admitReload(cmd.id);
                    return;
                }
                case ui::SourcesScreen::Action::Remove: {
                    const int index = sourcesScreen_->recoveryIndex();
                    if (index < 0 || index >= (int)sourcesModel_.sources().size()) {
                        finishCommand(cmd.id, CommandResult::State::Rejected,
                                      "no recovery row", routeGeneration_);
                        return;
                    }
                    // The action set acted on one row: close it either way and
                    // let the store's answer finish the command.
                    const std::string uri = sourcesModel_.sources()[index].uri;
                    sourcesScreen_->closeRecovery(now);
                    admitSource(CommandOp::RemoveSource, uri, cmd.id);
                    return;
                }
                case ui::SourcesScreen::Action::None:
                    break;
            }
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
        case CommandOp::AddSource:
        case CommandOp::RemoveSource: {
            const int focusRow = cmd.op == CommandOp::AddSource
                                     ? static_cast<int>(sourcesModel_.sources().size())
                                     : -1;
            admitSource(cmd.op, cmd.uri, cmd.id, focusRow);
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
    // A source mutation's result is the store's, not this thread's guess: adopt
    // whatever the worker committed before this frame's commands run.
    adoptSourceCommits(now);
    applyCatalogueUpdates(now);
    // Bounded per-frame work. Each command leaves the queue under the mutex and
    // is applied without it (callbacks may call back into the runtime); work
    // submitted meanwhile lands behind the unapplied remainder, so FIFO holds.
    for (int applied = 0; applied < kMaxCommandsPerFrame; ++applied) {
        Command cmd;
        {
            std::lock_guard<std::mutex> lock(commandMutex_);
            if (commands_.empty()) return;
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
}

void ShellRuntime::setPlayerDiagnostics(PlayerDiagnostics diagnostics) {
    diagnostics_ = std::move(diagnostics);
}

void ShellRuntime::setPipelineStats(const player::PipelineStats& stats) { stats_ = stats; }

debugapi::State ShellRuntime::snapshot(std::uint64_t frames, std::uint64_t presentErrors) {
    debugapi::State s;
    s.route = route_;
    s.state = route_;
    s.focusedElement = focusedId();
    // The rails actually drawn on Home, in screen order; no other route has
    // rails, so it publishes none rather than a stale list.
    if (route_ == "home" && homeScreen_) {
        s.rails = homeScreen_->visibleRailIds();
        if (!homeEtherCards_.empty()) s.rails.push_back("home-ether-rail");
    }
    s.width = 1920;
    s.height = 1080;
    s.frames = frames;
    s.presentErrors = presentErrors;
    debugapi::appendElementTree(root(), s.elements);
    s.player = playerSnapshotJson(stats_, diagnostics_);
    if (catalogue_) {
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
            if (!etherDetailContentId_.empty()) {
                node["detail"] = {{"contentId", etherDetailContentId_},
                                  {"state", ether::catalogueStateName(etherDetailState_)},
                                  {"reasonCode", etherDetailReasonCode_},
                                  {"reason", etherDetailReason_}};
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
