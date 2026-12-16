# Ruling — Silo Native completion and Ether Direct Play v1

**Baseline:** Silo `835bf5e`; Ether strict `f8dacc37f8`; Ether production fork `5298abfaca` plus uncommitted changes.

The December 14 direct-play ruling remains in force. The following freezes the previously illustrative wire contract and resolves the remaining implementation choices. **Do not interpret the existing strict-delivery pilot as satisfying this contract.**

## 1. Ether direct-play contract — freeze v1 now

### 1.1 Capability negotiation

Use the existing authenticated endpoint:

```http
GET /api/v2/playback/capabilities
```

Extend its response additively:

```json
{
  "revision": "ether-playback-v3",
  "state": "available",
  "allowed": true,
  "installation_id": "installation-opaque-id",
  "protocol_versions": [3],
  "features": [
    "ether_direct_delivery_only_v1",
    "ether_direct_play_grants_v1"
  ],
  "direct_play_grants": {
    "revision": 1
  }
}
```

- **New feature:** `ether_direct_play_grants_v1`.
- **Grant revision:** integer `1`.
- Keep the existing playback revision and protocol version unchanged.
- Advertise the new feature only when the dedicated grant service is configured and permitted.
- Silo requires the feature, supported revision, `allowed:true`, and matching installation identity.
- Missing capability, unknown revision or legacy server → **catalogue only**. Never probe `playback/start` as a fallback.

Existing seams: Ether `internal/frontends/silo/playback.go:1171–1192`; Silo `src/ether/contract.cpp:252–278`, `src/ether/session.cpp:11`.

### 1.2 Issue a grant

```http
POST /api/v2/direct-play/grants
Authorization: Bearer <device credential>
X-Profile-Id: <active profile>
X-Silo-Device-Id: <device id>
Content-Type: application/json
```

Use the existing authenticated Silo control-plane headers and device binding.

**Auto request:**

```json
{
  "revision": 1,
  "installation_id": "installation-opaque-id",
  "item_id": "12345",
  "selection": "auto"
}
```

**Explicit version request:**

```json
{
  "revision": 1,
  "installation_id": "installation-opaque-id",
  "item_id": "12345",
  "selection": "explicit",
  "file_id": "67890"
}
```

`item_id` is Ether's playable catalogue content ID, not a series container. `file_id` is the current scoped source-offer ID obtained from the catalogue versions endpoint. It is a selector, **not proof of identity**.

Auto resolves once. Explicit must resolve the concrete release represented by that offer or fail. Reject an Auto/placeholder slot presented as an explicit edition.

**Exact Retry and Resume:** support a third request shape using `selection:"explicit"` and the previous `edition_id`, `representation_id`, `byte_length` and `strong_etag` instead of `file_id`. Resolve only that binding under fresh authorization. This is necessary for next-day Resume after an offer or renewal handle has expired.

Reject ambiguous combinations of selectors.

**Success: `201 Created`**, `Cache-Control: no-store`:

```json
{
  "revision": 1,
  "grant_id": "g_opaque",
  "kind": "direct_original",
  "selection": "auto",
  "item_id": "12345",
  "edition_id": "ed_opaque",
  "representation_id": "rep_opaque",
  "byte_length": 48219384721,
  "strong_etag": "\"a13fc921b7\"",
  "content_encoding": "identity",
  "media_url": "https://approved-media.example/signed-resource",
  "expires_at": "2026-12-15T20:15:00Z",
  "server_time": "2026-12-15T20:00:00Z",
  "renewal_handle": "rh_opaque"
}
```

All fields are required.

| Field | Contract |
|---|---|
| `revision` | JSON integer `1`. |
| `grant_id` | Opaque identifier for this grant generation. |
| `kind` | Exactly `direct_original`. |
| `selection` | Original selection intent: `auto` or `explicit`. |
| `item_id` | Canonical catalogue item ID, encoded as a string. |
| `edition_id` | Stable opaque identity of the concrete release and selected target. |
| `representation_id` | Stable opaque identity of the proven immutable byte representation. |
| `byte_length` | Positive JSON integer, checked as signed 64-bit without floating-point conversion. |
| `strong_etag` | Exact quoted HTTP entity-tag, including quotes. No weak or malformed tags. |
| `content_encoding` | Exactly `identity`. |
| `media_url` | Absolute authorized HTTPS media URL, usable without Ether credentials. |
| `expires_at`, `server_time` | RFC 3339 UTC timestamps. Expiry must be later than server time. |
| `renewal_handle` | High-entropy, opaque, authenticated, scope-bound renewal credential. |

The client derives a conservative monotonic expiry deadline from server time, allowing for request latency. Do not depend on an accurately configured TV wall clock.

### 1.3 Renew a grant

**Yes — use `POST /api/v2/direct-play/grants/renew`.** Keep credentials out of URL paths and query strings.

Same authentication and content-type requirements.

```json
{
  "revision": 1,
  "installation_id": "installation-opaque-id",
  "grant_id": "g_opaque",
  "renewal_handle": "rh_opaque",
  "item_id": "12345",
  "edition_id": "ed_opaque",
  "representation_id": "rep_opaque",
  "byte_length": 48219384721,
  "strong_etag": "\"a13fc921b7\"",
  "content_encoding": "identity"
}
```

**Success: `200 OK`**, same complete response schema as issuance.

- Rotate `grant_id`, `renewal_handle`, URL and timestamps.
- Preserve original selection, item, edition, representation, length, validator and encoding.
- Compare every supplied pin against the server's original binding. Never trust client-provided identity.
- Reauthorize the viewer, profile, device, installation and source.
- Permit renewal shortly after media URL expiry while the renewal credential remains valid. The two lifetimes are distinct.
- Make a repeated identical renewal safe against a lost response: return the same successor within a bounded replay window, not another independent successor.
- No ranking, alternate provider selection, edition fallback or managed session creation.

### 1.4 Failure contract

Return `application/problem+json`, with a stable machine-readable `reason`:

```json
{
  "type": "/problems/direct_play/strong_etag_required",
  "title": "Direct play unavailable",
  "status": 422,
  "reason": "STRONG_ETAG_REQUIRED",
  "retryable": false
}
```

Freeze these v1 reasons:

| HTTP | Reasons |
|---|---|
| `400` | `INVALID_REQUEST`, `UNSUPPORTED_REVISION`, `INVALID_SELECTION` |
| `401` | `AUTH_REQUIRED`, `AUTH_REVOKED` |
| `403` | `DIRECT_PLAY_FORBIDDEN`, `SCOPE_MISMATCH` |
| `404` | `ITEM_NOT_FOUND`, `OFFER_NOT_FOUND`, `GRANT_NOT_FOUND` |
| `409` | `INSTALLATION_CHANGED`, `EDITION_UNAVAILABLE`, `EDITION_CHANGED`, `REPRESENTATION_CHANGED`, `GRANT_SUPERSEDED` |
| `410` | `OFFER_EXPIRED`, `RENEWAL_EXPIRED`, `GRANT_REVOKED` |
| `412` | `VALIDATOR_CHANGED`, `LENGTH_CHANGED` |
| `422` | `DIRECT_ORIGINAL_UNAVAILABLE`, `IMMUTABLE_BINDING_UNAVAILABLE`, `STRONG_ETAG_REQUIRED`, `LENGTH_REQUIRED`, `IDENTITY_ENCODING_REQUIRED`, `RANGE_UNSUPPORTED`, `UNTRUSTED_ORIGIN` |
| `429` | `RATE_LIMITED` |
| `502` | `ORIGIN_INVALID_RESPONSE` |
| `503` | `PROVIDER_UNAVAILABLE`, `DIRECT_PLAY_UNAVAILABLE` |
| `504` | `RESOLUTION_TIMEOUT` |

Use `Retry-After` where appropriate. Do not expose whether another viewer's private grant exists; return `404` for unknown or foreign opaque handles. Never include provider URLs, raw credentials or upstream response bodies in problems.

Only temporary operational failures are automatically retryable within the existing deadline. Identity, authorization and contract failures are terminal for the attempt.

**No cleanup endpoint is required.** Grants expire independently. No progress, heartbeat, watched-state or playback-start events.

Authority: `docs/superpowers/audits/2026-12-14-astra-ether-direct-play-ruling.md:3–55`. The precise field names, revision and status mappings above are the new normative decisions, not claims that Ether already implements them.

## 2. Ether repository and existing pilot

**Implement in `ether-strict`, based on `strict-direct-delivery` at `f8dacc37f8`. Leave `ether-src` untouched.**

Prefer an isolated development branch/worktree from that pin. Integrate the tested changes into the production fork separately, after reconciling its local changes and confirming the deployed image.

Keep **`ether_direct_delivery_only_v1` intact**, including its existing routes, tests and behavior. Do not redefine it, replace it or make old clients implicitly negotiate grants.

The distinction is material:

| Existing pilot | New grant service |
|---|---|
| Negotiates provider-only delivery | Negotiates sessionless original-file access |
| Calls managed playback infrastructure | Resolves directly through authorized source services |
| Has playback-session lifetime | Has credential lifetime |
| Redirect-only guarantee | Immutable representation and renewable authorization guarantee |

Ether strict `internal/frontends/silo/playback.go:297,346,405` still calls `Plan`, `Open`, `StartStream`. Production `ether-src/internal/frontends/silo/playback.go:265,316` does likewise.

**Reuse lower-level authorization, offer resolution, resolver and provider primitives. Do not reuse the managed playback orchestration.** Keep the new frontend handler thin and the grant service independent of session admission.

Do not deploy the entire newer Ether branch over production merely because its grant tests pass. Preserve existing Apple Silo/Vela behavior and the owner's overrides.

## 3. Immutable edition and representation binding

### 3.1 What Ether already supplies

Paths below are relative to `ether-strict`.

| Existing data | Permitted use |
|---|---|
| `frontend.SourceOfferTarget` — `internal/frontend/source_offers.go:8–31` | Scoped selector, parent item, version handle, listed release or detail revision. |
| `VersionScope`, `VersionTarget` — `internal/frontend/version_handles.go:11–33` | Viewer/device/protocol authorization and candidate release lookup. |
| Concrete representative and `ListedRelease` — `internal/frontends/silo/source_offers.go:13–22,141–191` | Bind an explicit choice to the release actually shown. Reject logical fallback. |
| `core.ReleaseTarget` — `internal/core/debrid.go:30–76` | Canonical episode/movie target, exact file index/path and owner override. |
| `debrid.Payload` — `internal/debrid/payload.go:49–69` | Release ID, provider, torrent infohash, torrent/file IDs, selected member, size and link expiry. |
| `debrid.Handle` / `DirectLink` — `internal/debrid/provider.go:291–310` | Regenerate a provider credential for the selected object. |
| `DirectURL()` — `internal/debrid/direct_delivery.go:16–68` | Existing eligibility and unaided HTTPS delivery checks. |

Two critical limitations:

1. `core.SourceRevision()` is **not** an immutable content digest. Its remote revision hashes item, release ID, filename and size; local revisions are change detection. See `internal/core/source_revision.go:52–94`. Never turn `src-…` into a purported origin strong ETag.
2. TorBox `requestDL` currently returns a URL, supplied size and locally calculated expiry, not an observed validator or proof of immutability. See `internal/debrid/torbox.go:655–685`.

### 3.2 Required implementation

Maintain a server-owned binding, separate from playback sessions:

- **Edition:** canonical installation/item + concrete release + exact episode/movie/member target.
- **Representation:** immutable provider object/version or demonstrably content-addressed snapshot, with the exact selected file/member, byte length and original encoding.
- **Authorization:** current account/profile/device scope and relevant policy.
- **Transport:** current approved media locator and expiry, separately renewable.

Use stable, versioned opaque IDs derived from canonical binding records, for example domain-separated server-keyed HMACs. The HMAC protects the identifier; **it does not create immutability**.

A verified torrent infohash plus exact member mapping can establish content identity when the provider demonstrably binds its issued download object to that immutable torrent member. Provider torrent/file IDs alone, or matching path and size, cannot. If Ether cannot establish that relationship, the provider is ineligible until it can.

At issue and renewal, independently qualify the actual final media origin using a bounded range GET:

```http
Range: bytes=0-0
Accept-Encoding: identity
```

Require a single-part `206`, exact `Content-Range: bytes 0-0/N`, exactly one body byte, positive total matching the binding, a valid strong ETag, and absent or identity content encoding. Validate conditional range behavior with `If-Match`. Recheck trusted destinations at every redirect.

**Failure is not negotiation:**

- No reliable immutable object binding → `422 IMMUTABLE_BINDING_UNAVAILABLE`.
- Missing, weak or malformed ETag → `422 STRONG_ETAG_REQUIRED`.
- Unknown total length → `422 LENGTH_REQUIRED`.
- Unsupported ranges or encoded representation → corresponding `422`.
- Previously pinned identity, length or validator changes → `409`/`412`; stop.

Do not synthesize an HTTP validator from catalogue metadata. Do not silently relay, remux, transcode or switch to HLS. If the actual TorBox route cannot meet these requirements, report that limitation rather than weakening v1.

### 3.3 Renewal and Silo enforcement

Do not use ordinary `debrid.Service.Refresh` without extracting a strictly pinned path: it can reacquire or change provider (`internal/debrid/service.go:2850–2945`). Do not use `recoverOriginal`.

On Silo, extend the strict reader that landed in `aa4f555`. Its present policy validates observed ranges, but that alone does not bind them to a grant.

Require:

1. Compare the first real range against **grant expectations before publishing any bytes**.
2. Send `If-Match` for subsequent ranges and renewal probes.
3. Single-flight renewal keyed by `(attempt, oldGrantGeneration)`.
4. Fence every completion by `(attempt, seekEpoch, grantGeneration, requestedRange)`.
5. Probe the new URL at the current first missing byte. A concurrent seek invalidates that probe, not the renewal.
6. Atomically rotate only after validation; discard uncommitted old-generation data and restart on one lane.
7. Resume and track keys include stable server/account/profile, item, edition and representation. Revalidate the stored validator. Never persist the grant URL or renewal credential as identity.

Renew just before expiry or once on a recognized provider expiry signal. A generic `403` is not proof of expiry.

Relevant Silo sources: `src/player/range_avio.cpp:469–474,662–677,744,1064`; `docs/superpowers/audits/2026-12-14-astra-implementation-rulings.md:3–29`.

## 4. Silo completion order

**Do not restart the application or playback engine. Finish the real TV entry path in this order.**

`progress.md:1347–1386` records H1 partially addressed, H6 strict policy implemented, and H2/H3 work landed. Preserve and verify those changes rather than assigning them again from the older review.

| Order | Deliverable | Exit condition |
|---|---|---|
| **0** | Fresh baseline and H1 remainder | Reproducible host/ARM builds, repaired QA inventory, bounded nonblocking snapshot publication off the frame path. |
| **1** | H4 typed refill and M2 refusal recovery | Real TV adapter carries typed buffering, timeout and refusal states with working actions. |
| **2** | H5 `PlatformClose` | Confirmed Home Exit, OS Close and fatal display loss converge on bounded orderly shutdown. |
| **3** | M1/M3 navigation spine and first visual slice | Home → Detail → Player → Subtitles → same Home card, with stable visible focus and correct Back. |
| **4** | M4 catalogue and scope hardening | Safe authentication, redirect policy, generation fencing, asynchronous persistence, real shelves. |
| **5** | Ether grants and Silo single-lane integration | Issue, exact selection, renewal, Retry and next-day Resume proven end-to-end. |
| **6** | Complete essential TV surfaces and owner-required playback controls | Sources, Search, Settings, Versions, Chapters, subtitles, accessibility, offline/error flows. |
| **7** | Adaptive two-lane Auto | Qualify only after strict single-lane and renewal pass. Keep Single override. |
| **8** | Physical LG acceptance and release engineering | Same pinned IPK passes the complete workflow, downgrade and performance gates. |

Use isolated subagents for independent implementation work but serialize shared `main.cpp`, `Application`, `ShellRuntime`, reader ownership and build wiring through one integrator. Give each patch a failing regression first and an independent review afterward.

The first shippable text-first slice precedes live artwork and grant integration, per `docs/superpowers/specs/2026-12-14-implementation-agent-prompt.md:6–14`.

### Mandatory versus deferrable P0 UI

| Parity item | Required before usable release | May defer |
|---|---|---|
| P0-1 | Root-only Skyline bar, real Home/Sources/Search/Settings routes and restoration | Decorative chrome |
| P0-2 | Readable text-first featured treatment and focused-title facts | Live hero artwork, animated previews |
| P0-3 | Visible focus, scrolling both axes, stable card identity, honest progress and remaining time | Pixel-perfect Apple dimensions |
| P0-4 | Preserve genuine Ether shelf identity, labels, order and scope | Decorative rank treatment |
| P0-5 | Metadata needed for honest Detail, Versions and availability | Optional decorative metadata |
| P0-6 | Functional Detail with one clear primary action, Versions and applicable Chapters | Cinematic backdrop and elaborate composition |
| P0-7 | Exact-edition Resume, Start Over, verified Continue Watching | Direct-to-resume shortcuts |
| P0-8 | Clean HUD, play/pause, deliberate scrub preview/commit, chapters, appropriate auto-hide | ±10-second shortcuts, chapter ticks, thumbnails |
| P0-9 | Delay, Size, Vertical offset, Background, Reset where supported | Complex ASS selective styling when correctness cannot be proven |
| P0-10 | Real local/cached Ether search, centralized English strings, visible non-colour-only focus, large text/high contrast, reduced motion | Remote server-wide search, localization framework |

**Mandatory product distinction:** the usable release may be text-first. It may not be navigation-incomplete, inaccessible, unsafe to exit, or dishonest about playback. Live artwork, motion polish, glass effects, parallax and optional thumbnails are not release blockers. Finish them separately if claiming full visual-blueprint parity.

### Resolve the policy conflicts explicitly

- **Home Back:** follow authoritative owner ruling 9, not the blueprint's contradictory no-op. Present native Exit confirmation; Cancel restores focus. LG Home remains system-owned. `2026-12-14-owner-rulings.md:77–81`.
- **Top 10:** the later source review and implementation prompt permit a genuine Ether-provided ordered shelf. Do not synthesize rankings, and do not let this delay release. Preserve server provenance; omit the row when absent.
- **Clean player:** OK and directions reveal controls; Left/Right do not secretly seek. Only armed scrub preview repeats; OK commits once.
- **Continue Watching:** OK opens Detail with verified Resume focused, not uncontrolled immediate playback.
- **Profile 7:** shipping refusal on the unqualified route, with real alternatives where available. No silent HDR fallback or conversion.
- **Parallel reads:** owner requires Auto for the completed application, but lane two remains disabled until qualification. A single-lane build is an intermediate milestone, not the final transport deliverable.

## 5. Non-negotiable acceptance gates

### 5.1 Remaining source-review blockers

| Item | Required regression and acceptance evidence |
|---|---|
| **H1** | Slow filesystem and concurrent diagnostics readers; no per-frame filesystem probing or blocking debug publication. Compare diagnostics on/off and measure frame/input timing. |
| **H2** | Start accepted then failed without playback; stale profile/attempt callback; ambiguous tracks; subtitle Off; save failure; physical relaunch restores only observed and committed choices. |
| **H3** | Real N−1 → N → N−1 → N IPK round trip, edits/deletes/progress at each step, corrupt sidecar and interrupted write. No missing or resurrected links. |
| **H4** | Fake-clock 19.999/20.000/20.001 s tests. Deadline wins at `>=20 s`; stale frame-ready, trickle bytes and renewal at 19.9 s cannot rescue it. Require fresh PLAYING and advancing presentation. `REFILL_TIMEOUT` offers functional Retry/Versions/Back, no watched update. |
| **H5** | Exit confirm/cancel, duplicate Close, Close during opening/seek/refill, partial initialization, suspend/relaunch and stuck worker. Stop once, preserve verified checkpoint, bounded teardown, no worker use-after-free. |
| **H6** | Reject weak/missing/malformed tags, encoded bodies, wrong totals/offsets, short/oversized bodies, ignored ranges and `412`. Prove the production grant path actually selects strict policy. |
| **M1** | One physical Back per visible layer; repeated OK/Back suppressed; passive notice never consumes input; opening cancellation and focus return tested. |
| **M2** | Every shipping entry point refuses unsupported P7 before start. Release producer/plane. Versions works when offered; manual links without alternatives offer honest Back, not a fake Versions button. |
| **M3** | 0/1/7/8/12/20/100-card fixtures; multiple rails, long titles, viewport changes, reorder/removal and stale OK. Activated identity must equal presented focus identity. |
| **M4** | Same-scope credential replacement, cross-profile outstanding requests, late Detail, failed settings save, malicious redirect/downgrade, offline Ether and preserved manual-link playback. |

The current H4 problem is directly visible in `src/player/playback_core.cpp:962,990–993,1049–1102`. H5 remains visible in `src/main.cpp:1920` and `src/platform/surface.cpp:219`.

For H5, release media/export binding before the surface; destroy GL while current, unbind and destroy owned EGL resources, cancel prepared Wayland reads, destroy dependencies and disconnect. Breaking the frame loop is **last**.

### 5.2 Ether end-to-end gate

The first server regression must be:

> Auto grants release A. Remove A while B remains playable. Renew A. The server fails with a typed error. Silo offers Versions. No bytes or checkpoint migrate to B.

Also require:

- Explicit version disappears or its displayed selector reranks.
- Two distinct objects deliberately share ETag and length.
- Same URL changes bytes or representation; new URL serves the same proven object.
- Missing strong ETag, unknown length, compression, invalid range and untrusted redirect.
- Expired/replayed handle, changed installation, revoked authorization and cross-profile/device attempts.
- Legacy capability response leaves Silo catalogue-only.
- Existing strict-delivery clients and ordinary `playback/start` clients remain compatible.
- Counters/spies prove **zero** managed Plan/Open/StartStream calls, playback-start events, server progress writes, watched writes and cleanup requests from grant operations.

**Physical LG gate:** force short TTL, expire during playback, seek while old/new generations overlap, and verify exactly one renewal, same immutable representation, no stale bytes and no hidden fallback. Repeat with a network interruption during refill.

Expose three separate redacted evidence stages: **Selected → Bytes verified → Playing**. Only the last permits “Direct Play — Original file.” No signed URLs, raw validators, bearer tokens or renewal handles in logs, snapshots, screenshots or fixtures.

### 5.3 Transport, subtitles and playback gate

- Every attempt starts single-lane.
- Lane two requires three clean sequential windows, two eligible two-second samples, real demand, sufficient shared RAM and measured need.
- Keep it only with at least **15% improved contiguous validated goodput**, no worse first-hole wait and no added rebuffering.
- Test out-of-order responses, seek cancellation, throttling, auxiliary failure, renewal overlap and identity mismatch. No flash spill. Approximately 120 MB is a provisional **shared ceiling**, not a per-lane allocation.
- Subtitle positive delay displays later; Reset preserves the selected track. Plain dialogue and a positioned ASS sign sharing a style must retain authored sign placement. Disable unprovable ASS controls.
- Chapter choice beats Resume. Preview, open acknowledgment, seek acknowledgment and preroll cannot move a checkpoint.
- Verify selected audio, subtitle pixels, actual advancing presentation, pause/seek, HDR signaling, EOS/drain and successful teardown before natural completion is committed.

Authority: `docs/superpowers/audits/2026-12-14-owner-rulings.md:3–75` and `2026-12-14-astra-implementation-rulings.md:3–61`.

### 5.4 Final release gate

Do not call the application complete until all are true:

1. **Fresh, pinned builds:** full registered host suite, repaired adversarial QA suite, relevant sanitizer/concurrency checks, ARM cross-build and installable IPK. No silently excluded failures or flaky-test passes by selective rerun.
2. **Physical LG evidence:** exact commit, IPK digest, running build ID, TV model, firmware and output mode recorded. Frozen-input and frozen-player negative controls must make automation fail.
3. **One uninterrupted remote-only flow:** setup → browse → explicit edition → play → audio/subtitle change → seek/chapter → interruption/recovery → Back to the same card → native exit → relaunch → next-day exact Resume.
4. **Visual and performance evidence:** 1080 logical geometry and actual output mapping, large text, bright/dark material, no-art state, couch-distance readability, p50/p95/p99 frame and input timings, peak memory and dropped/late frames. At 60 Hz target ordinary frame time ≤16.7 ms and steady-state navigation p95 <100 ms; report actual measurement boundaries and misses.
5. **Release hygiene:** downgrade proof, dependency/licence inventory, release configuration without exposed QA controls or credentials, retained symbols, rollback IPK and independent Ether image rollback.

The acceptance matrix in `docs/superpowers/specs/2026-12-14-tv-ux-blueprint.md:80–89` is the minimum UI evidence set.

**Final direction:** finish H4 and H5 first, then make the text-first navigation slice genuinely shippable. Establish an honest single-lane end-to-end Ether path before adding adaptive concurrency. Do not sacrifice edition identity, recovery, persistence or physical-TV qualification to make the feature list appear complete.

*Read-only ruling: no files were modified. I inspected the three checkouts but did not run builds, access the live provider or qualify an LG TV. The principal unresolved feasibility risk is whether the deployed provider can prove an immutable object binding and serve compliant strong-ETag conditional ranges.*
