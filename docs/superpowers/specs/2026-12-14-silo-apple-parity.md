# Silo Apple -> Silo webOS native: parity specification

Date: 2026-12-14. Branch: `feat/native-m1-player-core` (our tree at `640436e`).
Reference app studied read-only: `/home/dgargdipin/repos/silo-apple` at
`b4da090b` (tvOS/iOS SwiftUI client, called "Apple Silo" below).
Authoritative constraints: `docs/superpowers/audits/2026-12-14-owner-rulings.md`
("rulings") and `docs/superpowers/specs/2026-12-13-revised-product-direction.md`
("part 1"). Where Apple behaviour conflicts with a ruling, the ruling wins and
§7 says so. Where this document states an Apple behaviour without a file/symbol
citation, it is marked **[INFERRED]**; nothing else is inferred.

Terminology: "Ether" in this repo is the Silo server surface (`/api/v2/...`,
documented in `docs/ether/api.md`). Apple Silo calls the same server "the
server"; its `APIv2Client` calls the same `/api/v2` paths. "Local" means the
app's own saved links/library (`src/media/*`).

---

## 1. Apple Silo structure (tvOS is the reference surface)

### 1.1 Routes and shell

- `Route` enum: `Navigation/Route.swift:4-91` (serverSetup, itemDetail, player,
  playerWithFile, sectionCatalog, search, settings, favorites, watchlist,
  history, collections, collectionDetail, requestsHub, watchParty, offline
  routes, …). Our build only cares about the subset in §6.
- Root shell: `tvOS/Navigation/TVMainTabView.swift` (`TVMainTabView`, struct at
  :181). One `NavigationStack(path: $router.path)`; the custom top bar
  (`TVTopMenuBar`) is rendered **only while `router.path.isEmpty`** (root pages);
  pushed routes (Search, detail, Settings) render full-screen with no bar.
- Root destinations: `TVRootDestination` in `tvOS/Navigation/TVTopMenuBar.swift:145-175`:
  `Home`, a tab per library type (`TVLibraryTabType`: movies, series, music,
  audiobooks — `:81-143`), `For You`, `Calendar`; order fixed by
  `TVRootDestination.visibleRoots(libraries:showAudiobooks:)`. Search is a bar
  button that pushes `.search`; profile avatar opens the profile panel
  (Switch Profile / History / Requests / Watch Party / Settings / Sign Out).
  `AppTab.visibleCases` in `Navigation/TabRouter.swift:10-75` documents the same
  IA for the non-tvOS shells.
- Back chain (`TVMainTabView.rootContent` `.onExitCommand` :668-679 + bar `onExit`
  in `TVMainTabView.swift`: root content → focus top bar; bar on a non-Home tab →
  Home; Home tab → `nil` (system home / app exits). Pushed routes pop exactly
  once. Inside a panel: Menu closes the panel without changing scope.
- Focus ownership is explicit and hand-driven: content entry bumps
  `contentFocusRequest` (first card claim), card-pushed detail pops emit
  `detailReturnFocusRequest` to restore the exact row/card, bar-pushed route pops
  restore the bar element (`barOwnsFocusOnPopToRoot`), a watchdog repairs lost
  focus (`TVFocusWatchdog.swift`). Mechanics are SwiftUI focus-engine specific.

### 1.2 Top bar metrics (copy these tokens)

Source: `Theme/SiloTheme.swift:194-406` (`SiloTheme.Skyline`), guide
`docs/skyline-design-guide.md` §4.1, §5.1. Values are pixels at 1920×1080
(tvOS 1 pt = 1 mockup px; our canvas is also 1920×1080, `src/ui/theme.hpp:14-15`).

| Token | Value | Code |
|---|---|---|
| `safeAreaX` | 88 | `Skyline.safeAreaX` |
| `barTopInset` | 56 | `Skyline.barTopInset` |
| `barHeight` | 64 | `Skyline.barHeight` |
| tab gap | 8 | `Skyline.tabSpacing` |
| tab label | 26 semibold | `Skyline.tabLabelSize` |
| tab padding | 29 h × 12 v | `Skyline.tabPaddingHorizontal/Vertical` |
| search button / icon hit | 58 × 58 | `Skyline.barIconSize` |
| wordmark width | 96 | `Skyline.wordmarkWidth` (wordmark left, non-interactive) |
| bar dimmed opacity in content | 0.7 (200 ms) | `Skyline.barDimmedOpacity`, guide §5.1 |
| panel width / radius / padding | 460 / 22 / 14 | `Skyline.dropdownWidth/CornerRadius/Padding` |
| panel top inset | 132 | `Skyline.dropdownTopInset` |
| cascade dwell | 120 ms (guide says 250; code wins: `Skyline.cascadeDwellMilliseconds`) | |
| cascade open | 180 ms scale 0.96→1.0 + fade | `Skyline.cascadeOpenScale/OpenDuration` |
| flyout | 300 wide, gap 18, radius 18, padding 10, follow debounce 150 ms | `Skyline.flyout*` |
| tab states | resting 62% white; selected = white 14% capsule; focused = white capsule, black label (inversion) | guide §5.1 |
| motion | fast 120 ms ease-out; normal 200 ms; slow 300 ms; spring response 0.35 damping 0.85 | `SiloTheme.fastDuration/normalDuration/slowDuration/springAnimation` |

### 1.3 Home composition (exact)

tvOS Home (`Screens/Home/HomeView.swift` `#if os(tvOS)` branch, **:82-116**):
`TVSkylineSectionFeed(sections: viewModel.sections, …)`; sections are the
server's `GET /api/v2/home/sections` rows **in server order**, filtered to rows
with cards (`HomeViewModel.sections` comment :11-12: "Non-empty rows in server
order; featured rows render as ordinary rows"). There is **no hero carousel** on
tvOS (removed by the Skyline guide §3.2/§5.4): the top of the screen is a
passive, non-focusable **focus marquee** that always previews the focused card.

Zones top→bottom:
1. Top bar (root pages only).
2. Focus marquee band, full-bleed backdrop of the focused card with scrim stack
   (`Components/TVRootHeroBackdrop.swift`: top scrim black 50%, scrim fade mask
   at `TVBackdropArtworkFadeMask`), text block at `safeAreaX`, bottom inset 540
   (`Skyline.marqueeBottomInsetHome`), content width 880
   (`Skyline.marqueeContentWidth`):
   - eyebrow = the **source row's title** (e.g. `CONTINUE WATCHING`) preceded by
     a 26×3 tick (guide §4/§5.4);
   - title 84 heavy (Home scale; `Skyline.marqueeTitleSizeHome`), or cached
     logo art capped 880×200 (`marqueeLogoMaxWidth/HeightHome`), text first and
     never blocked on logo fetch;
   - meta line 20 medium (`marqueeMetaSizeHome`): badges then year/genre/runtime
     (or `S2 E7 · episode title · 23m left` for episodic);
   - synopsis 22 regular, max width 780, 2-line clamp (1 line when the title
     wraps; `marqueeSynopsisSize`, `marqueeSynopsisMaxWidth`; `TVFocusMarquee`
     `synopsisLineLimit`);
   - badge chips 15 semibold, tracking 0.08 em (`marqueeBadgeSize`); badge
     strings come from `TVMarqueeContent.badges(from: item.overlaySummary)` in
     `Components/TVFocusMarquee.swift:288-303`: resolution, `DOLBY VISION` for
     DV, `ATMOS`/uppercased audio.
   - Behaviour: text follows focus immediately; backdrop swap and uncached
     requests are gated on a **150 ms rest debounce**
     (`marqueeRestDebounceMilliseconds`, `TVFocusMarqueeModel`); backdrop
     crossfade 240 ms, wash crossfade 700 ms; backdrop hold during row scroll
     capped 320 ms; neighbour backdrops (radius 2) prefetched at low priority;
     marquee retains the last previewed item while focus is in chrome and is
     seeded from the first card on cold entry
     (`TVSkylineSectionFeed.seedMarqueeFromFirstItem`).
3. Row band: lower **50%** of the screen (`Skyline.rowBandHeightFraction = 0.50`)
   positioned with `landingContentVerticalOffset = 56`; bottom inset 20
   (`rowBandBottomInset`); gap between the focused row and next peek 10
   (`rowBandPreviewSpacing`); card strip vertical padding 14
   (`rowBandCardVerticalPadding`, tvOS `TVSkylineSectionFeed.featuredRow`).
   Rows are native vertical scroll with `viewAligned` behaviour; the band is
   clipped above its top edge so rows never paint through the marquee text.
4. Rows in order, header: title 36 semibold (`.siloHeadline`,
   `Theme/Typography.swift:14`), optional leading icon (32, spacing 14), 20 gap
   between header and cards (`MediaRow.swift` `rowVerticalSpacing = 20`), card
   gap **40** (`MediaRow.cardSpacing`), trailing **Explore all** card
   (`Components/SectionExploreAllCard.swift`) opens the section's full page
   (`Route.sectionCatalog`). At most **20 cards per row**
   (`Networking/SectionRowLimit.swift:8-10`); rows bleed off the right edge.
5. Card geometry:
   - Dense poster (Skyline poster rows): 176 × 264 (2:3), radius 12
     (`Skyline.densePosterCardWidth = 176`, `denseCardWidth(for:)`; square rows
     264×264).
   - Continue Watching / episode rows use **16:9 thumb cards**
     (`SectionRow.swift:132-149` `layout(for:)`: `.thumbnail` when the row is
     `continue_watching`/`next` or all items are TV; `MediaRow.swift:543-550`
     thumbnail width is `SiloTheme.thumbnailCardWidth = 360`, height 200;
     `Skyline.denseCardWidth` is documented as not affecting thumbnails).
   - Poster captions: title 24 medium (`.siloPosterTitle`, 1 line, tail
     ellipsis) + second line 20 regular (`.siloPosterMetadata`: year, or
     `S01E02 · Pilot` for episodes), centered, 4 pt between lines, caption
     16 pt below artwork (`TVMediaCard.swift` `captionSpacing = 16`,
     `HomeFeedMeta.cardSecondLine`).
   - Thumb captions: title + `S01E02 · Pilot`/year + resume caption
     `"%@ left"` (minutes, e.g. `23m left`) or `"<n>% watched"` when only
     progress is known (`HomeFeedKit.swift:77-122` `HomeFeedMeta.remaining` /
     `resumeCaption`); caption spacing 14 (`EpisodeThumbCard.swift:62`).
   - Progress bar: 4 px tall capsule, 10 horizontal inset, 8 bottom inset,
     white fill on black 55% (`Components/ProgressBar.swift:22-54`).
   - Watch status top-right, 22 px, shown regardless of badge prefs
     (`Overlays/CardWatchStatus.swift:9-60`): green check when `played`; else
     number of `episodesLeft` in a dark capsule.
   - Saved-link focus pose: scale 1.05 + 4 px white outline at 0.7 opacity +
     shadow (radius 18, y 8, opacity 0.45 focused) over 120 ms ease-out
     (`Components/TVCardFocusStyle.swift`, `TVCardOutline`).
6. Our current focus pose is 1.06 scale, 8 px lift, 8 px shadow over 120 ms
   cubic-out (`src/ui/focus.cpp:8-9`, `src/ui/focus.hpp` `kDuration{120}`) —
   already close; keep 120 ms, align scale to 1.05 and add a 4 px inner/outer
   outline when pixels allow (§6 P0-3).

Empty/loading/error: no sections -> empty state with `.homeEmpty` strings; error
-> `ErrorView(retry, manage servers)`; loading -> focus owner only
(`HomeView.swift:82-130`).

### 1.4 Cards/facts carried by Apple's Home payload

`Networking/Models.swift` `SectionItem` (:157-214): `content_id`, `type`,
`title`, `series_id`, `series_title`, `season_number`, `episode_number`,
`year`, `genres`, `status`, `rating_imdb`, `rating_tmdb`, `rating_rt_critic`,
`rating_rt_audience`, `content_rating`, `advisory_age`, `runtime`,
`original_language`, `studios`, `networks`, `show_status`, `overview`,
`item_source` (`in_progress`/`next_up`), `position_seconds`, `duration_seconds`,
`progress_updated_at`, `poster_url`/`poster_thumbhash`,
`backdrop_url`/`backdrop_thumbhash`, `series_poster_url`, `series_backdrop_url`,
`logo_url`, `still_url`, `user_state{played,is_favorite,in_watchlist,
not_interested,watched_count,unplayed_count}`, `overlay_summary` (badges),
`added_at`, `release_date`, `last_air_date`. Home section metadata:
`id`, `title`, `section_type`, `featured`, `item_limit`, `total_count`,
`has_more` (contract `docs/ether/api.md` §5.2).

Apple sends `item_limit` only when `/api/v2/home/capabilities` advertised
`section_item_limit_max`, clamps it to 20, and falls back on a `422
unknown_parameter` (`Networking/SectionRowLimit.swift`,
`SectionItemLimitSupport`).

### 1.5 Detail page (movies; series/episodes out of this build's scope)

Sources: `tvOS/Screens/Detail/TVItemDetailView.swift`,
`TVMovieDetailView.swift`, `TVDetailHero.swift`, `TVDetailActions.swift`,
`TVPlaybackSelectorRow.swift`, `TVDetailFactsSection.swift`.

- Layout tokens `TVDetailLayout` (`TVDetailHero.swift:9-26`): horizontal inset
  100; hero height 690; hero top inset 116; hero editorial content width 1080;
  body section spacing 64; section-header spacing 14; bottom padding 140.
- Hero: backdrop right (`TVRootHeroBackdrop`) over sampled-tint surface; left
  editorial column: optional eyebrow capsule, title (text or logo), source
  tokens (first 2 genres), rating/content-rating chips, overview clamped 3
  lines, credit block, facts line (`TVHeroMetadata.movieFactsLine`: year ·
  runtime · quality tokens), playback selection readout
  (`TVPlaybackSelectionSummary`: Version/Audio/Subtitles summary), then the
  action row.
- Action row order (`TVDetailActionRow`, `TVDetailActions.swift:462-557`):
  1. Primary white pill: Play (`play.fill`, 29 semibold + subtitle), label
     **`Play`** or **`Resume <H:MM:SS>`** (`TVMovieDetailView.swift:442-445`,
     strings `common.play = "Play"`, `detail.resumeAt = "Resume %1$@"`). Primary
     action claims initial focus (`preferredAction = .play`,
     `TVMovieDetailView.swift:59-60`; focus reset only once per content page).
  2. Start Over circle (`backward.end.fill`, `.detailStartOver`), shown only
     when a resume point exists; starts at 0 on the same file.
  3. Selector circle buttons, each an app-owned popover (`TVCircleMenuButton` /
     `TVActionPopoverMenu`, not the system menu): `Edition` (only when >1
     edition, `rectangle.stack`), `Version` (`play.rectangle.on.rectangle`),
     `Audio` (`speaker.wave.2`), `Subtitles` (`captions.bubble`). Each opens a
     list with `Auto` first (`detail.auto = "Auto"`, `detail.autoVersion =
     "Best match for this device"`) plus items; selected row marked; version
     rows show consolidated quality label (resolution/HDR/codec/edition) and a
     detail line (codec, container, size, bitrate,
     `DetailPlaybackFormatting.versionShortLabel/versionDetailLabel`); audio
     rows show language + codec + channels; subtitle rows `Auto`, `Off`, then
     tracks (unselectable rows carry a reason and cannot be picked).
  4. Watchlist circle (`bookmark`/`bookmark.fill`).
  5. Rating star (when ratings supported) and `More` (`ellipsis`) popover:
     Mark as Watched / Unwatched, Favorite, Watchlist, Not interested,
     Translate, Watch Party, Shuffle, Download options…
- Body below hero: Cast rail, Trailers rail, Box Set row, Collections row,
  Similar rail, Details facts section (`TVDetailFactsSection`: overview 24/400;
  uppercase fact labels 18 bold, values 22 regular).
- Version/edition resolution rules (`Screens/Detail/DetailVersionSelection.swift`
  `displayVersion`, `pageStart`; `PlaybackEditions.swift`): editions grouped by
  lowercased trimmed `edition_key` (unnamed => `"Standard"`); Auto picks the
  first known-resolution first-part file fitting the quality cap, else the
  closest above, else unknown; pinned file always wins; resume position belongs
  to one edition/part and never carries across editions (`pageStart` returns
  `resumePosition = 0` when it does not apply; drops audio/subtitle picks when
  the start file differs). Play tap re-reads the server watch state with a 3 s
  timeout (`DetailResumeState.swift:20`, `load`), `Refresh` wins over the page
  snapshot, `.unavailable` falls back to the snapshot.
- Resume rule: `PlaybackResumePoint.position` (`AudiobookProgress.swift:6-14`):
  offer iff `position > 30` seconds and (duration unknown OR
  `position < duration - 5`). `DetailPlayLabel` uses the same rule and also
  suppresses resume when the saved position belongs to another edition.
- Strings (`iosApp/iosApp/Localizable.xcstrings`): `common.play = "Play"`,
  `detail.resume = "Resume"`, `detail.resumeAt = "Resume %1$@"`,
  `detail.startOver = "Start Over"`, `detail.auto = "Auto"`,
  `detail.autoValue = "Auto · %1$@"`, `detail.off = "Off"`,
  `detail.version = "Version"`, `detail.audio = "Audio"`,
  `detail.subtitles = "Subtitles"`, `detail.more = "More"`.

### 1.6 Player

Sources: `Screens/Player/PlayerView.swift`, `tvOS/TVPlayerControls.swift`,
`TVPlayerScrubber.swift`, `TVPlayerTransportCluster.swift`,
`TVPlayerInfoHUD.swift`, `HoldSeekIndicator.swift`, `PlayerViewModel.swift`.
(`docs/tvos-player/04-tvos-controls-and-current-behavior.md` is marked
"Historical pre-AetherEngine archive" at :1-8; use the current code/comments.)

- Two-state shell: **idle overlay** (bottom time row, scrubber, transport) and
  **floating top-centre HUD** (tabs Info · Stats · Video · Audio · Subtitles ·
  Chapters; `TVPlayerInfoHUD.swift:37-48`). Auto-hide after **5 s** of no
  focus movement while playing (`TVPlayerControls.swift:7-11`);
  opening the HUD pins controls; hidden overlay installs a focus sink so Select
  re-opens it. Back/Menu: HUD → overlay → exit player.
- Idle overlay: time row (`current` + trailing clock, 28 semibold rounded,
  `TVPlayerControls.swift:644-681`); timeline scrubber (bar 7 px, active 12,
  puck 30/42, track stack 56, chapter ticks, floating time bubble while focused,
  `TVPlayerScrubber.swift:38-78`); transport row (`TVPlayerTransportCluster`:
  circles 66 px, symbols 30/25, primary row = skip back by configured interval /
  Play-Pause / skip forward, secondary row = `Next Up` (when a next episode
  exists), `Playback Menu` (slider icon; opens HUD), `Close`; spacing 10/14;
  `focusSection` keeps Left/Right inside the cluster; Up from transport goes to
  scrubber, Down opens HUD). Default seek intervals come from
  `SeekIntervalContract` / `SeekIntervalPreferences.swift` (per profile, server
  or local), **not pinned here** — do not assume 10 s without checking
  `SeekIntervalContract.defaultValue`.
- Scrubber focus mode: focusing the bar enters scrub preview; Left/Right nudge
  by 10 s (server-configured base); Select commits; blur commits unless
  `cancelOnBlur`; opening HUD cancels.
- Hold seek: hold Left/Right on the press-capture surface ramps speed
  2 s/tick at 1× up to 32× (`PlayerViewModel.swift:1252`, `HoldSeekIndicator`:
  480×270 preview, rate chip 44 heavy, 3 px mini progress, hint row).
- HUD panes (`TVPlayerInfoHUD`): **Info** (series/title/episode tag, year and
  runtime, overview, stream badges, selected audio/subtitle summary, current
  chapter); **Stats** (diagnostics); **Video** (Quality when the route offers
  it, Aspect, Speed 0.5–3.0, Auto-play next toggle, Sleep timer); **Audio**
  (stream list, selected layout/codec; selecting switches locally without
  restart on the FFmpeg route); **Subtitles** (primary list incl. `Off`,
  secondary list, `Translate`, `Search`, `Sync to audio`, `Reset timing`,
  `Delay` row, `Appearance` row, `Only on this Apple TV`, `Save`); **Chapters**
  (numbered list; selecting seeks and closes the HUD).
- Subtitle appearance dialog (`TVPlayerInfoHUD.swift:1177-1500`,
  `SubtitleAppearance.swift`): Use device settings; Background style
  box/shadow/none; Font family; Size presets small/medium/large/xlarge/xxlarge
  (tvOS 1080-line point sizes 43/48/54/65/77); Text color/opacity; Outline
  toggle/color; Background color/opacity; Position bottom / lower-third / top.
  Delay picker steps in ms (`HUDPickerOptions.delayOptions`, display
  `"+100 ms"`), positive = later (`player.hud.delay = "Delay"`).
- That is a superset of ruling 7 (Delay, Size, Vertical offset, Background,
  Reset); we implement only the ruled controls (§6 P0-8).

### 1.7 Search, Settings, Profiles

- Search (`Screens/Search/SearchView.swift`, `SearchViewModel.swift`): full
  screen with system search field (`.siloSearchable`, tvOS system keyboard),
  1600 pt column, horizontal padding 110, page size 60, server-side query plus
  optional people/box-set/episode sections and a media-type pill menu
  (`SearchMediaTypeMenu`); empty states `search.initial = "Search Silo"`,
  `search.initialBodyPeople`, `search.empty = "No results"`. No recent-search
  list exists in Apple's Search (grep over `Screens/Search` and
  `Localizable.xcstrings` finds none).
- Settings (`tvOS/Screens/Settings/TVSettingsView.swift`): category rail
  `General`, `Playback`, `Subtitles`, `Diagnostics`, `Server` (:656-710),
  detail rows enumerated in `TVSettingsDetailFocus` (:613-651): profile launch
  prefs, poster size, top menu, max bitrate, buffering quality mode, learned
  limit reset, speed test, audio language, buffer ahead, deinterlace, still
  watching, next-up prompt, intro-skip mode, auto-play next, skip credits, seek
  intervals, subtitle behaviour/font/size/family/colour/opacity/background/
  position, privacy, licenses, experimental features.
- Profiles (`Screens/Profiles/ProfileSelectionView.swift`): multi-profile picker
  of avatar tiles plus PIN entry (:653-710), Add Profile, Change Account, Sign
  Out; household with one profile and no PIN skips the picker (:234-246).
  `APIv2Profile` (`Networking/APIv2/APIv2Models.swift:192-220`) carries
  `id/name/avatar/has_pin/is_child/allowed_library_ids/preferred_metadata_language/
  subtitle_language/subtitle_mode/show_forced_subtitles/requests_allowed`, etc.

### 1.8 How Apple talks to Ether (the Silo server)

- Every call is `/api/v2/...` (`Networking/APIv2/APIv2Client.swift:78` path
  rule). Relevant endpoints: `GET /api/v2/user/libraries` (:148),
  `GET /api/v2/profiles` (:400), `PATCH /api/v2/profiles/{id}` (:175),
  `POST /api/v2/profiles/{id}/verify-pin` (:424),
  `GET /api/v2/home/sections` (:864), `GET /api/v2/library/{id}/sections`
  (:842), `GET /api/v2/catalog/items/{id}` (:994),
  `POST /api/v2/auth/login` (:1169), `POST /api/v2/auth/device/start` (:1194),
  `POST /api/v2/auth/device/poll` (:1207), `POST /api/v2/playback/start`
  (`APIv2Client+Playback.swift:9`), `POST /api/v2/playback/{session}/progress`
  (:54), `DELETE /api/v2/playback/{session}` (:71), `GET /api/v2/progress`
  (`APIv2Client+Progress.swift:34`), `GET /api/v2/playback/connection` (:91),
  `POST /api/v2/playback/bandwidth-probe/results` (:108), `GET
  /api/v2/catalog/query` (server search, `APIv2Client.swift:581`).
- Headers: `Authorization: Bearer <token>`, `X-Profile-Id` (identity-carrying
  header, also `X-Profile-Token` for temporary sessions), plus the documented
  Silo device/client headers (`Networking/HTTPClient.swift:396, 1328, 1407,
  2166-2167`). Household-only requests deliberately send an empty
  `X-Profile-Id` (`APIv2Client.swift:220, 384`).
- Auth: password login and **device (QR) login** (`Screens/Auth/TVLoginView.swift`
  shows `verification_uri_complete` QR + `user_code` + `match_code` tiles;
  `APIv2AuthModels.swift:1-50` `APIv2DevicePoll.validated()`). Our client has
  none of the login flow yet; it takes a bearer token typed by the owner
  (`docs/ether/api.md` §3, `src/ui/ether_settings_screen.*`).
- Scope: Apple keys server profile/local data structurally by
  server/account/profile (`Networking/ProfilePrefsStore.swift`,
  `CurrentProfileStore.swift`, `AccountScope`); our catalogue cache and track
  preferences are already scoped by `{serverId, accountId, profileId}` with a
  separate `local-only` scope (`src/ether/catalog.hpp` `CatalogueScope`,
  `src/media/library_store.hpp` `kLocalProfileScope`).

---

## 2. Our current state (files and routes)

| Area | Files / symbols | What exists at `640436e` |
|---|---|---|
| Shell routes | `src/platform/shell_runtime.cpp` (`route_` strings "home", "sources", "add-source", "detail", "search", "ether-settings"; dispatch :221-225, :1300-1500) | Single bottom-less stack; Home is landing; no persistent top bar. `routeIdOf` (:47-55) maps **only** home/sources/add-source/detail/hello/spike — search and ether-settings record as `RouteId::None` in the recorder. |
| Home | `src/ui/home_screen.hpp/.cpp`, `ShellRuntime::homeModel` (:280-317), `rebuildHomeRoot` (:340-452) | Text-only hero block (title/subtitle 300 px tall) + `+ Add source` / `Sources` cards + injected `Search` / `Ether` cards; local rails `Continue Watching` and `Recently Added` (7 visible cards, 200×300, gap 24, title 40 px + subtitle/badge 24 px + progress bar 6 px); one flattened `Ether catalogue` rail of ≤7 cards deduped across all server sections. No marquee, no artwork. |
| Detail | `src/ui/detail_screen.hpp/.cpp`, `ShellRuntime::buildDetail` (:672-850) | Title, local resume line ("Resume from 41:12" / "No resume point" / link problem), local progress bar (1200 max width), `Play`/`Resume` button (`detail-play`) opening the chosen version, probe summary lines, `Versions` list (`version-row-<i>`; Ether versions listed unavailable with reason `ether_playback_requires_session`). No overview, year, runtime, facts, chapters, audio/subtitle selectors, artwork, More. |
| Search | `src/ui/search_screen.hpp/.cpp`, `ShellRuntime::searchItems` (:591-620), `openSearch`/`commitSearchText`/`openSearchResult` (:627-670) | D-pad keyboard (TextEntry grid) + `CommitText` (LG IME) + live local match over saved sources and library entries only; recent searches in memory (`kMaxRecent = 8`), not persisted; results ≤8; no Ether catalogue items. |
| Sources / Add | `src/ui/sources_screen.*`, `src/ui/add_source_screen.*` | List with add row, recovery retry/remove, text entry route. |
| Ether settings | `src/ui/ether_settings_screen.*`, `ShellRuntime::openEtherSettings/applyEtherSettings` | Base URL + bearer token fields with validation, masked token; persisted via state worker; no login flow. |
| Ether client | `src/ether/session.*`, `http_client.*`, `contract.*`, `catalog.*`, `playback.*` | Capabilities handshake, read-only catalogue (`GET /api/v2/home/sections` with **no query params**, `GET /api/v2/catalog/items/{id}`), RAM-only scope-keyed cache (`CatalogueScope::key()`), worker thread, profile/device headers (`session.cpp:341-366`). Contract types: `TitleCard` (contentId, title, type, overview, year, runtimeMinutes, playContentId, posterUrl, backdropUrl, logoUrl, stillUrl, played, inProgress, positionSeconds, durationSeconds), `HomeSection`, `ItemDetail`, `MediaVersion`. Strict parse (`contract.cpp`). Playback (`playback.cpp`) quarantined; app never offers it this build. |
| Player HUD | `src/ui/player_hud.hpp/.cpp`, `track_menu.*`, `chapter_menu.*` | Bottom panel: title, chapter line, `Next: <chapter> (m:ss left)`, timeline (`player-hud-track`, elapsed/duration labels), transport: Play/Pause, Prev ch, Next ch, Chapters, Audio, Subtitles (conditional). Left/Right on the timeline seeks ±10 s (`kSeekStepNs`), Enter dismisses chrome; Up/Down move; auto-hide **3000 ms** (`kAutoHideDelay`). Track menu rows show language + commentary/forced/hearing-impaired + codec/layout + refusal reason, active `* `, pending ` (pending)`, 6 visible. Chapter menu 8 visible, current `* `, Enter selects. |
| Start decision / resume / DV P7 | `src/ui/resume_prompt.*`, `src/platform/application.cpp` | ResumePrompt ("Continue watching", `Resume from 41:12`, `Start over`, optional audio row, `Cancel`), unverified suffix; audio chooser at open; DV P7 refusal with `Versions`/`Back` (:1112-1128). Resume thresholds: offer ≥ 10 s (`application.hpp:244`); retire at 95% of duration or natural end (:245, :354-361). |
| Notices | `src/platform/application.cpp` (top-centre `playback-notice` 1200×104, actions) | Passive notices; Back ordering implemented (HUD → overlay → leave playback; Home → platform exit). |
| Paint/theme/focus | `src/ui/theme.hpp`, `element.hpp`, `layout.cpp`, `shell_paint.*`, `focus.*` | 1920×1080 canvas, safe margin 88, 4 px grid (8/12/16/24/32), text sizes 20/28/32/40, opaque rects + FreeType glyph atlas; focus 1.06 scale / 8 px lift / 8 px shadow, 120 ms cubic-out; nearest-neighbour focus graph, explicit `landingOrder`. No border/outline, no artwork, no accessibility preset. |
| Diagnostics routes | `src/platform/diagnostics.hpp:48` `RouteId` | Missing `Search`, `EtherSettings` entries. |

---

## 3. Parity table (Apple feature → our status → our files → smallest next change)

Statuses: **done**, **partial**, **missing**, **out-of-scope**.

| # | Apple feature (evidence) | Status | Our files | Smallest next change |
|---|---|---|---|---|
| 1 | Persistent Skyline top bar on root pages; wordmark, search button, root tabs, trailing control (`TVMainTabView`, `TVTopMenuBar`, `SiloTheme.Skyline`) | missing | `shell_runtime.cpp`, `ui/theme.hpp` | Add `ui/top_bar.*` root chrome for Home (+Sources tab; Search/Ether push), ids `topbar-*`, metrics from §1.2; Up/Down/Back wiring in `ShellRuntime`; supersede Home's `home-search` / `home-ether-settings` cards. |
| 2 | Focus marquee passive billboard with row-title eyebrow, 84 px title, meta, 2-line synopsis, badges, 150 ms rest debounce, retention (`TVSkylineSectionFeed`, `TVFocusMarquee`, `TVRootHeroBackdrop`) | missing (Home shows a static 300 px text hero) | `ui/home_screen.*`, `shell_runtime.cpp` | Split Home into marquee block (ids `home-marquee*`) + row band; feed marquee from focused card; 150 ms debounce on text/backdrop; seed from first card; no actions. |
| 3 | Dense row geometry: 176×264 posters, 360×200 thumbs, 40 gap, 20 header gap, 50% lower band, 4 px progress bars in art, `"%@ left"` caption (`SiloTheme.Skyline`, `SectionRow`, `MediaRow`, `ProgressBar`, `HomeFeedKit`) | partial (200×300 cards, 6 px progress drawn as a child row, subtitle = timestamp "41:12") | `ui/home_screen.cpp:14-33, 143-163`, `shell_runtime.cpp:280-317` | Adopt metrics in §1.3; make CW cards 360×200 with caption title + second line + `"%@ left"`; keep poster cards text-first until artwork lands (P1). |
| 4 | Server rows preserved in order with their own titles, ≤20 cards, `item_limit` via `/home/capabilities` (`HomeViewModel`, `TVSkylineSectionFeed`, `SectionRowLimit`) | partial (all Ether sections flattened to one deduped rail of 7 cards under "Ether catalogue") | `shell_runtime.cpp:340-452`, `ether/catalog.cpp:377-380` | Keep one rail per `HomeSection` in server order with section title; dedupe only within a row; cap 20; add `/api/v2/home/capabilities` probe + `item_limit=20` (fallback on 422). Exclude server `continue_watching`/`returning_shows` (ruling 12). |
| 5 | Rich card/section payload (`Models.swift` `SectionItem`; `docs/ether/api.md` §5.2) | partial (contract reads id/title/type/overview/poster/backdrop/logo/still/played/item_source/position/duration; **`year` and `runtime` are never parsed from a Home card** even though `TitleCard` declares them, so Ether Home cards currently show title only; drops genres, ratings, content_rating, series/episode labels, overlay_summary, total_count/has_more; `ItemDetail` reads contentId/title/type/overview/year/user_data/versions only) | `ether/contract.hpp`, `ether/contract.cpp:290-380`, `shell_runtime.cpp:344-361` | Extend optional parse + `TitleCard`/`HomeSection`/`ItemDetail` fields needed by marquee, captions and facts (year, runtime, overview, type, series/episode labels, genres, content_rating, overlay_summary read-only, total_count/has_more, item_source); keep strict refusal for malformed types. |
| 6 | Detail hero composition and action row order (Play/Resume label, Start over, circle Version/Audio/Subtitles menus, facts) (`TVMovieDetailView`, `TVDetailHero`, `TVDetailActions`, `TVPlaybackSelectorRow`) | partial (title + resume + Play/Resume + probe + versions; no facts/overview/action menu) | `ui/detail_screen.*`, `shell_runtime.cpp:672-850` | Rebuild Detail as editorial column (100 inset, 1080 width) + action row; Play label `Play`/`Resume <H:MM:SS>`; Start over secondary; Version popover listing Auto/exact rows; keep unavailable rows with reasons; More menu deferred (P1). |
| 7 | Version/edition resolution + no substitution (`DetailVersionSelection`, `PlaybackEditions`; ruling 13/part 1 direct play) | partial (local versions exact and unavailable Ether versions shown; no editions/cut grouping; chosen version plays) | `shell_runtime.cpp:769-850`, `ui/version_picker.*` | Keep exact-version binding; label each local/Ether row with the distinguishing facts Apple shows (resolution/HDR/codecs/container/duration/size/bitrate/file name); group by edition only if/when the contract exposes `edition_key` (it does not today). Never enable an Ether version this build. |
| 8 | Resume decision: Play re-reads watch state (3 s timeout), resume iff >30 s and < end−5 s; Start Over at 0; resume never crosses editions (`DetailResumeState`, `PlaybackResumePoint`, `DetailPlayLabel`) | partial (stored local checkpoint only; ≥10 s threshold; explicit prompt; verified/uncertain identity wording is stronger than Apple's) | `application.hpp:244-245`, `application.cpp:345-361, 1064-1076`, `ui/detail_screen.cpp`, `ui/resume_prompt.cpp` | Detail button/text uses the same fresh snapshot/rule; align display threshold only after owner sign-off (D5, §8); keep the ResumePrompt (ruling 9/part 2 §3 favour explicit offer) unless supervisor says otherwise. |
| 9 | Player idle overlay: 5 s auto-hide, time row, scrubber with chapter ticks, transport skip ±interval / Play / Options / Close (`TVPlayerControls`, `TVPlayerScrubber`, `TVPlayerTransportCluster`) | partial (3 s auto-hide; title/clock row; timeline seek; Prev ch/Next ch/Play/Chapters/Audio/Subtitles; no ±10 s buttons, no chapter ticks, no single Options hub) | `ui/player_hud.*` | Add `player-hud-skip-back` / `player-hud-skip-forward` (±10 s via `SeekResult`), keep explicit Prev/Next ch (ruling 5); add chapter ticks to the track; set auto-hide 5000 ms; P1: Options hub with tabs. |
| 10 | Floating HUD tabs Info/Audio/Subtitles/Chapters (`TVPlayerInfoHUD`) | partial (Info is the panel; Audio/Subtitles/Chapters are bottom buttons opening overlays) | `ui/player_hud.*`, `track_menu.*`, `chapter_menu.*` | P1: one Options button opens a tabbed HUD with the same four panes; existing overlays keep their ids/rows as pane bodies. |
| 11 | Subtitle controls: Delay, Size, Vertical offset, Background, Reset (ruling 7; Apple `SubtitlesPane`, `SubtitleAppearanceDialog`, `SubtitleAppearance.swift`) | missing (no style/timing controls exist; ASS authored style is preserved) | `ui/player_hud.*`, `player/subtitle_service.*`, `application.*` | Add a Subtitles settings sheet from the Subtitles pane: five rows with ids `subtitle-delay`, `subtitle-size`, `subtitle-offset`, `subtitle-background`, `subtitle-reset`; positive delay = later; Reset clears overrides only; disable rows the active renderer cannot honour; persist per profile scope. |
| 12 | Search over the catalogue with live results, media-type filter, platform keyboard (`SearchView`, `SearchViewModel`) | partial (Search screen exists with D-pad + LG IME + live local match + recents; searches only local links/library; persists nothing) | `ui/search_screen.*`, `shell_runtime.cpp:591-670`, `ether/catalog.*` | Add Ether titles to the local index (cached Home/detail) as a first step; P1: server `/api/v2/catalog/query` (needs `docs/ether/api.md` extension, D3); keep local-first scoring; persist recents per scope. |
| 13 | Settings hub (General/Playback/Subtitles/Diagnostics/Server) | missing (only Ether connection screen) | `ui/ether_settings_screen.*`, `shell_runtime.cpp` | P0: make Ether settings reachable from the top bar and add a Display section (large text / high contrast) — D4; P1: Playback/Subtitles defaults + About. |
| 14 | Cards show artwork with thumbhash placeholder, logo title art, backdrop marquee (`AsyncImageView`, `TVRootHeroBackdrop`) | missing (text-only, ruling 10 text-first) | `ui/*`, `platform/surface.*` | P1: Ether-hosted poster/backdrop only, decode off frame thread, bounded decoded/GPU memory, defer fetches during startup/refill, never block focus/playback; text fallback always. |
| 15 | Card overlays/badges/watched check/episodes-left (`CardOverlays`, `CardWatchStatus`, `OverlayTypes`) | missing (only optional single `badge` string on local cards, unused) | `ui/home_screen.*`, `ether/contract.hpp` | P1: badges from Ether `overlay_summary` (resolution/DV/HDR/Atmos); watched check from local verified `watched` only (never server writes); read-only. |
| 16 | Row "Explore all" card + section catalog page (`SectionExploreAllCard`, `Route.sectionCatalog`) | missing | `ui/home_screen.*`, `shell_runtime.cpp`, new `ui/section_screen.*` | P1: new route `section` with a grid/paged list of one Ether section, focus restored to the Explore card on Back. |
| 17 | Detail extra rails (Cast, Trailers, Box set, Collections, Similar, Details facts) and series/episode rail | out-of-scope this build | — | Ether contract (`docs/ether/api.md` §5.3) has no cast/similar/trailers/box-set/collections/series episodes endpoints in our documented subset. Revisit only if the contract is extended. |
| 18 | Detail actions More: Mark Watched/Favorite/Watchlist/Not interested/Shuffle/Download | out-of-scope (server writes forbidden, ruling 13; downloads absent from contract §9) | — | Local-only "Mark watched" is a P2 candidate; no server mutations. |
| 19 | Top bar type tabs (Movies/Series/Music/Audiobooks), For You, Calendar | out-of-scope this build | — | Requires library endpoints (`/api/v2/user/libraries`, `/api/v2/library/{id}/sections`) not in our documented contract; music/audiobooks not in product scope. P2+. |
| 20 | Profile picker with avatars/PIN, Switch/Add profile, Switch Server/accounts, Apple TV user mapping | out-of-scope (ruling 14: one active profile in the UI; scope by ids) | `ether/session.hpp`, `media/library_store.hpp` | None; keep `CatalogueScope`/`kLocalProfileScope` scoping and cancel-stale-on-scope-change. |
| 21 | Device (QR) login and password sign-in (`TVLoginView`, `APIv2Client` device start/poll, `auth/login`) | missing | `ui/ether_settings_screen.*`, `ether/session.*`, `ether/contract.hpp` | P1: device-code sign-in screen (start → show QR/URL + code → poll) and refresh-token handling; P0 stays the manual URL + bearer token. |
| 22 | Server progress sync, server Continue Watching/Next Up, playback sessions (`/playback/start`, `/progress`, `HomeViewModel.setWatched`, `DetailResumeState` server refresh) | missing by ruling (local history only, ruling 12/13) | `media/library_store.*`, `application.*` | None this build. Local `library_store` is the single source of CW/resume. |
| 23 | Auto-play next episode / Next Up countdown / Skip Intro-Recap-Credits pills (`TVIntroSkipPill`, `PlayerViewModel.autoPlayNextEpisode`, `IntroSkipPrompt`) | out-of-scope by ruling 5 (no skip/autoplay) | — | Do not implement; `Next ch` stays explicit and disabled without a next chapter. |
| 24 | Quality switching / transcode rungs / bandwidth probe (`TVPlayerInfoHUD` Video Quality, `BufferingQualityController`, `BandwidthProbe`) | out-of-scope by part 1 (never demote quality; contract accepts only `original_http`, `docs/ether/api.md` §6.2) | `ether/playback.*` | None. |
| 25 | Apple AI features (description translate, subtitle search/translate/sync, `MetadataAIModels`, `SubtitleSync`) | out-of-scope (not in our Ether contract; outbound traffic ruling 15) | — | None this build. |
| 26 | Watch Party, Requests/TMDB discovery, Calendar, Downloads/offline, Music/Audiobooks, Box sets, Personal collections, ratings providers | out-of-scope (not in our documented Ether contract §9; outbound traffic ruling 15) | — | None. |
| 27 | Accessibility: VoiceOver labels, Reduce Motion, focus not scale-only, system Dynamic Type (`accessibilityLabel` throughout tvOS; `accessibilityReduceMotion` in focus styles) | partial proxy: D-pad baseline and text-first labels exist; no large-text/high-contrast preset; strings hardcoded across `src/ui/*.cpp`; focus pose is scale+lift (not colour-only) | `ui/theme.hpp`, `ui/*.cpp` | P0: centralise strings (one table, English), add a large-text/high-contrast preset applied through tokens, keep focus readable without colour (outline or lift+scale); no VoiceOver equivalent exists on webOS — do not build one. |
| 28 | Loading/empty/error states with retry (`HomeView` empty/error branches, `ErrorView`) | partial (Home hero text + rail absence, status lines, sources recovery actions, Ether status line) | `shell_runtime.cpp`, `ui/home_screen.cpp`, `ui/sources_screen.*` | P1: explicit empty/error block per Home row and a retry on the Ether status line when offline; never show invented titles. |

---

## 4. Apple home composition — the implementable form for webOS

This section is the single source for the P0 Home lane. Numbers are the Apple
code values with webOS adaptations called out.

### 4.1 Canvas and bands

- Canvas 1920×1080 (`src/ui/theme.hpp:14-15`), safe inset x = 88 (`kSafeMargin`,
  matches `Skyline.safeAreaX`).
- Top bar: y = 56, height 64 (§6 P0-1).
- Marquee band: from y = 0 under the bar through bottom inset 540
  (`marqueeBottomInsetHome`); text block starts at x = 88, width ≤ 880,
  bottom-anchored in that band (guide §5.4 "top 218" on a 1080 canvas; the
  code anchors by bottom inset 540 with `landingContentVerticalOffset` 56 for
  the shared feed).
- Row band: lower 50% of the canvas (`rowBandHeightFraction = 0.50`), top at
  `1080 − 540 + 56 = 596` (Apple computes `bandTop = height − bandHeight +
  landingContentVerticalOffset`, `TVSkylineSectionFeed.scrollingRows`); bottom
  inset 20; next-row peek gap 10; strip vertical padding 14. Inside the band
  rows are laid out top→bottom with 20 header gap; each row = header (36 px
  semibold, optional 32 px icon at 14 gap, 20 above cards) + horizontal strip
  (card gap 40, clipChildren at the right edge).
- Non-focusable marquee: never in `FocusGraph::landingOrder`.

### 4.2 Marquee content per focused card

| Element | Id | Content | Source field | Style |
|---|---|---|---|---|
| eyebrow | `home-marquee-eyebrow` | row title, uppercase (e.g. `CONTINUE WATCHING`, `RECENTLY ADDED`, Ether section title) | owning `HomeSection::title` / local rail title | 17 px bold, caps, 16 px before it a 26×3 white@85% tick rect (`home-marquee-tick`) |
| title | `home-marquee-title` | card title, 2-line clamp | `HomeCard::title` | 84 px heavy; ellipsis/2 lines; logo art only in P1 |
| meta line | `home-marquee-meta` | parts joined ` · `: badges (if any), year, type/runtime, for local CW `Resume · <time> left` or `S2 E7 · episode · 23m left` | card meta fields (§3 row 5) | 20 px medium, secondary |
| synopsis | `home-marquee-synopsis` | overview text, 2-line clamp, dropped to 1 line when title wraps | `TitleCard::overview` | 22 px regular, max width 780 |

Behaviour (from `TVFocusMarqueeModel`):

- The card focus event updates the marquee text immediately; the backdrop swap
  and any uncached requests wait for **150 ms** of rest. A focus change during
  the rest window cancels the pending swap (no intermediate flash).
- When focus moves into chrome (top bar), the marquee **retains** the last
  previewed card, undimmed.
- On entry the marquee is seeded with the first card of the first non-empty
  row so it is never empty once content exists.
- Empty/loading: marquee area only shows the backdrop scrim (or nothing
  text-first); no invented title.
- Our text-first build: no backdrop image until P1; the marquee region paints
  the standard surface (`theme::kSurface`) so the text stays legible; the
  `hero` action cards are removed from the marquee (they move to the top bar /
  Sources route, D2).

### 4.3 Row order and card contents

1. **Continue Watching** (local row, `home-cw-rail`; shown only when non-empty).
   Cards from `media::LibraryStore::inProgressEntries()` (verified local
   history only, ruling 12; `shell_runtime.cpp:282-296` already builds these).
   Card: 360×200 thumb slot; title 24 medium; second line 20 regular (`year`
   for movies, `S01E02 · Pilot` if the library entry ever carries episode
   facts — today only title is stored); resume caption `"%@ left"` from
   position/duration, else `"<n>% watched"`, else omitted; progress bar 4 px in
   the bottom of the art slot, insets 10/8; caption title 24 + second line 20;
  resume caption `"%@ left"` (`home.timeLeft = "%1$@ left"`), fallback
  `"<n>% watched"` (`home.percentWatched = "%1$lld%% watched"`); watched
  label `home.watched = "Watched"`. Id `home-cw-<n>`.
2. **Recently Added** (local row, `home-ra-rail`) from saved sources newest
   first (`home-ra-<n>`). Poster slot 176×264; caption title + year/second
   line.
3. **Ether Home rows** — one row per `HomeSection` in the order returned by
   `GET /api/v2/home/sections`, **excluding** `section_type` values
   `continue_watching` and `returning_shows` (ruling 12: CW only from verified
   local history; a server watch-state row must not appear as Continue
   Watching). Row title = `HomeSection::title` (server sends localized title;
   our English build shows it verbatim; empty title falls back to the section
   type with underscores → spaces). Cards ≤ 20 (`SectionRowLimit.cards`),
   deduped only inside the row, id `home-ether-<sectionIndex>-<cardIndex>`,
   rail id `home-ether-rail-<sectionId>`, title id
   `home-ether-title-<sectionId>`. Ether titles that have no playable route
   yet stay focusable and open Detail (where the version row says
   `ether_playback_requires_session`); the row must not imply they play.
4. Empty states: when there are no local rows and no Ether rows, Home shows
   the empty text from the current hero (`"No titles yet. Add a source to get
   started."`) plus the Add source entry point; once the top bar carries
   Search/Sources/Ether, no hero action cards remain.

### 4.4 Card geometry and focus

- Poster slot 176×264 (2:3), card width 176; text-first card paints the slot
  as `theme::kSurfaceRaised` (no image) with the poster placeholder glyph in
  P1. Thumb slot 360×200 (16:9).
- Captions are **below** the slot: 16 px gap, title 24 medium (1 line, tail
  ellipsis, centered), second line 20 regular (secondary), 4 px between.
- Focus pose: scale 1.05, 120 ms ease-out (keep `FocusAnimator` 120 ms;
  change `kFocused.scale` from 1.06 to 1.05 and add a 4 px white@0.7 outline
  drawn around the card's whole box). The outline is extra geometry: our
  `Element` style has no border — either paint the outline in `shell_paint`
  from the pose (preferred, no tree change) or accept lift+scale as the only
  cue in a text-first build; the a11y requirement (ruling 11) only forbids
  colour-only focus, which scale+lift already satisfies.
- Row window: the current fixed `kVisibleCards = 7` becomes the 176×264
  dense card with ~8 fully visible at 88 inset (176×8 + 40×7 = 1688) and one
  peeking; keep a single horizontal window and scroll it with focus as today
  (`home_screen.cpp` `windowFor`/`windowStart_`), but the window start must
  also be recomputed from the row's laid-out width, not a constant 7, so the
  last card never leaves a gap at the right edge.

---

## 5. Required functionality, prioritised (against the rulings)

Ruling tags: (R2 DV P7 refusal, R3 refill timeout, R4 RAM cache, R5 no
skip/autoplay, R6 remembered tracks, R7 subtitles, R8 chapter vs resume, R9
Back, R10 artwork, R11 a11y, R12 Top 10/CW, R13 Ether, R14 profiles, R15
outbound traffic, R16 downgrade). Only what a ruling names is binding; the rest
is experience parity.

### P0 — must exist for the experience to feel like Apple Silo

**P0-1 — Persistent Skyline top bar (root chrome).** `R9`, `R11`, `R14`.
New `src/ui/top_bar.*`; `ShellRuntime` owns it for root routes. Items, left to
right at y 56 / height 64 / inset 88: `topbar-wordmark` ("SILO", 96×~50,
non-focusable), `topbar-search` (58×58, magnifier + label "Search", pushes
Search), root tabs `topbar-home` ("Home"), `topbar-sources` ("Sources"; D2),
trailing `topbar-ether` ("Ether", 58×58 or capsule "Ether", pushes Ether
settings; a small status dot reflects catalogue state: unconfigured grey,
loaded white, offline/unauthorized red — not colour-only: text "Ether offline"
in the status line remains). States: resting label 62% white; selected =
white 14% capsule with 100% white label; focused = white capsule black label
(inverted). Press on a tab switches root in place with a 200 ms opacity
crossfade; the other tabs do not change content until pressed. Focus map:
Left/Right within the bar; Down from the bar focuses the first card of the
current root (or the first item when no rows); Up from the first content row
returns to the selected tab; Back from content → bar; Back on a non-Home tab →
select Home; Back on Home (bar focused or not) → `exitRequested()` (platform
exit, R9); Back on a pushed route returns to the route's origin and restores
the element that opened it (existing `*ReturnRoute_` fields). Strings: "Home",
"Search", "Sources", "Ether". Tests: focus order, bar dims to 70% when focus is
in content, Back chain, route restore, ids unique (`tests/unit/test_shell_debug.cpp`).

**P0-2 — Focus marquee on Home.** `R10` (text-first), `R11`. Remove the 300 px
hero block and its action cards; add the passive marquee per §4.1-4.2 with ids
`home-marquee`, `home-marquee-tick`, `home-marquee-eyebrow`,
`home-marquee-title`, `home-marquee-meta`, `home-marquee-synopsis`. Never
focusable, never in `landingOrder`; seeded on entry from the first card; text
updates with focus; 150 ms rest before any (P1) backdrop; retains last preview
while the bar has focus. No title is invented for an empty Home. Tests:
marquee ids/text follow focus; marquee not focusable; retained during bar
focus; empty Home shows empty state.

**P0-3 — Home row geometry, card facts and progress.** `R12`, `R11`. Adopt §4.4
and §1.3: dense poster 176×264, thumb 360×200, gap 40, header 36 semibold + 20
gap, strip padding 14, row band lower 50%, 4 px progress bar inside the thumb
slot (insets 10/8), caption title 24 + second line 20, CW resume caption
`"%@ left"` (minutes) with `"%d%% watched"` fallback and omission when neither
is known. Focus scale 1.05; keep 120 ms. `HomeCard` grows fields:
`posterUrl`, `backdropUrl`, `logoUrl`, `stillUrl`, `overview`, `year`,
`runtimeMinutes`, `contentType`, `seriesLabel`, `badge` (existing),
`progressFraction` (existing), `positionSeconds`, `durationSeconds`. Local
`continueWatching` cards carry `positionSeconds`/`durationSeconds` from
`LibraryEntry`; never fabricate 0%. Tests: `tests/unit/test_home_screen.cpp`
(geometry, captions, progress presence only with known values, focus
window), `tests/unit/test_shell_debug.cpp` (local CW caption text).

**P0-4 — Ether Home rows preserved in server order.** `R12`, `R13`. Replace
`rebuildHomeRoot`'s flattened `homeEtherCards_` with per-section rails:
`home-ether-rail-<sectionId>` / `home-ether-title-<sectionId>` /
`home-ether-<sectionIndex>-<cardIndex>`; each row ≤ 20 cards; dedupe only
within its own row; drop `continue_watching` and `returning_shows` sections
(and never label any server row "Continue Watching"). `CatalogueService`
requests `/api/v2/home/sections` with `item_limit=20` only when
`GET /api/v2/home/capabilities` returned `section_item_limit_max >= 20`
(add the capability parse to `contract.*`, one probe per scope, remember the
answer per scope; on `422` with `query.item_limit`/`unknown_parameter` retry
once without the parameter — Apple's `SectionItemLimitSupport`/`isUnsupportedItemLimit`).
Status line stays in the Home header area (`home-ether-status`) or moves under
the Ether tab; its text unchanged (`catalogueStatusText()`). Focus: rows
follow local rows in the Down chain; Right/Left across cards; Down to the next
row's first/nearest card; Up to the previous row; Enter opens Detail with the
exact `contentId`. Tests: `tests/unit/test_ether_catalog.cpp` (query param
support/fallback, section preservation), `tests/unit/test_shell_debug.cpp`
(row ids/order/exclusion of server CW).

**P0-5 — Extend the Ether card/detail contract (optional fields only).**
`R13`, `R16`, `R10`. In `src/ether/contract.hpp` extend `TitleCard` with:
`seriesId`, `seriesTitle`, `seasonNumber`, `episodeNumber`, `genres`,
`runtimeMinutes` (already), `contentRating`, `ratingImdb`, `ratingTmdb`,
`itemSource`, `overlaySummary` (resolution/hdr/audio/… read-only strings),
`progressUpdatedAt`; `HomeSection` with `totalCount`, `hasMore`. Extend
`ItemDetail` with `runtimeMinutes`, `genres`, `contentRating`, `releaseDate`
(optional). Parsing rules stay strict: a present member of the wrong type
refuses the document (`Parsed<T>`), an absent optional member stays empty; no
required field is added. Do not persist new fields in the library store (R16
downgrade: new-only fields live in the RAM catalogue cache; persisted formats
are unchanged). Tests: `tests/unit/test_ether_contract.cpp` fixtures extended
with a "missing optional" and a "wrong type optional" case.

**P0-6 — Detail page composition (movies).** `R13`, `R8`. Rebuild
`DetailScreen` to §1.5 form within current data: left column inset 100, width
1080; `detail-eyebrow` (type/genre), `detail-title`, `detail-facts` (year ·
runtime · per-version resolution/HDR/codec when known), `detail-overview`
(3-line clamp from `ItemDetail::overview`), keep `detail-resume`,
`detail-progress`, `detail-probe*`, `detail-versions`; action row
`detail-actions` with `detail-play` (primary pill; text `"Play"` or
`"Resume <H:MM:SS>"`), `detail-start-over` (secondary `"Start Over"`, only
when a resume point exists; sets the start position to zero on the same
version — the `ResumePrompt` "Start over" path already models this), and
`detail-version`
(circle button opening a popover list: `Auto` only when there is more than one
available playable version, then each version with title+detail; unavailable
rows carry their reason text and are not selectable). Focus landing:
`detail-play` (first usable). Back returns to the origin and restores focus
(existing). Strings table: `"Play"`, `"Resume "`, `"Start Over"`,
`"Version"`, `"Auto"`, `"No resume point"`, existing unavailable reasons
verbatim. Audio/Subtitles selectors are **not** added to Detail (part 2 §1:
both are chosen from the player; do not copy Apple's detail preselect without
a ruling). Tests: `tests/unit/test_detail_screen.cpp` (labels, action order,
focus, unavailable rows not focusable, Start Over only with resume).

**P0-7 — Resume label and decision hygiene.** `R6`, `R8`, part 2 §3. Detail
uses the stored local checkpoint for this exact source/version identity (the
existing `buildDetail` path), shows `Resume <H:MM:SS>` on the button only when
the checkpoint is offerable (verified or explicitly-uncertain identity, not
watched, position ≥ 10 s — the current `kResumeOfferMinNs` rule), and the
running `ResumePrompt` keeps the
final word at playback start (unchanged: "Continue watching", `Resume from
…`, `Start over`, optional audio row, `Cancel`; uncertain wording stays).
Apple's 30 s / end−5 s display rule is recorded in §8 (D5) as a threshold
question, not silently adopted. Tests: existing `test_application.cpp` resume
cases + `test_detail_screen.cpp` label test.

**P0-8 — Player idle overlay: ±10 s seek controls, chapter ticks, 5 s
auto-hide.** `R5`, `R9`. Add `player-hud-skip-back` ("-10s", left of play) and
`player-hud-skip-forward` ("+10s", right of play), each reporting
`Result::Kind::SeekRelative` ±`kSeekStepNs`; keep `player-hud-chapter-prev`
("Prev ch") / `player-hud-chapter-next` ("Next ch") explicit and disabled
when absent (R5 — ruling 5's "Skip" is intro/credits/autoplay skip; if the
supervisor reads it as forbidding time skips, these two buttons are the only
removable part). Add chapter tick marks on the drawable portion of
`player-hud-track` (one 2 px rect per chapter start); set `kAutoHideDelay` to
5000 ms (Apple 5 s; the number is not ruled). Back ordering unchanged: close
top overlay → hide HUD → leave playback (R9). Focus order on reveal:
timeline first (existing), then transport left→right: skip-back, play/pause,
skip-forward, prev ch, next ch, chapters, audio, subtitles (each only when its
condition holds). Tests: `tests/unit/test_player_hud.cpp` (new ids, ±10 s
clamped at 0/duration, disabled chapter buttons, auto-hide at 5000 ms, tick
count).

**P0-9 — Subtitle controls (ruling 7) in the Subtitles pane.** `R7`, `R6`.
Add a settings overlay opened from `player-hud-subtitles` (or a new
`Subtitles options` row at the bottom of the track menu) with ids
`subtitle-delay`, `subtitle-size`, `subtitle-offset`, `subtitle-background`,
`subtitle-reset`. Values and semantics: Delay ±100 ms steps (display
`"+100 ms"`/`"0 ms"`, positive = later; range bounded to ±10 000 ms like
Apple's iOS spinner); Size 5 steps matching Apple's 1080-line set
(43/48/54/65/77 px at the renderer reference, applied as a libass style
override); Vertical offset 3 positions (Bottom / Lower third / Top, Apple's
`SubtitlePositionPreset`); Background (Box / Shadow / None, applied fade/box
opacity override); Reset clears delay/size/offset/background overrides and
keeps the selected track. Authored ASS stays default; overrides apply only to
ordinary dialogue and must never move/resize positioned signs, drawings or
animations; a control the active renderer cannot honour (e.g. bitmap cues)
is disabled with its reason visible. Persistence per profile scope (same
`TrackPreference`-style store, keyed `{profileScope, mediaId, sourceId}`; never
overwrite a preference on an unconfirmed action, R6). Tests:
`tests/unit/test_subtitle_service.cpp` / new `test_subtitle_controls.cpp`
(positive delay later, reset keeps track, disabled rows, no override on
positioned events).

**P0-10 — Search Ether titles + accessibility/strings baseline.** `R11`,
`R13`, `R15`. Search: add cached Ether Home titles and cached Details to
`ShellRuntime::searchItems()` as `ether:<contentId>` items (title, second line
year/type), opening Detail on Enter; do this before any server search
endpoint (D3). Recents are session-only as today (Apple has none; our session
list is a superset and stays). Accessibility + strings: move user-facing
strings in `src/ui/*.cpp`, `shell_runtime.cpp`, `application.cpp` into one
`ui/strings` table (English, no localisation framework); add a Display preset
in Ether settings (or new Settings route, D4): Text size Normal/Large
(multiplies the type scale) and Contrast Normal/High (raises text/background
contrast, keeps focus visible without colour); D-pad reachability of every
control is already the baseline. Tests: `tests/unit/test_home_screen.cpp` /
`test_search_screen.cpp` (Ether results appear and open Detail); strings test
that no literal UI string remains outside the table (grep-based or a code
check); settings preset changes token output.

### P1 — important for the full Apple feel, not required for P0

- **P1-1 Artwork (R10, R15):** Ether-hosted or Ether-proxied posters/backdrops
  only; decode off the frame thread; cap decoded and GPU memory; defer poster
  fetches during playback startup/refill; never block focus or playback on
  missing art; text fallback in every card/marquee slot.
- **P1-2 Card overlays & watch status:** badges from Ether `overlay_summary`
  (`4K`, `DOLBY VISION`, `ATMOS` chips at 15 semibold, tracking 0.08 em);
  watched check / episodes-left using **local** verified watched state only.
- **P1-3 Options HUD with tabs:** replace the five separate bottom transport
  buttons with one `Options` button opening a floating top-centre HUD with
  tabs `Info` · `Audio` · `Subtitles` · `Chapters` (Apple strings
  `options.tabInfo/Audio/Subtitles/Chapters`); keep the existing track/chapter
  menus as the pane bodies; `Info` shows title, year/runtime, overview, badges,
  selected audio/subtitle, current chapter.
- **P1-4 Scrubber parity:** chapter ticks (if not folded into P0-8), scrub
  preview time bubble, hold-to-seek ramp (2 s/tick…32×) with rate chip,
  configurable seek intervals per profile (check `SeekIntervalContract`
  defaults first).
- **P1-5 Section catalog page + Explore all card:** route `section`, grid of
  one Ether section, Back restores the Explore card (`R13` read-only).
- **P1-6 Detail More (local-only):** Mark watched/unwatched on the local
  library entry (no server writes), maybe Open in Sources; no favorite/
  watchlist/not-interested writes until ruling 13 is lifted.
- **P1-7 Device-code sign-in + token refresh:** Apple's QR flow endpoints
  (`docs/ether/api.md` §3.3); requires contract additions and the login screen
  (D4); manual URL+token remains the fallback.
- **P1-8 Search media-type filter + persisted recents per scope; server
  `/api/v2/catalog/query` once the contract is extended and verified (D3).**
- **P1-9 Home row empty/error blocks with retry; Ether status retry.**
- **P1-10 Playback settings (default subtitle mode/preferred language, seek
  intervals) and subtitle appearance as profile-scoped settings** (Apple
  Settings › Playback/Subtitles subset that maps to our capabilities).

### P2 — later, no blocking impact

- Local "Mark watched" card action; local watched check in cards (P1-2 covers
  display).
- Styled subtitle appearance beyond ruling 7 (font family, text/outline/
  background colours, opacity) once the renderer overrides exist.
- Progress export/import or any server sync (only after ruling 13 is lifted).
- Multi-profile UI, library type tabs, series/episode browsing, music,
  audiobooks, collections, box sets, requests, calendar, watch party,
  downloads, trailers, ratings providers, AI features — all require contract
  work or are out of scope by rulings.

---

## 6. Things Apple does that we must NOT copy

| Apple behaviour (evidence) | Why not (ruling/limit) |
|---|---|
| Home's first row is server `continue_watching` / `next_up` from profile watch state; cards marked watched/favorite/watchlist write to the server (`HomeViewModel.setWatched`, `HomeSection` types, `TVMediaCard` `stateMenu`, `PersonalStateSync`) | Ruling 12: Continue Watching / Recently Played from **verified local history only**; a local play is not a catalogue rank. Ruling 13: no watch-state writes or server playback sessions this build. |
| Auto-play next episode, Next Up countdown, Skip Intro / Skip Recap / Skip Credits pills (`PlayerViewModel.autoPlayNextEpisode`, `TVIntroSkipPill`, `IntroSkipPrompt`, HUD `Auto-play next` toggle) | Ruling 5: no skip/autoplay; keep explicit Next chapter only, disabled without a next chapter. |
| Detail/episode resume that reads server watch state on every Play tap (`DetailResumeState.load` fetch) | Ruling 13/14: local verified library is the source for this build; no server watch-state reads/writes until the exact edition is bound. Keep the local fresh-snapshot read (same 3 s fallback spirit). |
| Quality ladders, transcodes, server remux, bandwidth probing, `HLS` paths, buffering-quality switching (`TVPlayerInfoHUD` Video Quality, `BufferingQualityController`, `BandwidthProbe`) | Part 1: direct play never demotes quality; our contract accepts only `original_http` (`docs/ether/api.md` §6.2, ruling 1 is about range lanes only). |
| Dolby Vision handling on Apple's player (AVPlayer/TrueHD routes, HDR passthrough toggle, P7/P8 routing) | Ruling 2: refuse DV Profile 7 on the unqualified route with Versions / Back; never silently fall back to HDR10 or call the result full P7; no conversion without owner opt-in and correct signalling. Apple's hardware routes are not ours. |
| Multi-profile picker with avatars/PIN, Add/Switch Profile, Apple TV user mapping, Switch Server / Change Account / sign out menus (`ProfileSelectionView`, `TVProfileDropdown`, `APIv2Profile`) | Ruling 14: one active profile in the UI; scope by stable server/account/profile IDs now, local-only scope separate; cancel stale work on scope change. Adding a picker is a separate product decision. |
| Top bar IA of library-type tabs (Movies/Series/Music/Audiobooks), For You, Calendar, Requests, Watch Party; box sets, collections, people, episode rails, trailers | Out of scope this build: those endpoints are outside our documented Ether contract (`docs/ether/api.md` §5/§9); part 1 scope is Ether catalogue + direct links. Music/audiobooks/calendar/downloads are absent from the product requirements. |
| Apple AI: description translation, subtitle search/translation, AI subtitle timing sync, theme-song playback (`MetadataAIModels`, `SubtitleSync`, `SubtitleAIController`, `ThemeMusicCenter`) | Not in our contract; ruling 15 restricts outbound traffic to configured sources, Ether, and explicitly trusted media origins. No unrequested external services. |
| Arbitrary poster/backdrop URLs from catalog or link metadata, thumbhash/remote thumbnails, YouTube trailers (`AsyncImageView`, `TrailerFetchCoordinator`, `URL(string:)` on model fields) | Ruling 10: only Ether-hosted or Ether-proxied posters; ruling 15: no poster lookups outside Ether. Text-first until the Ether-hosted artwork pipeline exists (P1-1). |
| Hold-seek speed ramp (2 s/tick to 32×), touch-surface pan scrubbing, Siri Remote Play/Pause shortcuts, tvOS focus engine idioms (`prefersDefaultFocus`, `focusSection`, `defaultFocus`, `NavigationStack` restore), VoiceOver announcements, Dynamic Type | Platform-specific: LG magic remote has no touch surface and webOS has no Focus Engine/VoiceOver equivalent in our native shell. Keep our explicit neighbour focus graph, D-pad timeline seek, 120 ms focus ease. `onPlayPauseCommand` maps to the LG remote's play/pause key only in the player, not Home cards. |
| Top 10 / ranked rows or server "trending/most watched" ranking rails | Ruling 12: omit Top 10; local plays are not a catalogue rank. Ether rows are shown as ordinary catalogue rows without rank badges/numbers. |
| Server-side profile preferences written on every change (`ProfilePrefsStore`, `SettingKeys`, `ProfileSettingsWriter`) | Ruling 13: no server writes this build. Any settings we add stay local, scoped by profile IDs. |
| Server-supplied quality/edition substitution ("Auto" swapping files by quality cap across cuts, `DetailVersionSelection.displayVersion`, `preferredQualityId`) | Ruling 13/part 1: no silent edition substitution; the chosen exact release is what plays; an unproven release is listed unavailable with the reason. We may show an "Auto" row only over available local versions of the same cut, and never switch an Ether file. |
| Apple's Detail preselection menus for Audio/Subtitles | Part 2 §1: both are chosen from the player, not a settings or detail screen. Our Audio/Subtitles text fields are chosen in the player (and at the open decision for owed audio). |
| Apple's `featured` hero carousel (exists on iOS only) | Already removed on Apple tvOS by Skyline; same for us: no hero carousel, only the passive focus marquee. |

---

## 7. Open decisions (escalate before implementing the affected P0)

- **D1 — Continue Watching press behaviour.** Product direction part 1 §1.1:
  "Continue Watching resumes in one activation". Apple tvOS: Select on a CW
  card opens detail (movies) / series, and the remote Play/Pause command
  resumes directly (`SectionRow.swift:254-266`). Our current Enter opens
  Detail. P0-2/3 keep the current "Enter opens Detail" only until the owner
  picks: (a) Enter resumes directly, long-press opens Detail; (b) Enter opens
  Detail, player back returns to Home (Apple-like); (c) dedicated Resume button
  on the marquee/card (`onPlayPauseCommand` equivalent via remote play key).
- **D2 — Top bar tabs vs Home action cards.** P0-1 assumes `Sources` becomes a
  top-bar tab and the `+ Add source` card moves with it (Sources' add row
  already exists, `source-add`). Alternative: keep `home-add` as Home's only
  action card. Owner/supervisor to confirm.
- **D3 — Server catalogue search.** P0-10 searches the cached Ether catalogue
  locally. Full parity needs `GET /api/v2/catalog/query` (Apple
  `APIv2Client.swift:581`) added to `docs/ether/api.md` and the contract with
  the same strict-parse discipline; confirm scope before a lane touches
  `ether/contract.*`.
- **D4 — Settings surface.** P0-10 puts the Display preset in the Ether
  settings screen (smallest) or a new `settings` route reachable from the top
  bar (Apple-like categories). Confirm which; `routeIdOf` also needs
  `Search`/`EtherSettings`/`Settings` `RouteId` entries so the recorder stops
  publishing `None` for those routes (`src/platform/shell_runtime.cpp:47-55`,
  `src/platform/diagnostics.hpp:48`).
- **D5 — Resume thresholds.** Apple offers resume after 30 s and suppresses
  it within 5 s of the end (`PlaybackResumePoint`,
  `AudiobookProgress.swift:6-14`); we offer at ≥ 10 s and retire at 95%
  (`application.hpp:244-245`). Adopting Apple's display threshold changes
  tested behaviour (`tests/unit/test_application.cpp`) and needs sign-off.
- **D6 — Ruling 5 wording on time skips.** P0-8 reads "Skip/autoplay: none" as
  intro/credits/autoplay skip, not ±10 s seek buttons. If the owner meant to
  exclude ±10 s transport buttons too, drop those two ids from P0-8.
- **D7 — "Only on this Apple TV"/"Use device settings" subtitle options.**
  Apple's subtitle appearance dialog includes device-vs-profile semantics
  (`SubtitleAppearance`, `player.subtitles.useDeviceSettings`). Ruling 7 only
  requires five controls; do not copy Apple's device-scoped split unless
  asked. Similarly "secondary subtitles", "Translate", "Search subtitles",
  "Sync to audio" are out of scope.
- **D8 — Artwork timing vs a11y.** Ruling 11 says the large-text/high-contrast
  preset outranks artwork polish; P1-1 keeps artwork after P0-10. If the owner
  wants artwork in P0 for the Apple feel, this ordering is the thing to
  overrule.

### Inference flags (Apple behaviour not proven by a code line)

- The exact number of cards visible per Skyline row at 1920 (≈8 dense posters
  + 1 peek) is arithmetic from `safeAreaX 88`, `densePosterCardWidth 176`,
  `cardSpacing 40`; no constant states a visible count.
- Apple's default seek interval value was not read (`SeekIntervalContract`
  default lives outside the files read); do not assume 10 s.
- Apple's "Continue Watching resumes in one activation" is a product-direction
  acceptance row, not a line in Apple's tvOS code; the code actually uses
  Select → detail and Play/Pause → resume (see D1).
- Apple's `Skyline.cascadeDwellMilliseconds` is 120 ms in code while
  `docs/skyline-design-guide.md` §4.2/§5.3 says 250 ms; the code value is
  cited, and the discrepancy is unresolved upstream.

---

## 8. Evidence index (quick lookup)

Apple Silo (read-only reference):
`iosApp/iosApp/Navigation/Route.swift`, `TabRouter.swift`; `tvOS/Navigation/TVMainTabView.swift`,
`TVTopMenuBar.swift`, `TVCascadeSelector.swift`; `Theme/SiloTheme.swift`,
`Theme/Typography.swift`; `Screens/Home/HomeView.swift`, `HomeViewModel.swift`,
`SectionRow.swift`, `Feed/HomeFeedKit.swift`; `Components/MediaRow.swift`,
`EpisodeThumbCard.swift`, `ProgressBar.swift`, `SectionExploreAllCard.swift`;
`tvOS/Components/TVSkylineSectionFeed.swift`, `TVFocusMarquee.swift`,
`TVRootHeroBackdrop.swift`; `tvOS/Screens/Components/TVMediaCard.swift`,
`TVCardFocusStyle.swift`; `Overlays/CardWatchStatus.swift`, `OverlayTypes.swift`;
`tvOS/Screens/Detail/TVItemDetailView.swift`, `TVMovieDetailView.swift`,
`TVSeriesDetailView.swift`, `TVDetailHero.swift`, `TVDetailActions.swift`,
`TVPlaybackSelectorRow.swift`, `TVDetailFactsSection.swift`,
`Screens/Detail/DetailVersionSelection.swift`, `PlaybackEditions.swift`,
`DetailResumeState.swift`, `DetailPlayLabel.swift`, `DetailPlaybackFormatting.swift`,
`AudiobookProgress.swift`; `Screens/Player/PlayerView.swift`,
`tvOS/TVPlayerControls.swift`, `TVPlayerScrubber.swift`,
`TVPlayerTransportCluster.swift`, `TVPlayerInfoHUD.swift`, `HoldSeekIndicator.swift`,
`PlayerViewModel.swift`, `PlayerTimeFormatter.swift`, `SeekIntervalPreferences.swift`,
`Sheets/PlayerSettingsSheet.swift`, `Subtitles/SubtitleAppearance.swift`;
`Screens/Search/SearchView.swift`, `SearchViewModel.swift`;
`tvOS/Screens/Settings/TVSettingsView.swift`;
`Screens/Profiles/ProfileSelectionView.swift`; `Screens/Auth/TVLoginView.swift`;
`Networking/APIv2/APIv2Client.swift`, `APIv2Client+Playback.swift`,
`APIv2Client+Progress.swift`, `APIv2Models.swift`, `APIv2PlaybackModels.swift`,
`APIv2AuthModels.swift`; `Networking/HTTPClient.swift`, `Models.swift`,
`SectionRowLimit.swift`; `docs/skyline-design-guide.md`, `docs/tvos-player/04-*`.

Silo webOS native:
`docs/superpowers/audits/2026-12-14-owner-rulings.md`,
`docs/superpowers/specs/2026-12-13-revised-product-direction.md`,
`docs/superpowers/specs/2026-12-14-product-direction-part2.md`,
`docs/ether/api.md`, `src/ether/*`, `src/platform/shell_runtime.*`,
`src/platform/application.*`, `src/ui/*`, `src/media/library_store.*`,
`tests/unit/test_home_screen.cpp`, `test_detail_screen.cpp`,
`test_search_screen.cpp`, `test_player_hud.cpp`, `test_ether_catalog.cpp`,
`test_ether_contract.cpp`, `test_shell_debug.cpp`.
