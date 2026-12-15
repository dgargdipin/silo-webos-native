# Astra ruling - Ether direct-play grants (supersedes ruling 13's session ban, adds contract)

Ruling 13 changes ONLY to allow Ether to resolve and renew a **direct-file grant**.
It does NOT allow calling today's `playback/start` just to get a URL: Ether's
source-overrides branch can pick `original_http` instead of HLS but still plans
and opens a managed session and calls `StartStream` (verified in
`internal/frontends/silo/playback.go:193-332,566-571`). Disabling HLS or ignoring
the returned session does not make it grant-only.

## Implementation choice (client side, until the contract exists: catalogue-only)
Add a separate, capability-advertised `POST /api/v2/direct-play/grants` plus a
renew endpoint: authenticate/authorise the viewer, resolve the source, mint a
credential. NO managed playback session, no remux/transcode, no playback-start
event, no watch-state/resume writes, no cleanup call. Do not add an optional
`resolve_only` flag to the existing request; if the playback path must be shared,
use a new protocol version with a required grant-only mode old servers reject
before any side effect.

## Grant fields (illustrative names)
`kind: direct_original`, `selection: auto|explicit`, `item_id`, `edition_id`,
`representation_id`, `byte_length`, `strong_etag`, `content_encoding: identity`,
`media_url`, `expires_at`, `server_time`, `renewal_handle`.
- `edition_id` = which release; `representation_id` = which immutable byte
  sequence. A file_id, filename or echoed ID is not enough.
- Bind the grant to the authorised viewer/scope and a versioned object/immutable
  snapshot. An explicit pick must resolve exactly as selected or fail.
- A signed URL authorises access; a strong ETag validates a representation;
  neither proves two URLs serve the same edition/bytes (RFC 9110 8.8.1 allows
  different resources to share a strong ETag; equal length does not close it).
- Renewal must not consult ranking or pick another edition.

## Validation on the client
Treat grant length/validator as expectations, not observations: before
publishing bytes require a real 206 for the requested interval, exact
Content-Range and body length, expected total and strong ETag, identity
encoding; pin the observed values; send `If-Match` on later ranges. If the
origin cannot satisfy it, direct play is unavailable - never relax because the
URL is signed.

## Expiry / renewal
Renew just ahead of expiry or once on a provider expiry signal; do not treat
every 403 as expiry. Coalesce both lanes behind one renewal. Request names the
existing grant and pinned representation (not just title/file_id). Require the
same edition, representation, length and strong ETag back. Validate a range at
the next missing offset on the new URL before accepting; then atomically switch
the transport to a new grant generation, fence/cancel old requests, keep only
previously validated bytes. Revalidate destination against the trusted-origin
policy (explicit checked handoff, never ignore path/query change).

On identity/validator change, 412, revoked auth, or unverifiable renewal: stop
with a named reason and offer Retry / Versions / Back. Never re-run Auto under
the hood. Resume keys by server/viewer scope + exact edition + pinned
representation revision, validator checked again; never a signed URL or an ETag
alone. Same ETag required across renewals in v1.

**Fork trap**: do not reuse Ether's `recoverOriginal`
(`internal/sessions/original_recovery.go:39-122`) for renewal - Auto can replace
a lost source, update the selected release and still report DirectPlay.
First regression test: start Auto on release A, make A disappear while B is
playable, then renew -> must stop and offer Versions, never splice B or move A's
checkpoint to B.

## HLS
No for this release. Any later HLS option is a separate explicit choice ("Play
via Ether (server HLS)"), says what changes (server-managed tracks/subtitles,
remux/convert), never claims/denies untouched remux or full P7 blindly, and
never switches silently after a stall, refusal or expired grant.

## Evidence in three stages
- **Selected**: auto|explicit, resolved edition and representation (safe IDs),
  route Ether offered. Intent, not proof.
- **Bytes verified**: validated first range, total length, redacted validator
  fingerprint, observed route (direct origin vs byte proxy). Successful renewals
  + typed failures. No URLs/tokens/raw headers.
- **Playing**: same attempt consumed those bytes and presented advancing video,
  with active audio/subtitle route and observed HDR/DV mode. Publish
  "Direct Play - Original file" only after that. Never claim full DV P7
  reconstruction, receiver passthrough, or zero transformation to the panel.

## Release gate
Force a short grant TTL on the LG so it expires during playback, then seek while
old/new grants overlap: one renewal, same bytes/edition, no stale bytes, no
watch-state or managed-session side effects on Ether. Also: explicit version
disappearing; Auto ranking change mid-attempt; second object with same ETag and
length; wrong/short ranges; legacy server without grant capability. All fail
closed; none silently pick another version or fall back to HLS.
