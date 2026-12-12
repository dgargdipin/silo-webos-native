# Native C++ Port — M1 Player Core Implementation Plan

Goal: prove the Starfish BUFFERSTREAM player path on the target TV under Silo's app id, then build the demux/feed/clock/subtitle/seek/audio-switch/HDR spikes in Codex-ratified dependency order (docs/team-native-m0/codex-m1-consult-raw.md).

Architecture: FFmpeg demux owns I/O and timestamps; elementary packets are copied into immutable address-stable buffers and fed to StarfishMediaAPIs; the pipeline owns presentation clock (FRAMEREADY PTS); the exported Wayland video plane sits below GLES subtitle/HUD overlays. Debug /state exposes pipeline counters, callback PTS, tracks, cue state for assertions.

Spec: docs/superpowers/specs/2026-12-11-native-cpp-port-design.md §§5-6,9. Contract: docs/kodi-reference.md §§1-10 (pin sundermann/xbmc@eb2311443987a91a762cb7b5eea17b3bb64fc7d0).

Global constraints: FFmpeg demux -> elementary packets -> Starfish BUFFERSTREAM only (no URL/file pipeline path without new Lead ruling); packet bytes immutable/address-stable until consumption boundary; BufferFull retains identical head packet; bounded queues + 1.6s feed-ahead starting heuristic; libass overlay clocked by pipeline PTS; /state assertions for every spike; no env-var enablement for debug server (files only).

## Tasks
1. Device identity + lifecycle kickoff: capture TV model + tv.nyx.platformCode via a permitted path; inventory launch/relaunch/suspend/resume/teardown. Acceptance recorded in progress.md.
2. Foreign video plane export in Surface (wl_webos_foreign video_object, window_id_assigned, full-frame crop); /state exportedReady/windowId.
3. Packet queue + load/feed payload builders (host unit tests): immutable packets, bounded bytes/packets, feed-ahead gate, BufferFull head retention; Kodi-shaped Load/Feed JSON.
4. Local-file FFmpeg demuxer (host+cross): stream inventory, ns timestamps, keyframe seek; generated clear fixture (H264/AAC x2/SRT+ASS markers).
5. Starfish pipeline adapter: Load/Feed/Unload/flush/Play/pushEOS, callback counters (FRAMEREADY/LOADCOMPLETED/UNLOADCOMPLETED/errors), stats JSON.
6. R10 ABI/service smoke on TV: exported window -> Load clear fixture -> Feed -> advancing fresh FRAMEREADY PTS -> visible video -> clean unload; /state evidence.
7. Packet lifetime + BufferFull pressure spike (retained vs overwrite-after-Ok; bounded retry).
8. Clock + plane z-order spike: libass timed top cue + HUD quad over exported plane; /state cue identity/bounds vs callback PTS; screenshot sees GLES overlay only.
9. Route capability + audio switch (requires platformCode): DTS/E-AC3/HDR route probe; changeAudioCodec no-restart switch >= webOS 6 incl. surfaced failure; clear-audio transcode fallback only if passthrough unsupported.
10. Seek/flush spike; 11. HDR/DV spike (HDR10/HLG, P7->P8.1, HDR10+ strip owner disposition, dynamic metadata check).
12. Range-backed AVIO (libcurl) replacing local-file input; live-stream media matrix (SRT/ASS/WebVTT/SSA/PGS/VobSub, top placement, real-file spot checks).

Exit: spikes 6-11 dispositioned with /state evidence; media matrix green on-TV for in-scope codecs/subs; any unsupported item explicitly failed/hold with owner-visible reason (no silent fallback).
