# Ether ⇄ native client HTTP contract (Silo surface)

Source of truth: `/home/dgargdipin/repos/ether-src` at
`5298abfaca0cbe7fedba6738b86731293c15dfcc` (Go server), package
`internal/frontends/silo`. Every statement below cites the file and line that
implements it. Nothing here is inferred from the upstream Silo OpenAPI
artifact, a client SDK, or a guess: where the server does not implement a
behaviour, this document says so.

Typed structs for the shapes below live in `src/ether/contract.hpp`; sanitized
response fixtures live in `tests/fixtures/ether/` (see §11).

This contract covers only what the M4 native client needs: sign-in,
capabilities, a Home row page, an item's playable versions, resolving an
original file into a playback plan, and progress reporting. SMB, USB, DLNA,
NFS and WebDAV are out of product scope and are not documented here.

---

## 1. Connection and base path

| Fact | Where |
|---|---|
| The frontend is registered as `silo` with default port `8090`. | `internal/frontends/silo/frontend.go:29` |
| Every route is registered under `/api/v2/…`. Unknown `/api/v2/*` paths answer a `not_found` problem; other paths answer a plain `404`. | `frontend.go:37-47`, `browse.go:20-22` |
| The adapter may be mounted behind a shared prefix (`/silo`), and a reverse proxy may add its own prefix. Self-referential URLs are built with that prefix. | `public.go:15-25`, `playback.go:936-944` |
| `GET /api/v2/system/info` reports `api_major: 2` and, when the deployment can name itself, `request_origin` — an absolute origin to which the `/api/v2/…` paths below are appended. | `public.go:28-48` |
| `GET /api/v1/health` is unauthenticated and returns `status`, `server_name`, `server_id`. | `public.go:84-96`, `public.go:216-220` |

The client should take its origin from configuration or `request_origin`, not
from a compiled-in host, and must not strip a deployment's prefix from the
paths below.

## 2. Request headers the Silo surface reads

`device()` reads exactly these headers into the request's device identity
(`auth.go:52-53`):

| Header | Meaning |
|---|---|
| `X-Silo-Client` | client/product name |
| `X-Silo-Device-Id` | stable device id; required for device authentication |
| `X-Silo-Client-Version` | client version string |
| `X-Silo-Device-Name` | human device name |
| `X-Silo-Device-Platform` | platform string |
| `Accept-Language` | error/localization language (`playback.go:255`, `playback.go:934`) |

Two more are read outside `device()`:

| Header | Meaning | Where |
|---|---|---|
| `Authorization: Bearer <token>` | access token; the value must be exactly `Bearer <credential>` | `auth.go:71-72`, `internal/frontend/kit/authhdr/authhdr.go:99-105` |
| `X-Profile-Id` | optional; when present it must equal the viewer's wire id, else the request is refused (`401` via `deviceViewer`, `403` on `playback/start`) | `auth.go:79-81`, `auth.go:133-135`, `playback.go:120-123` |

Media bytes are the one place a token may also travel in the URL: with no
`Authorization` header the session handlers accept exactly one `?token=` query
value, and the token's stored device must still match `X-Silo-Device-Id`
(`auth.go:89-118`). The plan advertises this as
`header_authenticated_media_v1` (`playback.go:1471`).

## 3. Authentication

### 3.1 Password login

`POST /api/v2/auth/login` (`auth.go:202`). Body:

```json
{"username": "…", "password": "…", "provider": "local"}
```

`provider` is optional but must be `local` when sent; a missing username is
`400` (`auth.go:156-164`). Rate limiting answers `429`, bad credentials `401`,
an unusable identity backend `401` or `503` (`auth.go:165-172`).
Success (`auth.go:180`):

```json
{
  "access_token": "…",
  "refresh_token": "…",
  "expires_in": 3600,
  "user": {
    "id": "…", "username": "…", "email": "…", "role": "admin",
    "permissions": [], "download_allowed": false, "password_change_required": false
  }
}
```

`role` is `admin` for the owner and `user` otherwise (`auth.go:142-148`).
`download_allowed`, `permissions` and `password_change_required` are fixed
values in this implementation, not capabilities (`auth.go:147`).

### 3.2 Refresh and logout

- `POST /api/v2/auth/refresh` with `{"refresh_token": "…"}` answers
  `{"access_token","refresh_token","expires_in"}` (`auth.go:216-245`). `401`
  means the credential is revoked; `503` means the identity store is merely
  busy and the client should retry rather than sign out (`auth.go:228-236`).
- `POST /api/v2/auth/logout` revokes the presented bearer token and answers
  `204` (`auth.go:246-256`).

### 3.3 Device (QR) login

`GET /api/v2/auth/device/capability` → `{"state":"available",
"protocol_versions":[2], …}` (`auth.go:259-261`). **This `protocol_versions`
is the device-login protocol, not the playback protocol 3 of §4**; the two
lists are independent server responses.

- `POST /api/v2/auth/device/start` with `device_name`, `device_platform`,
  `client_purpose`, `temporary` (must be false) → `201` with `device_code`,
  `user_code`, `match_code`, `verification_uri`, `verification_uri_complete`,
  `expires_at`, `expires_in`, `interval` (5 s) (`auth.go:262-297`).
- `POST /api/v2/auth/device/poll` with `{"device_code": "…"}` →
  `{"status":"pending","poll_after":5,…}` (`auth.go:314`) or, once approved,
  `{"status":"approved", …,  "tokens": {"access_token","refresh_token",
  "expires_in","user"}}` (`auth.go:334`). The token block is the same document
  as §3.1.

## 4. Playback capabilities handshake

`GET /api/v2/playback/capabilities` (registered `playback.go:1354`, handler
`playback.go:918-947`). Authentication is the viewer form: a bearer token whose
viewer has a wire profile id (`auth.go:126-140`); a viewer without one is
`401`.

```json
{
  "revision": "ether-playback-v3",
  "state": "available",
  "allowed": true,
  "installation_id": "0a1b2c3d-4e5f-4869-87a6-5f4e3d2c1b0a",
  "protocol_versions": [3],
  "features": ["playback_plan_v3", "…"],
  "deliveries": ["original_http", "server_transcode_hls", "server_remux_hls"]
}
```

- `revision` is literally `ether-playback-v3`; `protocol_versions` is literally
  `[3]`; `deliveries` is literally those three names in that order
  (`playback.go:935`).
- `allowed` is true only when the server has a session broker, a capability
  builder, device identity and scoped media; otherwise `state` is
  `not_configured` and `allowed` is false (`playback.go:926-930`).
- `installation_id` is derived from the server machine id
  (`playback.go:23-25`, `frontend.go:35-36`). Every playback request must echo
  it; a mismatch answers `409` with `/problems/installation_changed`
  (`playback.go:27-29`, `playback.go:116-119`, `playback.go:748-751`).
- `features` may additionally contain `connection_speed_v1`, plus
  `bandwidth_probe_url`, `bandwidth_probe_automatic` and
  `bandwidth_probe_max_age_seconds` when a bandwidth probe is available
  (`playback.go:931-944`). The base list is `playback.go:1457-1477`.
- `deliveries` says what the server can hand out. This client must only ever
  ask for, and accept, `original_http` (§7).

## 5. Browse: Home and detail

### 5.1 Home capabilities

`GET /api/v2/home/capabilities` → `{"state":"available","allowed":true,
"section_item_limit_max":100,"row_item_limit_max":100,"include_items_max":4,
"collection_rows":true}` (`browse.go:1366-1373`, constants at
`layout.go:22-26`).

### 5.2 Home sections

`GET /api/v2/home/sections` returns `{"sections":[ … ]}` (`browse.go:545`);
routes at `browse.go:1378`. Query parameters (`layout.go:24-46`):
`item_limit` (1–100) and, only with a layout path, `include_items` (0–4).
An out-of-range value is a `422` problem with
`https://siloserver.org/docs/api/v2/problems/validation_failed`
(`browse.go:374-377`).

Each section is the row metadata plus its cards (`layout.go:133-136`,
`browse.go:506-518`):

| Field | Source |
|---|---|
| `id`, `title`, `section_type`, `customized`, `featured`, `is_custom`, `item_limit` | `layout.go:133-135` |
| `section_type` values: `continue_watching`, `returning_shows`, `recently_added`, `recommended_for_you`, `watchlist`, `collection`, `live`, `new_to_library`, `custom_filter`, `trending_on_server`, `because_you_watched`, `hidden_gems`, `similar_users_liked`, `favorites`, `collection_posters` | `discover.go:76-108`, `projectSections` at `layout.go:107-113` |
| `items` | `browse.go:511` |
| `item_limit` (per section) | `browse.go:512` |
| `total_count` when the row is complete | `browse.go:513-515` |
| `has_more` for a trimmed layout/row request | `browse.go:516-518` |

A card is `titleDTO` (`browse.go:24-58`) plus, where the row has them,
progress, artwork and overlay fields (`discover.go:183-211`):

| Field | Source |
|---|---|
| `content_id` (item GUID), `title`, `type` (`movie`,`series`,`season`,`episode`), `overview`, `year`, `runtime` (minutes), `genres`, `keywords`, `studios`, `rating_tmdb`, `status`, `user_state{played,is_favorite,in_watchlist,not_interested}` | `browse.go:24-27` |
| `play_content_id` (= `content_id`) for movies and episodes | `browse.go:43-45` |
| `series_id`, `series_title`, `season_number`, `episode_number` | `browse.go:48-57` |
| `item_source` = `in_progress` or `next_up`; with `position_seconds` and `duration_seconds` on a Continue Watching card | `discover.go:192-203` |
| `poster_url`, `backdrop_url`, `logo_url`, `still_url` (absolute URLs when the deployment knows its origin) | `images.go:132-144`, `images.go:323-345` |

Progress is not part of a title; a card only carries it when the row is the
Continue Watching row (`browse.go:46-47`).

Rows that cannot be built are dropped and the page is still served, so a
Home page may legitimately contain fewer sections than the server planned
(`browse.go:499-505`).

### 5.3 Item detail and playable versions

`GET /api/v2/catalog/items/{id}` (route `browse.go:1378`, handler
`browse.go:809-`). `{id}` is the `content_id` GUID; an unparsable id is a `404`
problem (`browse.go:824-828`).

Two variants exist on the same handler: `GET /api/v2/catalog/items/{id}/versions`
returns the same document without artwork and credits (`browse.go:834`,
`browse.go:856-860`, `browse.go:904-909`), and `GET /api/v2/watch/{id}` returns
a reduced document (see below).

Detail fields the native client uses (`browse.go:840-866`, `browse.go:881-916`):
`content_id`, `title`, `type`, `overview`, `year`, `runtime`, `genres`,
`keywords`, `studios`, `rating_tmdb`, `status`, `user_state`,
`play_content_id`, `content_rating`, `original_language`, `release_date`,
`ratings`, `themes`, `videos`, and `user_data`.

`user_data` on a movie/episode (`browse.go:897-916`):
`played`, `watched_count`, `unplayed_count`, `in_progress_count`,
`is_in_progress`, `position_seconds` (when offset > 0), `duration_seconds`.

`versions` is the list of playable files. Each entry (`browse.go:1141-1176`):

| Field | Meaning |
|---|---|
| `file_id` | the source-offer id to send as `file_id` in §7. The server documents these as "bounded, expiring numeric protocol IDs" (`internal/frontend/source_offers.go:17-28`). |
| `resolution`, `codec_video`, `codec_audio`, `hdr`, `container` | probed facts; empty/`0`/`false` when the file is an unresolved estimate (`browse.go:1137-1140`) |
| `duration` (seconds), `file_size` (bytes), `bitrate` (kbit/s) | same estimate rule |
| `file_name` | when known |
| `added_at` | `YYYY-MM-DDTHH:MM:SS.mmmZ`, omitted when the title has no date (`browse.go:1141-1144`) |
| `effective_audio_track_index`, `effective_audio_language` | the track the server would pick for this viewer (`browse.go:1159-1165`) |
| `audio_tracks[]`, `video_tracks[]` | per-track facts (`browse.go:962-1132`); video tracks are only published when the probe established the mandatory Dolby Vision booleans (`browse.go:1053-1097`) |
| `playback_variants[]` | single-part grouping of the same version (`browse.go:1171-1176`) |

`GET /api/v2/watch/{id}` returns only `content_id`, `type`, `title`,
`overview`, `year`, `poster_url`, `backdrop_url`, `series_id`, `series_title`,
`season_number`, `episode_number`, `versions`, `subtitles`
(`browse.go:1243-1250`); in this document each version carries
`duration_seconds` instead of `duration` and a bitrate in bit/s
(`browse.go:1261-1270`). **`duration` and `duration_seconds` (and `bitrate` in
kbit/s vs bit/s) differ between the two paths** — a client that reads both must
branch on the path it called.

## 6. Playback resolution

### 6.1 Request

`POST /api/v2/playback/start` (registered `playback.go:1362`, handler
`playback.go:96-482`). Authentication is the **device** form: bearer token plus
`X-Silo-Device-Id` (`auth.go:70-88`).

The handler hard-requires (`playback.go:111-123`):

| Field | Rule |
|---|---|
| `protocol_version` | must be `3` |
| `installation_id` | non-empty and equal to the advertised `installation_id`, else `409 installation_changed` |
| `playback_attempt_id` | non-empty; becomes the plan's `PlaybackID` |
| `start_position` | a finite number `>= 0` and `<= 2^63-1` seconds |
| `profile_id` | optional; when present must equal the viewer's wire id, else `403` |

Fields that change what is planned (`startRequest` at `playback.go:44-97`):
`file_id`, `quality_preference`, `bandwidth_estimate_kbps`,
`audio_track_index`, `subtitle_track_index`,
`subtitle_fidelity_preference`, `client_features[]`,
`client_capabilities{codecs_video, codecs_audio, containers, hdr,
max_resolution, audio_passthrough{passthrough_codecs}, hdr_details}`, and
`client_playback_context.deliveries[<delivery>]{enabled, supported_on_device,
containers, video_codecs, audio_decode_codecs, audio_passthrough_codecs,
hdr_details, subtitles{ass_styling, font_attachments, sidecar_text,
native_embedded}}`.

The delivery context decides whether the server may plan server-side work at
all: `direct` comes from `deliveries["original_http"]`, `hls` from
`deliveries["hls"]`, and when neither is enabled/supported the request is a
`422 "Playback unavailable"` (`playback.go:225-233`). A client that only wants
original playback therefore sends `original_http:{enabled:true,
supported_on_device:true}` and omits `hls`.

The declared capabilities are merged into the plan's device caps
(`playback.go:128-185`): video codecs, audio codecs, passthrough codecs,
containers, HDR flags and Dolby Vision profiles, with `max_resolution` treated
as a height (`playback.go:125-126`).

`file_id` is a source-offer id from §5.3. An unknown or expired offer is a
`404` (`playback.go:205-211`).

### 6.2 Original delivery vs server delivery

The response `delivery` is decided by the plan kind (`playback.go:303-315`):

| Plan kind | `delivery` | `stream.protocol` | `stream.url` |
|---|---|---|---|
| `directplay` | `original_http` | `http_progressive` | `/api/v2/stream/{session}` |
| remux (`copy`) | `server_remux_hls` | `hls` | `/api/v2/playback/transcode/{session}/master.m3u8` |
| transcode | `server_transcode_hls` | `hls` | `/api/v2/playback/transcode/{session}/master.m3u8` |

URL construction: `playback.go:576-580`. `stream.mime_type` is
`video/<container>` for original delivery and `application/vnd.apple.mpegurl`
for HLS (`playback.go:309-313`, `playback.go:439-442`).

**This client accepts only the `original_http` row.** `original_http` is the
session serving the original file bytes; nothing is re-encoded. Remux and
transcode answers mean the server changed the media, which the product rules
forbid as a silent substitution.

### 6.3 Response document (HTTP `201`)

`playback.go:468-481`. Shape:

```json
{
  "outcome": "playable",
  "protocol_version": 3,
  "server_features": ["playback_plan_v3", "…"],
  "session_id": "3f1c8a52-…",
  "playback_plan": {
    "protocol_version": 3,
    "plan_id": "b6d0f4c2-…",
    "session_id": "3f1c8a52-…",
    "delivery": "original_http",
    "plan_attempt_key": "<plan_id>",
    "stream": {"url": "/api/v2/stream/<session>", "protocol": "http_progressive",
               "container": "mkv", "mime_type": "video/mkv",
               "headers": {"X-Silo-Device-Id": "…"}, "header_refresh": "none"},
    "timeline": {"source_start_seconds": 0, "stream_origin_seconds": 0,
                 "player_start_seconds": 0, "timeline_offset_seconds": 0,
                 "can_seek_anywhere": true, "seek_restoration": "player_position"},
    "selected_tracks": {"audio": {"id": "file:<file_id>:audio:0", "index": 0}},
    "effective_recipe": {…},
    "claims": {"video": {…}, "audio": {…}, "subtitles": {…}},
    "subtitle": {"mode": "render", "track_id": "…", "embedded": {…}, "inventory": [ … ]},
    "transformations": [],
    "applied_quirks": [], "runtime_corrections": [], "degradation_warnings": [],
    "decision_reason": "original_runtime",
    "requested_media_file_id": "9001", "effective_media_file_id": "9001",
    "source": {…}, "subtitle_fidelity_policy": "allow_simplified_rendering",
    "available_qualities": [ … ]
  }
}
```

Field provenance:

| Field | Where |
|---|---|
| `outcome` is `playable` for a plan | `playback.go:479` |
| `server_features` | `playback.go:1457-1477` |
| `plan_id`, `session_id`, `plan_attempt_key = plan_id`, `delivery`, `protocol_version: 3` | `playback.go:468-470` |
| `stream{url, protocol, container, mime_type, headers{X-Silo-Device-Id}, header_refresh: "none"}` | `playback.go:439-442` |
| `timeline` — for original delivery the stream origin stays 0 and the player starts at the requested position; `can_seek_anywhere: true`; `seek_restoration: "player_position"` | `playback.go:443-449` |
| `selected_tracks.audio{id,index}` (ordinal within audio tracks) | `playback.go:1794` |
| `effective_recipe` — the codecs/bitrate actually delivered | `playback.go:350-437` |
| `claims.video{hdr10,hdr10_plus,hlg,dolby_vision}` | `playback.go:357-428`, `playback.go:468` |
| `claims.audio{passthrough,atmos_preserved,codec,reason}` — `passthrough` and `atmos_preserved` are constants `false` | `playback.go:456-462` |
| `claims.subtitles{ass_styling_preserved,bitmap_overlay,bitmap_sidecar}` — the last two are constants `false` | `playback.go:468` |
| `subtitle.mode` ∈ `off`, `burn_in`, `render`, `convert`, plus `track_id`, optional `embedded{stream_index,container_track_id}`, optional `artifact{url,format,mime_type,timing_origin_seconds}`, and always `inventory[]` | `playback.go:1729`, `playback.go:1811-1867` |
| `transformations` — "A direct copy has none" | `playback.go:639-661` |
| `decision_reason` | `playback.go:468`; a directplay plan commonly reports `original_runtime` (`internal/sessions/profile_decision.go:1279`) |
| `source` — observed media facts; nothing is invented when the media is an estimate | `playback.go:338-437` |
| `available_qualities` — Ether's default rungs strictly below the source height; the source itself is not listed; `preserves_source` is `false` | `playback.go:617-635` |

`subtitle.mode = "render"` means the player demuxes that embedded track itself;
`embedded.stream_index` is the FFmpeg stream index and
`embedded.container_track_id` the container's own track id
(`playback.go:1841-1847`). The server refuses to publish `render` without a
container track id for the client's own switching (`playback.go:1735-1740`).

Not a plan: a session whose route cannot be revised answers HTTP `200` with
`{"outcome":"adaptation_unavailable","terminal":{"reason","message",
"retryable"}}` and no `playback_plan` (`playback.go:1230-1241`). A client must
treat that as "no original route", not as a plan.

### 6.4 Playing the original bytes

`GET`/`HEAD /api/v2/stream/{session}` (registered `playback.go:1365-1372`,
served by `playback.go:1301-1324` → `internal/sessions/.../ServeSessionMedia`).
The bytes are the session's original file; the client sends the bearer token
(or `?token=`) plus `X-Silo-Device-Id` and may range-request them. Every
response carries the media-safety headers and `Referrer-Policy: no-referrer`
(`playback.go:1303-1304`).

## 7. Progress reporting

`POST /api/v2/playback/{session}/progress` and
`DELETE /api/v2/playback/{session}` (registered `playback.go:1357-1361`,
handler `playback.go:733-816`). Device authentication (§2).

Request body (`progressRequest`, `playback.go:725-731`):

| Field | Rule |
|---|---|
| `installation_id` | required and exact, else `400` / `409` (`playback.go:744-751`) |
| `sequence` | monotonic per session; `0` is invalid for a sample (`playback.go:787`) |
| `position` (seconds) | required for a sample, finite, `>= 0` (`playback.go:787`) |
| `is_paused` | required for a sample |
| `stop_id` | required for `DELETE` (`playback.go:752-756`) |

Responses (`playback.go:796-815`):

```json
{"outcome": "applied", "accepted": {"position": 1832.25, "sequence": 17, "is_paused": false}}
{"outcome": "replayed", "accepted": {…}}
{"outcome": "stopped", "accepted": {…}, "stop_id": "…"}
{"outcome": "conflict"}
```

`conflict` is HTTP `409` with only `{"outcome":"conflict"}`
(`playback.go:801-804`). A stop without a sample answers
`{"outcome":"stopped","stop_id":…}` with no `accepted` block
(`playback.go:779-786`). `accepted` echoes what the server recorded — a client
must not treat its own sent position as accepted.

Optional diagnostics: `POST /api/v2/playback/route-events` requires
`installation_id`, `event_id`, `protocol_version == 3`,
`playback_attempt_id`, `event`, non-null `diagnostics` and answers `202`
(`playback.go:1268-1286`).

## 8. Error shapes

Two families, both with `Cache-Control: no-store` on the JSON variants.

**Transactions** (`auth.go:20-38`): JSON object written by `reply`, e.g. the
`encode_failed` body
`{"error":{"code":"encode_failed","message":"…"}}` at HTTP `500`
(`auth.go:24`).

**Problems** (`application/problem+json`, `auth.go:29-38`):

```json
{"type": "https://siloserver.org/docs/api/v2/problems/not_found",
 "title": "Not Found", "status": 404,
 "detail": "The requested resource was not found.",
 "instance": "urn:silo:request:<id>"}
```

| Status | Meaning | Where |
|---|---|---|
| `400` | body not readable or a required field missing/invalid | `playback.go:106-115`, `playback.go:744-747`, `playback.go:787-790` |
| `400` | validation problem `urn:ether:problem:validation-failed` (replan, route events) | `playback.go:1287-1297`, `playback.go:1271-1275` |
| `401` | missing/invalid credential, missing device id, unknown device grant | `auth.go:70-77`, `playback.go:98-100` |
| `403` | `profile_id` / `X-Profile-Id` does not match the token's viewer | `playback.go:120-123` |
| `404` | `not_found` problem; unknown item, unknown source offer | `browse.go:20-22`, `playback.go:216-219` |
| `409` | `/problems/installation_changed` — refresh capabilities and retry | `playback.go:27-29` |
| `409` | `{"outcome":"conflict"}` from progress | `playback.go:801-804` |
| `422` | unplayable: no delivery enabled, transcoding disabled, track/source unavailable, archive unsupported | `playback.go:225-233`, `playback.go:847-871` |
| `422` | validation problem `…/problems/validation_failed` for query parameters | `browse.go:374-377` |
| `500` | `encode_failed` when a response cannot be serialized | `auth.go:24-28` |
| `503` | broker/identity/preferences unavailable, session busy, transcode capacity | `playback.go:102-105`, `playback.go:872-917` |

Playback-source failures also set the `X-Ether-Media-Error` header and answer a
small problem body with `about:blank` (`playback.go:830-841`). Retry pacing
uses `Retry-After` and, for pending sources, `X-Request-ID` plus
`instance: urn:silo:request:<id>` (`playback.go:872-917`).

Some refusals are **plain text**, not JSON: `http.Error` is used for
`Unauthorized`, `Bad Request`, `Forbidden`, `Playback unavailable`,
`Unavailable` (`auth.go:159`, `playback.go:99`, `playback.go:113`,
`playback.go:121`, `playback.go:250`, `playback.go:103`). A client must branch
on the status code and `Content-Type`, never on the body alone.

## 9. What this surface does **not** provide

Recorded here so no lane invents it:

- No endpoint returns an absolute, time-limited download URL for the original
  file. The original bytes are the session stream (§6.4); `stream.url` is a
  server-relative path (`playback.go:576-580`).
- No `apiv2` alias: every route is `/api/v2/…` (§1).
- SMB, USB, DLNA, NFS, WebDAV and downloads are absent from this contract
  (product ruling).
- Progress sync is per session and per device; there is no bulk
  "sync all my progress" endpoint in this package's routes
  (`playback.go:1328-1372`).

## 10. Client rules derived from this contract

1. Parse with `src/ether/contract.hpp`; a document that fails validation is an
   error to report, never a document to guess at.
2. Only `delivery == "original_http"`, `stream.protocol == "http_progressive"`,
   `stream.url` under `/api/v2/stream/` and an empty `transformations` array
   are original playback (§6.2, §6.3). Anything else is refused with the
   server's own reason.
3. Echo `installation_id` on start and progress; on `409
   installation_changed`, re-read capabilities once and retry, do not loop.
4. Treat `claims.audio.passthrough` and `atmos_preserved` as unproven: the
   server reports constants, not observations (§6.3).
5. A missing field is a contract break: fail loudly (§8, `tests/unit/test_ether_contract.cpp`).

## 11. Fixtures

`tests/fixtures/ether/` — sanitized captures of the shapes above; no token,
hostname or media URL is real.

| Fixture | Contract |
|---|---|
| `auth-login.json` | §3.1 |
| `auth-device-poll-approved.json` | §3.3 |
| `playback-capabilities.json` | §4 |
| `home-sections.json` | §5.2 |
| `item-detail.json` | §5.3 |
| `playback-start-original.json` | §6.3, original delivery |
| `playback-start-remux-only.json` | §6.2, must be refused |
| `playback-start-transcode-only.json` | §6.2, must be refused |
| `playback-start-protocol-2.json` | §6.1, must be refused |
| `progress-applied.json` | §7 |
| `error-not-found.json`, `error-validation-failed.json` | §8 |
