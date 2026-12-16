#pragma once

#include <string>
#include <string_view>

// Central English string table for the strings touched by the P0 Home/nav
// slice (ruling 11: strings centralised). Existing older screens still use
// their historical literals where tests pin them; new and modified copy lives
// here so a future localisation pass has one place to start.
namespace ui::strings {

inline constexpr std::string_view kWordmark = "SILO";
inline constexpr std::string_view kTopBarHome = "Home";
inline constexpr std::string_view kTopBarSearch = "Search";
inline constexpr std::string_view kTopBarSources = "Sources";
inline constexpr std::string_view kTopBarEther = "Ether";
inline constexpr std::string_view kTopBarEtherNotConfigured = "not configured";
inline constexpr std::string_view kTopBarEtherLoaded = "loaded";
inline constexpr std::string_view kTopBarEtherLoading = "loading";
inline constexpr std::string_view kTopBarEtherOffline = "offline";
inline constexpr std::string_view kTopBarEtherUnauthorized = "unauthorized";

inline constexpr std::string_view kContinueWatching = "Continue Watching";
inline constexpr std::string_view kRecentlyAdded = "Recently Added";
inline constexpr std::string_view kHomeEmpty = "No titles yet. Add a source to get started.";
inline constexpr std::string_view kAddSource = "+ Add source";
inline constexpr std::string_view kAddSourceShort = "Add source";
inline constexpr std::string_view kEtherCatalogueFallback = "Ether catalogue";
inline constexpr std::string_view kMetadataOnly = "Metadata only";
inline constexpr std::string_view kAvailableToTry = "available to try";
inline constexpr std::string_view kEtherCatalogue = "Ether catalogue";
inline constexpr std::string_view kEtherCachedScope = "Ether catalogue (cached)";
inline constexpr std::string_view kLocalScope = "local";
inline constexpr std::string_view kRemoteScope = "Ether catalogue - cached (remote)";
inline constexpr std::string_view kSearchEmpty = "Type to search saved sources, library, and cached Ether";
inline constexpr std::string_view kSearchScope = "Results: local sources and library, plus cached Ether";
inline constexpr std::string_view kSearchNoMatches = "No matches";
inline constexpr std::string_view kSearchResults = "Results";
inline constexpr std::string_view kSearchRecent = "Recent searches";
inline constexpr std::string_view kSearchClearHistory = "Clear history";
inline constexpr std::string_view kSearchUnavailable = "That source is unavailable";
inline constexpr std::string_view kSearchGone = "That source is no longer saved";
inline constexpr std::string_view kSearchLibraryGone = "That title is no longer in the library";
inline constexpr std::string_view kSearchEtherGone = "That Ether title is no longer cached";
inline constexpr std::string_view kSearchNotOpen = "Search is not open";

inline constexpr std::string_view kPlay = "Play";
inline constexpr std::string_view kResumePrefix = "Resume ";
inline constexpr std::string_view kStartOver = "Start Over";
inline constexpr std::string_view kNoResumePoint = "No resume point";
inline constexpr std::string_view kResumeFromPrefix = "Resume from ";

inline constexpr std::string_view kDisplayTextSize = "Text size";
inline constexpr std::string_view kDisplayContrast = "Contrast";
inline constexpr std::string_view kDisplayReduceMotion = "Reduce motion";
inline constexpr std::string_view kPresetNormal = "Normal";
inline constexpr std::string_view kPresetLarge = "Large";
inline constexpr std::string_view kPresetHigh = "High";
inline constexpr std::string_view kPresetOff = "Off";
inline constexpr std::string_view kPresetOn = "On";

} // namespace ui::strings
