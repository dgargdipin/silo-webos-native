---
type: architecture
title: Direct Play Architecture
description: How Silo defines and performs direct play of original media, which sources it prefers, the planned source-to-session architecture, and the current FFmpeg/AVIO/Starfish boundary with its Dolby Vision and audio policy.
tags: [direct-play, media, architecture, starfish, dolby-vision]
verified:
  - by: openwiki/0.9.0
    at: 2026-12-13T04:30:16.952Z
sources:
  - id: openwiki-source-0eea3f22804a715ec1dfdbbc
    resource: repo://docs/superpowers/specs/2026-12-13-revised-product-direction.md
  - id: openwiki-source-d364d949938a433276255c32
    resource: repo://src/main.cpp
  - id: openwiki-source-70e6be979274e2d17883fd7b
    resource: repo://src/player/demuxer.hpp
  - id: openwiki-source-f5b1c8c3dde52571a532540f
    resource: repo://src/player/load_payload.cpp
  - id: openwiki-source-b8b302e1ef006579d7609696
    resource: repo://src/player/range_avio.cpp
  - id: openwiki-source-f733e8c2aba24d58d4288fba
    resource: repo://src/player/starfish_pipeline.cpp
generated: { by: "pi", at: "2026-12-13T04:30:16.952Z" }
---

# Direct Play Architecture

## Purpose and scope

Direct play is the product's core promise: Silo opens the original media and performs playback locally, without asking a server to convert it. This page separates what the code does today (demux, range AVIO, Starfish descriptor/feed) from what the revised product direction plans (source resolution, player sessions, persistence).

## What direct play means

The authoritative definition in this repository is:

> Direct play means Silo consumes the original media source and performs playback locally, without requiring a server-side media conversion.

Server remux (container change, no re-encode), server transcode (any elementary stream re-encoded) and an unavailable format are classified separately from direct play. Client-side demuxing, bitstream framing, subtitle rendering and hardware decoding are normal direct-play operations. The project explicitly forbids silently discarding a video enhancement layer, reducing resolution, converting lossless audio, or substituting another version to manufacture a successful result.

## Source priorities

| Source | Priority in the plan |
|---|---|
| App-accessible local files | P0 |
| HTTP/HTTPS media URLs | P0 |
| Ether `original_http` | P0 (resolved into the same playback path) |
| USB storage | P0 feasibility probe until access is proven |
| SMB2/SMB3 | P1 |
| DLNA/UPnP | P2 |
| NFS/WebDAV | P2 |

Ether is an optional source and service provider: it may supply discovery, metadata, versions, original URLs and progress, but a missing Ether account must never prevent independent playback.

## Implemented today

### Demux and source identity

`player::Demuxer` exposes `open(path)` for local files and `openUrl(url)` for libcurl-backed range reads. `source()` returns the exact path or URL handed to FFmpeg for diagnostics, while `sourceSha256()` provides artifact identity by hashing the opened source descriptor rather than trusting a pathname.

### Range AVIO boundary

`player::RangeAvio` reads HTTP media through a **256 KiB** range window with seek support. If a server ignores the Range request and replies `200`, the implementation switches to downloading the whole body into memory. That fallback is a known production blocker for arbitrary URLs: it is unbounded and must be replaced with bounded transfer, `206`/`Content-Range` validation, cancellation and redaction before user-entered URLs are exposed.

### Starfish descriptor and feed

Playback does not hand a URL to the media pipeline. `player::buildLoadPayload` builds a Starfish `BUFFERSTREAM` descriptor (`mediaTransportType: "BUFFERSTREAM"`) carrying codec names, `esInfo` (size, fps, `ptsToDecode`, `pauseAtDecodeTime`, `seperatedPTS`), optional audio options, and Dolby Vision signaling. `DolbyHdrInfo` contains `profileId`, `trackType` (`dual` only when the enhancement layer is in the fed track) and `encryptionType`, and is emitted only when a DV profile is known.

The `player::StarfishPipeline` adapter implements Load, Feed, Play, EOS and seek against `StarfishMediaAPIs`, and resolves the no-restart `changeAudioCodec` member dynamically. Packets are fed as elementary data with a hex buffer address, size, nanosecond PTS and `esData` (1 = video, 2 = audio).

### Harness routing

The device spike harness opens either the local fixture or the range URL, selects exactly one video track, classifies the Dolby Vision record before Load, and enforces that only packets belonging to the active audio route are handed to the pipeline.

## Invariants and failure behavior

- A URL is never passed to Starfish; only elementary packets are fed.
- The buffer address submitted to the pipeline stays valid until the Feed call returns `Ok`; `BufferFull` retains the identical head packet.
- Dolby Vision metadata is preserved native-first: RPU and enhancement-layer NALs are not converted or stripped on the native route. A DV-only profile (P5, P10.0) has no HDR10-compatible base and must not be treated as one.
- Audio may be passed through or converted locally; the chosen route is explicit and logged as source codec and wire codec.
- An unsupported source must produce an honest unavailable result, never a silent quality reduction.

## Verification

- Host unit tests cover demuxing, packet queues, load payload shape, DV classification, audio routing and range AVIO against an in-test loopback range server.
- On-TV runs use the fast desktop HTTP loop and `/state` counters; a passing Feed only proves transport acceptance. Audible output, panel Dolby Vision mode and FEL contribution require separate evidence.

## Planned architecture

The revised direction introduces a source abstraction above the demuxer, incrementally:

| Component | Responsibility |
|---|---|
| `MediaSource` | Source identity, type, availability and configuration |
| `MediaItem` | Stable media/version identity, metadata, artwork, progress |
| `SourceResolver` | Resolve an item into an accessible playback resource |
| `PlaybackRequest` | Resource, resume position, stream preferences, policy |
| `PlayerSession` | Open, play, pause, seek, switch, stop, publish immutable state |
| `LibraryStore` | Local metadata, sources, watched state and resume history |

`Demuxer::open()`/`openUrl()` are retained; a generalized seekable byte-source interface is planned for SMB. SQLite persistence is planned after the first open/play/stop flow works. The full first-slice plan is in the [revised product direction](../../docs/superpowers/specs/2026-12-13-revised-product-direction.md) §6.

## Related pages

- [Native Shell Architecture](native-shell.md)
- [Quickstart](../quickstart.md)
- [Known Limitations](../status/known-limitations.md)
