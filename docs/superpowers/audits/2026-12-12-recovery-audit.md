# silo-webos-native — recovery audit

**Verdict: M1 is red. The native port is viable, but the current player is an experimental transport harness, and its reported success rate substantially overstates playback quality.**

The most consequential finding is a **demonstrable audio scheduling defect**. I reconstructed the DTS feed timeline from the saved TV runs and the actual media packets. Audio was being submitted more than **2.5 seconds behind the reported presentation position** near the end of the 11-second clip. This happens before EOS.

I also found a separate, reproducible AAC timestamp discrepancy, a broken AAC software-transcoding path, an initial audio-track selection defect, and a heap use-after-free in the supposedly green host suite.

There is enough evidence to stop speculative firmware tuning and start a bounded recovery effort.

## Audit scope and verification

I reviewed the requested revision `f44f93d29eb2a54bb2909e6ce78ad50ce78523fa`, the complete progress history, design and milestone plans, player and platform implementations, UI code, unit tests, local media, saved TV logs, SDK interfaces, and the pinned Kodi checkout.

The working branch advanced to `293cecf` during this review. I examined that change separately because it materially changes the diagnosis.

| Verification | Result |
|---|---|
| Ordinary Docker host suite | 59/59 cases, 1,211 assertions passed |
| ARM Release cross-build | Linked successfully |
| Repository sanitizer gate | **FAILED — heap use-after-free** |
| Sanitizer rerun excluding the failing DV test | 58/58 remaining cases passed |
| Independent Valgrind run | **FAILED — 16 error contexts, exit 99** |
| Bitmap subtitle fixture | Missing, test silently returned early |
| Actual FFmpeg demux and packet inspection | Completed |
| Actual AAC transcoder probes | **Failed on first packet** |
| Fresh on-TV playback | Not performed |

I used an isolated build directory and left the repository unchanged. I did not relaunch the owner's TV or run the destructive cleanup in `/tmp/fastrun2.sh`. Device findings below use existing logs and owner observations. The proposed TV experiments remain to be executed.

Throughout this audit, **Kodi K** refers to `xbmc/cores/VideoPlayer/MediaPipelineWebOS.cpp` and **Kodi B** to `xbmc/utils/BitstreamConverter.cpp`, both at `eb2311443987a91a762cb7b5eea17b3bb64fc7d0`.

---

# 1. Audio diagnosis

## 1.1 The strongest finding — the DTS feeder cannot reliably keep up

**Confidence: very high that the scheduling defect exists. High that it contributes to the audible failure.**

The relevant code is unusually straightforward.

- `src/main.cpp:506–509` draws a frame, services screenshots and dispatches Wayland events with a 16 ms timeout.
- `src/main.cpp:844–962` fills the packet queues, potentially doing considerable synchronous work.
- `src/main.cpp:1011–1014` attempts one video packet and one audio packet.
- The loop repeats.

Consequently, in normal playback at `f44f93d`, the maximum audio submission rate is one packet per main-loop iteration.

I inspected the actual local `/tmp/samples/awaken-girl.mkv` through the pinned Silo demuxer.

| Property | Measured value |
|---|---:|
| Video | HEVC 3840×2160, 24000/1001 fps |
| Video packets | 264 |
| Audio | DTS, FFmpeg profile 20, 6 channels, 48 kHz |
| Audio packets | 1,033 |
| Audio packet duration | Approximately 10.67 ms |
| Audio payload size | 2,078,396 bytes |
| First audio PTS | 2 ms |
| Last audio PTS | 11,009 ms |
| Audio end | Approximately 11,020 ms |
| Required sustained audio submission rate | **93.75 packets/s** |

At 60 main-loop iterations per second, the application can submit only about 640 ms of this DTS audio per second of wall time. It needs approximately 17.22 seconds to submit 11.02 seconds of audio.

The Wayland poll can wake early, so 60 Hz is an illustrative calculation. The saved TV evidence establishes that the actual throughput was insufficient.

### Reconstructed TV timeline

From `/tmp/awaken-hold5.log`, matched against the actual DTS packet PTS sequence.

| Reported presentation PTS | Accepted audio packets | PTS of last accepted audio packet | Audio submission lead |
|---:|---:|---:|---:|
| 0.751 s | 71 | 0.748 s | −0.003 s |
| 1.961 s | 149 | 1.580 s | −0.381 s |
| 3.337 s | 228 | 2.423 s | −0.914 s |
| 5.965 s | 385 | 4.098 s | −1.867 s |
| 10.845 s | 781 | 8.321 s | **−2.524 s** |
| 10.886 s | 861 | 9.175 s | −1.711 s |

At presentation position 10.845 seconds, all 264 video packets had already been accepted. Another 252 DTS packets remained to be submitted.

The presentation position then sat at 10.886 seconds across several polls while audio caught up.

This is strong evidence of an application-generated scheduling failure. The exact values are reconstructed from a matching single-track file and saved counters. The runner did not capture binary and fixture hashes, so future runs need stronger identity guarantees.

It does **not** establish whether Starfish drops late audio, mutes the track after underrun, enters a buffering state, or attempts resynchronization. Those are the next things to distinguish.

### Why Kodi behaves differently

Kodi has separate video and audio processing loops.

- K:1361–1380 — video packet processing.
- K:1414–1434 — audio processing loop.
- K:1565–1571 — refused audio packets are put back and retried after 10 ms.
- K:1097–1124 — audio feed-ahead and acceptance logic.
- K:1211–1240 — corresponding video logic.
- K:1644–1650 — presentation callback advances the clock and establishes started state.

Kodi's 1.6-second gate is applied independently to previously accepted audio and video timestamps after playback starts.

Silo instead applies its gate when **inserting into the application queue** in `src/player/packet_queue.cpp:5–24`. That is a materially different control boundary.

At `f44f93d`:

- Initial queue filling bypasses the time gate until the first callback.
- Already queued packets can subsequently be submitted beyond the intended horizon.
- One rejected pending demux packet can prevent further reads for both streams.
- Audio submission capacity is limited by the UI loop.
- Video submission gets the first attempt, but audio still receives an attempt if video returns `BufferFull`. Simple video-first ordering is therefore only part of the problem.

**Changing which stream goes first cannot solve the throughput deficit.**

### The newer commit makes the throughput problem worse

`293cecf`, `src/main.cpp:790–799,1017–1031`, adds useful callback history but also changes the normal scheduler to submit only **one packet total per iteration**, selecting the lower PTS.

For the same DTS clip, the scheduler now needs approximately:

\[
93.75 + 23.976 = 117.726\text{ iterations/s}
\]

That requires an average iteration duration under 8.5 ms, including rendering, Wayland dispatch, demux, conversion and Feed.

At 60 iterations/s, submission alone would take approximately 21.6 seconds.

The later saved runs show a much smaller A/V submission skew, but substantially more polling intervals to cover the same media duration. That is consistent with slowing both streams together. The saved logs lack sufficiently reliable wall timestamps and binary identity to establish the exact regression magnitude.

The change also introduces three hazards:

1. A refused earliest-PTS stream monopolizes attempts while the other stream could accept data.
2. Equal timestamps favor audio, allowing it to precede initial video segment setup.
3. Treating the unknown initial presentation position as zero can deadlock streams whose first timestamp exceeds 1.6 seconds, and can prevent a zero-frame fixture from reaching EOF.

**Keep the telemetry from `293cecf`. Reverse the one-packet scheduler and unconditional zero-clock assumption.**

### Cheapest discriminating experiment

**Host**

Extract a scheduler behind a fake pipeline and fake monotonic clock. Replay actual packet traces at simulated main-loop intervals of 8, 12, 16, 25 and 50 ms.

Measure:

- Accepted packet rate.
- Minimum audio and video lead.
- Queue starvation.
- Inter-stream submission skew.
- Retry fairness.
- Time to submit each second of media.

The existing scheduler should fail deterministically on the 16 ms DTS case. A corrected scheduler must pass.

**TV**

Keep the original DTS file, original DV route, original codec parameters and EOS behavior. Change only submission scheduling.

Use a bounded multi-packet pump, initially allowing 8–16 Feed calls or approximately 1–2 ms of work per wake, whichever comes first. Preserve per-stream ordering, prioritize the stream with less accepted media ahead, and allow the other stream to progress when one refuses.

Use a provisional steady-state audio lead target of 250–800 ms and a 1.6-second upper horizon. Measure before optimizing these numbers.

**Confirmation:** sustained positive audio lead, approximately real-time progression, and uninterrupted audible audio.

**Refutation:** audio stays adequately supplied, yet output still stops at the same position. Move immediately to the codec, track and routing hypotheses below.

Do not use the existing `pressure` mode as definitive proof. It disables pacing, bursts up to 64 attempts and stops a burst on a refusal from either stream. It is a useful stress test with multiple confounding variables.

---

## 1.2 Silent AAC has a different signature

**Confidence: high that this deserves a separate investigation.**

I inspected `/tmp/samples/awaken-aac.mkv` as well.

| Property | DTS version | AAC version |
|---|---:|---:|
| Video packets | 264 | 261 |
| First audio PTS | +2 ms | **−21 ms** |
| Audio packets | 1,033 | 517 |
| Audio payload | 2,078,396 B | 209,916 B |
| Audio packet rate | 93.75/s | 46.875/s |
| Audio format | DTS 5.1 | AAC-LC mono, 48 kHz |
| AAC AudioSpecificConfig | — | `118856e500` |

The first 261 compressed video packets match individually between these two files. The AAC version lacks the final three video packets, so it is slightly different at the tail.

I independently decoded the AAC audio on the host. It contains a continuous signal at approximately −21 dBFS RMS across the full seconds of the clip. This eliminates the possibility that the AAC file itself contains eleven seconds of silence.

The saved AAC run tells another important story.

| Reported presentation PTS | Accepted audio packets | Reconstructed audio PTS | Lead |
|---:|---:|---:|---:|
| 0.793 s | 82 | 1.707 s | +0.914 s |
| 2.169 s | 161 | 3.392 s | +1.223 s |
| 10.010 s | 517 | 10.987 s | +0.977 s |

Source: `/tmp/awaken-aac-hold.log`.

Unlike the DTS run, the AAC stream was substantially ahead of presentation at these samples. Sustained submission starvation is a poor explanation for complete AAC silence.

### A significant Kodi discrepancy

Silo's `Packet::feedPtsNs()` in `src/player/packet_queue.hpp:30` chooses PTS, otherwise DTS, otherwise zero.

`src/player/load_payload.cpp:124–131` emits that value directly.

The actual output of Silo's demux path for the AAC fixtures was:

| Fixture | Initial emitted audio PTS |
|---|---|
| `awaken-aac.mkv` | −21, 0, 21 ms |
| `spike-av1.mkv` | −23, 0, 23 ms |
| `spike-vp8.mkv` | −23, 0, 23 ms |
| `spike-vp9.mkv` | −23, 0, 23 ms |
| `spike-clear.mkv` | Starts at zero after probing |
| `spike-long-aac.mkv` | Starts at zero after probing |

Kodi K:1094–1098 discards negative audio PTS at the Feed boundary.

Kodi also performs timestamp normalization earlier, in `DVDDemuxFFmpeg.cpp:950–980`, including handling timestamps immediately before the container start time.

Silo currently has neither equivalent normalization nor a consistent priming policy.

There is another source of inconsistent behavior. `src/player/demuxer.cpp:296–368` tries to software-decode the first video frame to recover HDR metadata, then performs an unchecked seek back to zero. The bundled build has the relevant H.264 and HEVC decoders, while the VPx/AV1 software decoders are absent.

This means the video codec can change which initial **audio** packets survive the probing and repositioning process.

That substantially weakens the earlier H.264 comparison.

### Cheapest AAC experiment

**Host**

Produce a packet trace before and after the HDR probe, recording:

- Original PTS and DTS.
- Container and stream start times.
- Packet duration.
- Skip-samples and priming side data.
- Final transmitted PTS.
- Selected stream index.
- First 20 packet sizes and payload hashes.

Run the exact Silo build against every relevant fixture.

**TV**

Perform a single-factor A/B experiment.

- A uses the current behavior.
- B suppresses only negative initial audio packets at the Feed boundary, preserving the subsequent zero timestamp.

Expected AAC packet totals for B are 516 for the 4K remux and 87 for the 88-packet synthetic fixtures.

Keep codec JSON, video payload, ordering, pacing and EOS identical.

**Confirmation:** AAC becomes audible, or previously stalled VPx/AV1 starts consistently producing video.

**Refutation:** startup and output remain identical across repeated runs.

Do not permanently discard priming packets merely because this experiment succeeds. The production implementation should establish a common media timeline, account for encoder delay and preserve necessary preroll. Independently zeroing audio and video timestamps would damage synchronization.

---

## 1.3 Ranked remaining audio hypotheses

The rankings below are specific to the observed symptoms. Several defects may coexist.

| Rank | Hypothesis | Cheap host experiment | Cheap TV experiment | Decisive evidence |
|---|---|---|---|---|
| P0 | DTS submission starvation | Replay the measured 93.75 packets/s trace | Bounded multi-packet pump | Positive lead restores sustained sound |
| P0 | AAC negative timestamp or priming handling | Trace first packets through the actual demuxer | Suppress negative initial audio only | Audio or video startup changes reproducibly |
| P0 | Incorrect initial track selection | Assert accepted stream IDs against the Load track | Two distinct continuous tone tracks | Only selected tone is present from startup |
| P1 | Wrong AAC declaration or elementary framing | Validate ASC, object type, rate, channel configuration and packet framing | Matched raw AAC versus genuinely ADTS-framed AAC | One framing works consistently |
| P1 | Incomplete audio initialization or sink routing | Compare actual Kodi route and generated Load JSON | Same file, same sink, Kodi versus Silo | Track absent, rejected, muted or routed differently |
| P1 | Short-stream preroll or EOS dependency | Fake pipeline withholding frames until drain | Send EOS once at real EOF even with zero frames | Short files release frames only after EOS |
| P1 | Audio buffering thresholds | Calculate delivered bytes versus playback time | Vary one source-buffer parameter | Startup or underrun tracks measured occupancy |
| P2 | Play/rate/state ordering | Replay inline and delayed callbacks | Explicit normal-rate audio-output experiment | Audio starts only after the missing state transition |
| P2 | Decoder-specific or firmware-specific limitation | Matched codec, duration, resolution and audio fixtures | Controlled 1080p and 320×180 comparison | Failure remains tied to a specific combination |
| P2 | Premature EOS | Record request and completion positions | EOF-based versus delayed EOS | Output stops at the EOS event rather than earlier |

### A. Initial audio selection is currently wrong

`src/main.cpp:625–672` selects the first audio stream to build the Load declaration.

However, `src/player/demuxer.hpp:140` initializes `selectedAudio_` to `-1`, and the only call to `selectAudioStream()` in `main.cpp` occurs after a successful switch at line 825.

`src/player/demuxer.cpp:392–397` therefore allows every audio stream through initially.

The H.264 clear fixture has two AAC tracks. After the probe, Silo emits 87 packets from each, producing the familiar total of 174.

Those are being submitted under a single audio declaration.

That invalidates this fixture as an audio-success control and can produce duplicate timestamps, incompatible elementary streams, audible corruption, or decoder failure.

There is corroborating evidence in `/tmp/spike-switch-tight-run.log`: an `INT_ERROR Audio Codec Not Supported` appears before the switch. Later an empty `STR_ERROR` obscures the useful message.

The progress history at `progress.md:203–208` repeatedly describes these errors as non-fatal.

**Reverse that classification immediately.** An audio decoder error in an audio-switch test is a failed audio test, even when video continues.

Required changes:

- Choose exactly one supported audio stream before the first normal demux read.
- Set `activeAudioStream` immediately.
- Reset selection on close and reopen.
- Reject any audio packet whose stream index differs from the active selection.
- Skip unknown and data streams explicitly.
- Never submit audio when audio was undeclared.
- Test three-track files as well as two-track files.

The current switch path also hardcodes `"AAC"` and constructs AAC options regardless of the actual target codec, `src/main.cpp:810–825`.

A successful `changeAudioCodec()` return after demux has already reached EOF can produce a false switch success without a single new-track packet being played.

A valid switch gate needs distinct audible track markers, a post-switch target packet counter, fresh target PTS, no reload, and verification that the previous track has stopped.

### B. Codec JSON and wire format require a proper parity audit

The new options in `f44f93d`, `src/main.cpp:646–672`, are generally headed in the right direction.

Compare against Kodi K:850–947.

| Behavior | Kodi | Silo at `f44f93d` |
|---|---|---|
| AAC channels | Declared | Present |
| AAC profile | FFmpeg profile + 1 | Present |
| AAC frequency | Parses ASC when available, kHz | Uses stream sample rate |
| AAC framing | Raw with extradata, otherwise ADTS | Same heuristic |
| DTS | `dtsInfo` | Present |
| DTS-ES | `DTSE` | Conditional implementation |
| DTS:X | `DTSX` for specific profiles | Conditional implementation |
| E-AC3 | `AC3 PLUS`, `ac3PlusInfo` | Basic implementation |
| E-AC3 Atmos | Channel adjustment and immersive flag | Incomplete |
| Plain AC3 | Plain AC3 route | Adds `ac3PlusInfo` as well |
| AC4 | `ac4Info` | Missing |
| Opus | `opusInfo` including encoded header | Missing |
| Audio absent | `needAudio=false` | Present |
| Audio present | Omits explicit positive `needAudio` | Sends `needAudio=true` |

Two important qualifications:

1. The actual `awaken-girl` sample is ordinary DTS profile 20. `DTSX` and `DTSE` naming cannot explain its failure.
2. Both measured AAC ASC values are consistent with their declared AAC-LC sample rates. Merely adding an ASC parser is unlikely to repair these particular samples.

I would test the following in order:

1. Exact baseline with a single selected audio stream.
2. Omit positive `needAudio`, matching Kodi K:653–668.
3. Negative-PTS experiment.
4. Mono versus stereo AAC-LC at the same 48 kHz.
5. Raw AAC versus correctly constructed ADTS AAC.
6. Matched E-AC3 control.

Change one variable per run.

Do not invent an undocumented AAC JSON field or simply relabel raw AAC bytes as ADTS.

Also note that `f44f93d` includes multiple substantive changes beyond its commit title. Earlier audio declaration results should be rerun against the current codec-option payload before being treated as current evidence.

### C. Audio routing remains unproven

Kodi K:205–207 conditionally adds DTS support.

`xbmc/platform/linux/WebOSTVPlatformConfig.cpp:75–124` contains capability logic. K:865–895 also makes the effective audio route depend on passthrough settings and codec support. Unsupported or non-passthrough clear audio may be decoded and encoded as AC3 or E-AC3.

Consequently, “Kodi plays this file” is insufficient evidence that Kodi is sending Starfish the identical compressed audio stream.

The reported model `edidType=TrueHD+dts` is useful capability evidence. It does not establish the active physical output route, current sink, passthrough configuration, actual negotiated format or volume.

The cheapest meaningful control is the same known-signal fixture played through:

- Kodi with the existing owner settings.
- Silo with its declared route.
- The same physical output device, volume and TV sound settings.

Capture the actual Kodi codec path, audio-output setting and effective codec. Record the TV's current internal-speaker, ARC/eARC or other sink selection.

If needed, compare another sink in a separate owner-approved diagnostic. Do not silently change the owner's persistent audio preferences.

One additional complication: the decoded DTS sample is very quiet through much of its opening, with front-left RMS around −55 dBFS in the early section and some channels quieter still. The remuxed AAC control contains a much stronger continuous signal.

The original subjective report remains authoritative for playback failure. For repeatability, add a known-level audio fixture with numbered spoken markers every second.

### D. `srcBufferLevelAudio` is already configured for 2 MiB

This is not a missing Kodi constant.

Kodi K:78–86,696–705 and `src/player/load_payload.cpp:98–110` agree:

| Setting | Value |
|---|---:|
| Audio source minimum | 1 MiB |
| Audio source maximum | 2 MiB |
| Video source minimum | 1 MiB |
| Video source maximum | 8 MiB |
| Additional queue levels | Zero |
| Prebuffer bytes | Zero |

The measured DTS file contains less than 2 MiB of audio in its entirety. The AAC remux contains approximately 205 KiB.

At 1.6 seconds of feed-ahead, the expected audio payload is only about 302 KiB for DTS and 30 KiB for the AAC remux.

That makes the runtime interpretation of the minimum interesting. It does not establish that the minimum is a mandatory preroll threshold.

**Experiment:** obtain real audio-buffer occupancy first. Then, if it demonstrates a startup or refill threshold problem, change only the audio source minimum in an experimental build while keeping the maximum and all other settings unchanged.

If behavior does not change, restore Kodi's values immediately. Do not spend days sweeping buffer sizes blindly.

### E. Play, Pause and normal-rate output

Kodi K:1666–1687 performs setup at `LOADCOMPLETED`, calls `Play()` and starts processing workers.

K:505–529 also shows that normal-speed handling invokes `Play()` and `SetPlayRate` with an enabled audio output and rate 1.0.

Silo calls `Play()` from the completion callback and treats a successful return as sufficient to mark the pipeline playing, `src/player/starfish_pipeline.cpp:499–575`.

The existing correction that prevents Feed before a successful Play call is valuable.

Remaining questions:

- Does PLAYING arrive?
- Does PAUSED or a buffering state arrive shortly afterward?
- Does the pipeline report an active audio track?
- Is normal-rate audio output enabled?
- Does a Pause/Play transition restore sound?
- Does Kodi execute an additional speed transition on this actual route?

Run an explicit normal-rate experiment only after obtaining the full callback chronology. A permanent extra Pause/Play sequence would obscure the underlying state problem.

---

## 1.4 VP8, VP9 and AV1 with declared AAC

The existing experiments establish a real interaction, but the conclusion in the progress history is too broad.

The saved AV1 evidence includes:

| Run | Video packets | Audio packets | Frame callbacks |
|---|---:|---:|---:|
| `/tmp/a6d-av1-noaudio.log` | 30 | 0 | 10 |
| `/tmp/a6e-av1-vfirst.log` | 30 | 88 | 0 |
| `/tmp/a6f-av1-declonly.log` | 30 | 0 | 0 |
| `/tmp/a6h-av1-lateaudio2.log` | 30 | 88 | 10 |

The three synthetic VPx/AV1 fixtures share the same 44.1 kHz mono AAC-LC configuration and compressed audio content. Each emits the initial −23 ms audio timestamp through the Silo demux path.

However, the declaration-only case sends **no audio packets at all**. Negative audio PTS cannot explain that specific result.

Declaration-only also promises a track and deliberately never supplies it. Waiting for the promised stream is a plausible pipeline response.

There is a second circular dependency in `src/main.cpp:1059–1067`:

- The harness refuses to send EOS before `frameReady > 0`.
- A short pipeline may withhold output until it receives an end-of-input indication.
- The harness eventually reports a drain timeout.

The later scheduler's pre-first-frame 1.6-second gate can prevent even reaching this drain stage.

### Required controlled matrix

Build one 20–30-second set with a moving frame number, a changing color patch and an audible time marker. Keep duration, frame rate, container, timestamp origin and audio elementary stream controlled.

| Video | Audio | Purpose |
|---|---|---|
| H.264 1080p | AAC-LC stereo 48 kHz | Known general control |
| AV1 1080p | None | Video route control |
| AV1 1080p | Same AAC | Resolution-independent AAC test |
| AV1 1080p | E-AC3 | Codec-specific control |
| AV1 320×180 | Same AAC | Resolution comparison |
| AV1 320×180, 2 s | Same AAC | Duration comparison |
| VP9 1080p | Same AAC | Codec generalization |
| VP8 1080p | Same AAC | Codec generalization |

Run the first four before generating additional permutations.

Use the existing `spike-long-aac.mkv` as an inexpensive starting control. Its stereo 48 kHz track emits 938 packets across approximately 20 seconds and begins at zero after the Silo probe.

For the original short AV1 file, separately test EOS once immediately after genuine EOF and completion of all submissions, even if no frame callback has arrived.

Interpretation:

- Long AV1+AAC works, short fails → investigate preroll and drain.
- Stereo works, mono fails → investigate channel configuration.
- Normalized AAC works, negative AAC fails → investigate timestamp initialization.
- Real 1080p fails with AAC while matched E-AC3 works → investigate AAC route/configuration.
- All combinations fail only at 320×180 → scope the limitation to that geometry.
- Late attach produces video but no sustained audio → reject late attach as a solution.

The AV1 DV P10 plus E-AC3 result in `progress.md:473–480` establishes that a particular AV1/audio combination can produce a long callback progression. It does not prove that E-AC3 was audible or that AAC alone explains every earlier failure.

---

## 1.5 EOS is a secondary problem, and the current fix is incomplete

The observed DTS timeline strongly argues against premature EOS as the primary explanation for one-second audio. The problem is visible seconds before EOS is requested.

Nevertheless, the drain implementation still needs replacement.

`src/main.cpp:1015–1091` currently relies on:

- Application queues becoming empty.
- At least one frame callback.
- Presentation approaching the last submitted video timestamp.
- Synthetic time increments of 16 ms.
- Delayed unload after a completion flag.

Problems:

1. The last submitted video timestamp is not necessarily the greatest presentation timestamp.
2. Audio end time is not included.
3. A zero-frame pipeline cannot receive EOS.
4. `drainMs` is also reused for Load waiting.
5. Main-loop iteration counts do not measure elapsed time.
6. Remaining decoder, converter and encoder output is not modeled as an independent drain obligation.
7. Events can arrive synchronously before the request bookkeeping is armed.

Kodi K:1389–1394 sends `pushEOS()` when processing `VIDEO_DRAIN`. `VideoPlayer.cpp:1743–1765` provides the higher-level EOF/drain context.

`VIDEO_DRAIN` is an internal Kodi player message. Waiting for a hypothetical Starfish event of that name would be an implementation error.

I would model drain explicitly:

1. Demux reaches EOF.
2. Drain software filters, decoders, resampler and encoder as applicable.
3. Submit every remaining accepted-route packet.
4. Send one EOS for the current load/segment generation.
5. Observe completion, final presentation progress and applicable audio-buffer depletion.
6. Unload with a bounded real-time watchdog.

Test immediate input-complete EOS against the current delayed approach. If this firmware demonstrably terminates audible output early, introduce a measured firmware-specific condition. Do not stack additional arbitrary sleeps.

---

# 2. End-of-playback stutter

## 2.1 The input file does not show an obvious tail defect

I inspected the actual HEVC timestamps.

The video is reordered. Its initial decode-order PTS sequence includes:

```text
0, 167, 84, 42, ...
```

Its final submitted timestamps include:

```text
10970, 10928, 10886 ms
```

The maximum PTS is 10.970 seconds. The final packet's PTS is 10.886 seconds.

Sorted presentation timestamps have regular 41–42 ms intervals.

The final 24 video packets contain approximately 11.15 MB, comparable with the roughly 10.87–11.52 MB per second observed elsewhere in the sample.

I found no corresponding end-of-file timestamp discontinuity or exceptional compressed-data burst.

The saved TV log showing presentation parked at 10.886 seconds while DTS submissions continue is a much stronger lead.

### Ranked stutter causes

1. **Audio starvation and A/V synchronization disruption.**
2. **UI-coupled submission and synchronous work delaying feeds.**
3. **Final reordered HEVC pictures waiting for drain.**
4. **Video backpressure or decoder/render-queue behavior.**
5. **Overlay presentation or compositor scheduling.**
6. **Actual bitstream or DV decoder limitation.**

Investigate in that order.

## 2.2 `frameReady` is a sampled clock, not a decoded-frame counter

The owner clip contains 264 video packets but produces roughly 63–84 frame callbacks depending on the run.

That does not establish that 180–200 pictures were dropped.

Kodi K:1644–1655 uses the callback to update presentation time and coordinate other processing. Silo needs to establish the callback cadence on this firmware empirically.

For every callback, record:

```text
monotonicWallNs
presentationPtsNs
deltaWallNs
deltaPresentationNs
deltaWallMinusPresentationNs
lastAcceptedVideoPtsNs
lastAcceptedAudioPtsNs
videoQueueDepth
audioQueueDepth
droppedFrameEventValue
```

Then calculate three separate quantities.

**Playback rate**

\[
R=\frac{\Delta presentationPTS}{\Delta monotonicWallTime}
\]

**Audio/video submission lead**

\[
L_s=acceptedMediaEnd_s-presentationPTS
\]

**Callback timing residual**

\[
J=\Delta wall-\Delta presentationPTS
\]

Track the raw callback pairs. Rolling averages alone will conceal short stalls.

### Provisional diagnostic thresholds

These are investigation thresholds for this recovery, not owner-approved release budgets.

| Signal | Investigate when | Likely interpretation |
|---|---|---|
| Playback rate | Outside 0.95–1.05 over steady 2-second windows | Slow playback, clock instability or buffering |
| Callback gap | Greater than 2× control median or approximately 400–500 ms | Potential stall |
| Accumulated wall-versus-PTS drift | Greater than 100 ms over a stable 2-second interval | Timing defect |
| Audio accepted-end lead | Negative for more than approximately 100 ms | Audio submission is late |
| Video accepted-end lead | Near zero with an empty video queue | Application starvation |
| Video lead | Healthy while callback clock stalls | Investigate downstream pipeline |
| BufferFull | Repeated refusal on one stream with inadequate lead on the other | Retry fairness problem |
| Main-loop gap | Above 25–33 ms repeatedly | UI or synchronous work delaying playback |
| Dropped-frame event | Increasing during the observed stutter | Direct pipeline evidence requiring correlation |
| Swap duration | Frequent multiples of the actual display interval beyond baseline | Potential compositor/vsync pressure |

For 23.976 fps content, a picture interval is approximately 41.7 ms. For a 60 Hz UI, the nominal display interval is approximately 16.7 ms. These are different timing domains.

Use a healthy video-only run to establish callback cadence before declaring callback gaps defects.

## 2.3 The new timing counters are useful but incomplete

`src/platform/surface.cpp:421–433` now measures render and swap durations. `src/platform/rolling_timing.hpp` stores a 120-sample window.

Keep this work.

Its limitations matter:

- The 120-sample window can overwrite the stutter evidence during subsequent idle time.
- It excludes Wayland polling.
- It excludes demux, conversion and Feed.
- It excludes much of the screenshot path.
- It measures the GLES overlay, while Starfish presents through a separate plane.
- It does not identify which phase dominated a slow iteration.
- It does not record frame-to-frame wall gaps.

`Surface::captureFramePNG()` at lines 452–465 renders again, calls `glFinish`, reads the framebuffer, vertically copies it and encodes PNG synchronously.

A screenshot request can introduce a stall that the normal render/swap timing counters fail to capture.

**Disable screenshot polling during the performance baseline.** Run screenshot stress separately.

## 2.4 Cheapest stutter experiment

Use the original 4K file locally on the TV. Keep the video, HDR, DV and segment options identical.

| Run | Single changed factor |
|---|---|
| S0 | Existing scheduler |
| S1 | Corrected bounded scheduler |
| S2 | S1 with audio undeclared and audio packets discarded |
| S3 | S1 with EOF-based drain |
| S4 | S1 with static overlay drawing minimized |

The existing mutually exclusive spike modes are a confounder. Switching `hdr` to `noaudio` also changes HDR handling. Introduce independent diagnostic flags so that S2 actually isolates audio.

### How to interpret the results

- S1 resolves stutter → scheduling was causal.
- S1 still stutters, S2 resolves it → audio-clock or route interaction.
- Only S3 resolves the final freeze → investigate decoder drain and reordering.
- S4 resolves it, with correlated long main-loop gaps → overlay/compositor scheduling is implicated.
- All retain healthy leads and correct playback rate but show visible judder → capture the actual panel and compare with Kodi on the same display settings.

The final case cannot be established from the GLES framebuffer.

---

# 3. Full code and design audit

## 3.1 Architecture — keep the chosen platform, replace the harness

The core architectural decision remains reasonable.

FFmpeg demux → immutable elementary packets → Starfish BUFFERSTREAM → exported Wayland video plane → GLES/libass overlays is a credible solution for this TV.

I would retain:

- The C++20 native port.
- The pinned Kodi reference.
- The LG hardware pipeline.
- The FFmpeg demux ownership model.
- The exported video plane.
- The bounded packet queues and identical-head retry concept.
- The file-gated debug API.
- The deterministic UI model and host testing.

The implementation has accumulated too many responsibilities in `src/main.cpp`.

It currently manages playback state, hardware calls, device capability queries, demux, packet conversion, track routing, subtitle decoding, animation-related work, power-unaware looping, debug serialization, seeks and experimental playback policies.

**An approximately 1,100-line spike executable is now acting as the player architecture. Stop growing it.**

A sufficient replacement is small:

| Component | Responsibility |
|---|---|
| `PlayerSession` | Lifecycle, commands, transitions and playback generation |
| `DemuxWorker` | FFmpeg ownership, I/O, selection, bounded production |
| `FeedScheduler` | Fairness, pacing, backpressure and drain |
| `StarfishPipeline` | Firmware ABI and event translation |
| `PresentationClock` | Valid clock samples, discontinuities and segment-relative timing |
| `SubtitleRenderer` | Timed cue composition and texture updates |
| `PlaybackSnapshot` | Immutable state for debug and UI |

Avoid a framework rewrite. Extract the scheduler first and make it executable in the host suite.

## 3.2 Critical concurrency and lifetime findings

### P0 — unsafe debug-state reads

`src/main.cpp:437–495` installs a state provider that reads mutable playback state from HTTP worker threads.

The provider reads values including:

- `spike.stage`
- `spike.subtitlePackets`
- `spike.bitmapCues.size()`
- The subtitle decoder's counters
- `spike.framesAtSeek`
- `spike.error`

The cue mutex does not protect all corresponding writes. Vector inspection concurrent with growth is especially problematic.

This is C++ data-race territory. Debugging can change the behavior being debugged.

M2 has already introduced the correct direction in `src/platform/debug_server.cpp:238–249`, with `publishState()`.

**Complete that migration now.** Build a single typed snapshot on the owning thread, publish it immutably, and let HTTP readers copy or reference the published value.

Remove the legacy provider from the playback path afterward.

### P0 — callbacks retain an unguarded raw owner

`src/player/starfish_pipeline.cpp:103–107,484–575` passes `this` through the firmware callback trampoline.

Meanwhile:

- `load()` resets and replaces `api_` at lines 64–80.
- The destructor attempts a short unload and then frees it at lines 31–36.
- The callback reads `api_.get()` with no lifetime synchronization.
- The callback can itself invoke `Play()` and HDR methods.

There is no established callback-quiescence guarantee at timeout or reload.

A late callback can:

- Access a destroyed adapter.
- Mutate the next load's state.
- Start the wrong pipeline.
- Count an old completion against a new operation.

A statistics mutex alone cannot solve object lifetime.

Required architecture:

1. Give each load a generation and stable callback context.
2. Keep callback processing minimal, bounded and exception-safe.
3. Serialize pipeline operations under one owning execution context.
4. Track in-flight callbacks.
5. Invalidate old generations before accepting new work.
6. Establish callback quiescence before reclaiming memory.
7. If firmware quiescence cannot be established after timeout, explicitly enter a failed containment state and prevent unsafe reuse.

Retain the existing rule that external ABI calls must occur outside the statistics mutex. The earlier deadlock was real.

### P0 — EOS bookkeeping is still racy

`src/player/starfish_pipeline.cpp:254–263` increments `eosRequested_` **after** `pushEOS()` returns.

The callback at lines 520–524 calculates completion using the current request count.

If the firmware calls back synchronously during `pushEOS()`, the completion can be lost. In addition, `eosSettled` is not consistently reset before reuse.

`progress.md` Phase 16 claims this class of race is resolved. The implementation only addresses part of it.

Reserve a pending request before entering the ABI, reconcile its return value with any observed inline completion, and associate it with the current segment generation.

Since the firmware event does not supply an application request identifier, do not claim perfect attribution of late duplicate callbacks without a corresponding lifecycle fence.

Add shim tests for:

- Inline callback before return.
- Delayed callback after return.
- Rejected request.
- Duplicate callback.
- Old callback after a seek.
- Old callback after unload/reload.

### P0 — startup state is not safely reusable

`StarfishPipeline::load()` resets some startup state but leaves other presentation, completion and historical fields intact.

`onEvent()` can enter another Play call if duplicate `LOADCOMPLETED` arrives before the first Play returns. A PAUSED callback arriving during Play can also be overwritten by the successful return path.

Separate:

- Load accepted.
- Load completed.
- Play pending.
- Play accepted.
- Playing observed.
- Paused.
- Buffering.
- Draining.
- Failed.

Specify which events and commands are legal in each state. Reset per-load counters and timestamps separately from process-lifetime totals.

Do not turn every unexpected event into a fatal failure. Preserve and test its ordering.

## 3.3 Error handling and false-positive completion

Several places currently manufacture success.

- `starfish_pipeline.cpp:165–183` accepts any Feed result containing `"Ok"`.
- Lines 184–191 increment `feedErrors` without consistently incrementing overall errors.
- Unload timeout sets a text error without consistent counter treatment.
- `main.cpp:512–517` changes the stage on failure, but callers can continue working in the existing iteration.
- `main.cpp:484–487` inserts the failure reason only when the player JSON is exactly `{}`. Usually it is populated already.
- `main.cpp:419–421` logs a fixture-open failure and can leave the debug route presenting the healthy-looking hello screen.
- The main loop is infinite, including after several terminal failure paths.

A run can reach a failed or incomplete state while presenting deceptively ordinary `errors=0` telemetry.

Introduce a single authoritative result with explicit outcomes:

- `running`
- `passed_transport`
- `failed`
- `timed_out`
- `unsupported`
- `output_unverified`

Always retain the first causal failure, its stage and native result. Preserve subsequent errors separately.

An error must prevent further inappropriate Feed calls and initiate bounded cleanup.

## 3.4 ABI risk is concentrated and serious

`src/player/starfish_pipeline.cpp:266–291` uses `dlsym` and manually constructs an ARM C++ member-function pointer for `changeAudioCodec()`.

The previous correction to construct both words avoids one obvious invalid read. It does not establish that future firmware versions retain the same calling convention, object layout, symbol spelling or C++ standard-library ABI.

The SDK's Starfish header also exposes opaque internal layout and placeholder storage. The fallback in `starfish_pipeline.cpp:418–435` dereferences an internal `CustomPlayer` pointer and calls its pipeline methods.

Specific issues:

- `api->player.get()` can be null before dereference.
- `loadSpi_getInfo()` has a result that is ignored.
- Some underlying operations return void, so successful dispatch cannot establish successful application.
- `guarded()` catches C++ exceptions. It cannot catch invalid memory access.
- Firmware-dependent fallback behavior is insufficiently version-scoped.

Kodi K:1171–1192 performs the `setContentInfo` fallback only for webOS versions below 11. K:1611–1628 also illustrates explicit ABI-version handling.

Required recovery:

- Isolate all private ABI access in one translation unit.
- Record firmware, platform, symbol availability, ABI variant and capability-probe results.
- Prefer declared SDK symbols when available.
- Validate missing pointers and failed queries.
- Distinguish `attempted`, `dispatched`, `accepted` and `observed`.
- Add a hardware ABI smoke test before every firmware-version qualification.

The current TV remains an appropriate explicit target. Generalizing these assumptions to all LG sets would be premature.

## 3.5 Seek correctness is not established

`src/main.cpp:518–541` clears queues and seeks, then returns `true` even when flush or demux seek fails.

It arms a seek whenever demux seeking succeeds, including when pipeline flush failed.

The converter is reset only in DV-off mode. Other state needing discontinuity treatment includes:

- Native Annex-B conversion.
- Pending transcoded packets.
- Audio decoder and resampler delay.
- Presentation-clock validity.
- Queued subtitle events and bitmap cues.
- Feed-ahead watermarks.
- Pre-seek callbacks and pending EOS.
- Last accepted audio and video timestamps.

`starfish_pipeline.cpp:442–481` can also permit Feed after missing or deferred segment setup.

Kodi K:1151–1165 checks whether the converted stream can start decoding. K:1171–1208 resets feed and clock state around the new segment. Kodi B:937 onward contains relevant converter state handling.

The correct sequence is a transaction:

1. Stop submissions.
2. Invalidate the current segment generation.
3. Confirm flush.
4. Seek the selected demux stream.
5. Reset relevant converter and decoder state.
6. Reestablish a usable video decode boundary.
7. Apply time-to-decode and segment setup.
8. Resume eligible streams.
9. Confirm fresh presentation and audible synchronization.

A failed mandatory operation must abort the transition.

The two-second seek fixture provides evidence that some calls function. It is inadequate for a production seek qualification.

Require long-GOP forward and backward seeks, seeks from buffering, seeks near EOF, and repeated seeks with audio and subtitles active.

## 3.6 Audio transcoding is demonstrably incomplete

This is a second independently reproduced functional defect.

`src/player/audio_transcode.cpp:45–162` creates a decoder from codec name, sample rate and channel count without transferring complete audio codec parameters.

I exercised the existing transcoder against real raw AAC packets.

The AAC inputs failed on the first packet.

I then ran a separate FFmpeg decoder comparison using the same codec parameters and input files.

| Input | Decoder without complete codec parameters | Decoder initialized from stream parameters |
|---|---|---:|
| 4K AAC remux | First-packet failure | 516 decoded frames |
| Long stereo AAC | First-packet failure | 938 decoded frames |
| AV1 fixture AAC | First-packet failure | 87 decoded frames |

This directly implicates missing codec initialization, especially raw AAC extradata.

This finding concerns Silo's software transcoder. It does not establish the cause of native AAC failure inside Starfish.

Additional defects:

- Hardcoded 192 kb/s AC3 policy.
- Channel layout inferred from channel count.
- Output configuration may be incompatible with the selected encoder.
- Unchecked resampler and frame allocations.
- Negative conversion results can be silently discarded.
- Encoder send failures can still consume accumulated samples.
- `return any || true` is literally unconditional success.
- No complete decoder/resampler/encoder drain.
- Some output timestamps are constructed from accumulator state rather than encoded packet timestamps.
- No robust discontinuity reset.
- `main.cpp:636–672` can declare AC3 while constructing codec options from the original DTS or AAC source.
- Software decoder and BSF inputs alias ordinary string storage without an explicit FFmpeg input-padding guarantee.

My DTS transcode probe also produced 62 AC3 packets from 188 DTS packets, corresponding to 1.984 seconds at the encoded frame size, with no explicit final drain.

**Do not use this transcoder as the automatic escape hatch for the current audio problems.** Repair and qualify it independently, and preserve the original audio route whenever supported.

## 3.7 Demux and packet model

### Timestamp handling

`src/player/demuxer.cpp:71–72` converts chapter timestamps using chained integer multiplication.

With a nanosecond time base, ordinary starts greater than approximately 9.22 seconds can overflow the intermediate `int64_t` multiplication.

Use checked `av_rescale_q`-style arithmetic and explicitly handle unknown or invalid times.

The packet model also loses important information:

- Skip samples and priming.
- Full channel layout.
- Packet side data.
- Discontinuity indicators.
- Reliable distinction between unknown timestamp and legitimate zero after `feedPtsNs()`.

Keep original time-base values and normalized signed nanoseconds available for diagnostics. Define missing-PTS policy by stream type.

### HDR probe

`demuxer.cpp:296–368` decodes video during opening and then rewinds without checking the seek result.

Potential consequences include:

- Lost leading packets.
- Different timestamp origins depending on installed software decoders.
- Slow 4K startup on the TV.
- Expensive range requests.
- Broken startup for non-seekable input.

Replace destructive probing with packet-preserving inspection, preferably using metadata and a bounded replay buffer or an independent probe context where appropriate.

### Metadata validation

`demuxer.cpp:259–265` casts stream-side metadata without the size checks already used for some decoded-frame side data.

Validate pointer and size at every boundary.

### Byte accounting

The queue implementation's bounded FIFO and retained-head semantics are useful.

Keep them.

Extend accounting to include:

- Pending demux packet.
- Pending transcode suffix.
- Decoder/resampler accumulation.
- Subtitle events and images.
- Range buffers.
- Converted packet copies.
- Any post-accept packet-retention mechanism.

Bounded FIFO containers alone do not establish bounded playback memory.

## 3.8 Dolby Vision, HDR10+, HDR and bitstream conversion

### Native P7 evidence is weaker than claimed

`src/player/demuxer.cpp:103–131` has a substantially improved defensive DV classifier.

The current protections against invalid profile/codec combinations, P5 without a compatible base, ambiguous P7 and unimplemented AV1 DV-off stripping are worth retaining.

I inspected the converted `awaken-girl` bitstream and found 264 type-62 NAL units and 869 type-63 units.

That establishes the presence of RPU and wrapped enhancement-layer material after conversion. Multiple type-63 units may belong to one access unit.

It does not establish:

- Enhancement-layer processing by the hardware.
- Correct DV display-mode activation.
- Correct color mapping.
- FEL reconstruction.
- Absence of unintended base-layer-only playback.

Kodi K:619–626 derives the declaration from the video hint after converter setup.

K:950–985 explicitly enables P7 conversion when EL is present and the relevant conversion conditions hold, changing the signaled profile to 8 and clearing the EL flag. Kodi B:962–1003,1320–1348 contains the corresponding conditional conversion and layer-removal behavior.

Silo's native P7 approach is therefore a deliberate divergence from that Kodi route.

**I would preserve the native route while it is investigated.** Do not silently convert every P7 file to P8.1 to make counters easier to satisfy. Determine what Kodi actually does on the target build and what the panel displays.

The M1 plan explicitly mentions P7→P8.1, while later progress records native P7 as the supported route. Resolve this as an owner-visible engineering and fidelity decision.

### Remaining DV issues

- `demuxer.cpp:89–100,287–291` can turn malformed configuration into absent configuration.
- The tag guard covers `dvhe` and `dvh1`, leaving other metadata arrangements dependent on incidental detection.
- The classifier relies heavily on container flags rather than validating the actual fed access units.
- Compatible-base DV-off behavior must validate the base signal and resulting output.
- P10 AV1 metadata needs equivalent OBU-level scrutiny.
- A successful `setHdrInfo` call proves API dispatch, not successful panel mode selection.

### HDR10+

`src/player/bitstream.cpp:8–123,229–231` automatically strips selected HDR10+ prefix SEI.

The recent RBSP handling and malformed-SEI protection are good corrections.

Kodi K:976–977 also removes HDR10+ for webOS compatibility.

Nevertheless, stripping dynamic metadata changes the delivered signal. The project's own plan calls for owner disposition of that behavior.

Require:

- Exact before/after metadata counts.
- Preservation of unrelated SEI.
- Tests for multiple messages, escaping, malformed boundaries and mixed metadata.
- Verification that static HDR signaling remains correct.
- Explicit evidence of the resulting route.

Do not advertise HDR10+ playback when the application removes HDR10+ metadata.

### Converter contract

`bitstream.cpp:195–233` assumes immediate BSF output and joins returned packets into one output packet.

That is tolerable only for a narrowly verified filter contract. Generalized filters can have zero, one or multiple outputs and independent timestamps.

Use properly padded FFmpeg-owned packet storage and either establish this one-to-one invariant explicitly or implement normal send/receive/drain semantics.

## 3.9 Video plane and overlay correctness

The alpha fix is the most instructive failure in the entire project.

Before it, successful Load, Feed, callbacks, HDR metadata dispatch and unload were compatible with a completely invisible picture.

`src/platform/surface.cpp:360–368` now clears with alpha zero. Keep that correction.

Additional risks remain:

1. The transparent clear still uses nonzero RGB values.
2. `glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA)` uses the source-alpha factor for alpha as well, producing incorrect composited alpha for ordinary straight-alpha textures.
3. The video-plane crop uses the same UI dimensions for original, source and destination, `surface.cpp:232–246`.
4. The playback overlay still draws the hello/version texture.
5. The screenshot path reads the GLES surface without the underlying hardware video plane.

Use transparent black for playback, define an explicit straight/premultiplied-alpha convention, and verify compositing against reference pixels. Use an opaque appropriate background for the ordinary shell route.

Compare crop handling with Kodi `WinSystemWaylandWebOS.cpp:91–145` using 4:3, 16:9, 2.39:1 and 4K geometry fixtures with numbered edge markers.

`tools/tv_assert_frame.py:100–108` also needs an alpha-aware assertion. An RGB-only check can accept a transparent pixel that contributes nothing to the final panel image.

## 3.10 Subtitle implementation remains a spike

The text path demonstrates real FFmpeg and libass operation. That is valuable.

But the current output is far from the design's subtitle-fidelity requirement.

### Reproduced bitmap decoder lookup problem

`src/player/subtitle_decoder.cpp:42–70,96–104` relies on codec names and decoder-name lookup.

I verified that the bundled FFmpeg has bitmap decoders available by codec ID while the corresponding stream descriptor name lookups fail for the relevant PGS, DVD and DVB cases.

Use `AVCodecID` from demux inventory and `avcodec_find_decoder(id)`.

The ordinary unit suite prints:

```text
bitmap fixture spike-pgs.mkv absent; bitmap test skipped
```

The test then returns successfully. The test runner reports zero skipped cases.

This must become a failing required-fixture check or a separately visible unavailable capability.

### Additional fidelity errors

- FFmpeg's paletted subtitle representation requires correct channel interpretation. The existing byte-wise RGBA assumption can swap red and blue on little-endian ARGB palette data.
- PGS clear events and indefinite display durations need explicit handling.
- Multiple simultaneous bitmap rectangles need composition.
- `main.cpp:545–620` effectively selects individual active bitmap cues, with incomplete positioning/scaling behavior.
- The bitmap inventory retains historical cue data indefinitely.
- The libass compositing path reduces styling and colored image information into a simplified white coverage representation.
- Full-frame RGBA composition at 1920×1080 means approximately 8.29 MB per image before additional copies.
- `surface.cpp:436–443` copies the overlay, and rendering copies it again before texture upload.

Use actual libass color, alpha and image ordering, preserve outlines and shadow colors, upload only changed regions, and expire old cues safely.

Test color, overlapping rectangles, clear events, top/bottom placement, italics, forced subtitles, seek and long-duration memory growth.

## 3.11 Network playback is a separate release blocker

`src/player/range_avio.cpp:23–47,65–135,164–233` implements an effective small-file spike.

It is unsuitable for a production 4K streaming path in its present form.

Problems:

- A server returning HTTP 200 can cause the entire media body to be accumulated in memory.
- The response body grows before robust size validation.
- `Content-Range` parsing primarily extracts the total rather than verifying the returned interval.
- There is no adequate resource-version continuity check between requests.
- Each 256 KiB window creates a fresh curl handle.
- Requests block synchronously with a potentially very long timeout.
- There is no effective session cancellation integrated into this playback path.
- Redirect protocols and response constraints require explicit handling.

At around 11 MB/s, the observed 4K fixture would require approximately 43 sequential 256 KiB windows per second during ordinary playback.

A 115 KB test file does not exercise this behavior.

Required redesign:

- Persistent connection reuse.
- Bounded sequential read-ahead.
- Adaptive window sizes.
- Cancellation on stop and seek.
- Validated ranges and resource identity.
- Explicit bounded handling of non-range servers.
- Retry policy with deadlines.
- Separate network and media execution contexts.
- Tests spanning many windows, including delayed and malformed responses.

Do not investigate network starvation as the primary cause of the existing local-file DTS failure.

## 3.12 Resource ownership and lifecycle

### Luna configuration capture

`src/main.cpp:321–415` explicitly leaks a detached worker's handle, loop and context after a previous crash.

That workaround may be understandable during an initial spike. It cannot survive player productionization.

There is also a separate timeout lifetime problem:

- A private `GMainContext` is created.
- `g_timeout_add()` is used around a thread-default context push.
- The timeout is passed a pointer to a stack `LunaCtx`.
- The source is not explicitly destroyed after an early successful reply.

Use a timeout source explicitly attached to the intended context, with controlled cancellation, callback ownership and worker joining.

Reproduce the original unregister crash in a minimal isolated lifecycle test. Do not simply restore the sequence that previously caused core dumps.

### Wayland/EGL teardown

`surface.cpp:200–206` receives shell-state and close events but primarily logs them. The program continues its infinite loop.

Implement:

- Close and suspend handling.
- Stop and cancellation propagation.
- Controlled pipeline unload.
- Callback drainage.
- Release of exported video plane.
- Texture, shader and program destruction.
- EGL context, surface and display teardown.
- Wayland proxy and display cleanup.
- Explicit resume/recreation behavior.

`surface.cpp:467–476` should also handle display failures and dispatch newly read pending events promptly.

The M0 lifecycle debt recorded at `progress.md:134` remains open.

## 3.13 UI and M2 assessment

The M2 work is among the more disciplined parts of the repository.

Keep:

- `src/ui/element.*`
- Explicit focus edges.
- Deterministic layout and traversal.
- Frame-time-based focus animation.
- Typed remote keys.
- Bounded input FIFO.
- Parent-linked state projection.
- Host-side shell tests.

However:

- `main.cpp:437–501` still exposes the legacy hello/spike state and an input echo handler.
- A successful HTTP input response currently need not demonstrate a real shell action.
- `src/ui/layout.cpp:77–94` clips descendants to the parent rectangle even when `clipChildren` is false. Decide and test the intended overflow semantics.
- Layout arithmetic can overflow for extreme dimensions, accumulated gaps and offsets.
- Initial focus animation, removal of focused elements, disappearing graph targets and interruption during navigation need additional tests.
- `src/platform/remote_input.cpp` groups several physical OK key codes under one held state. A mismatched release deserves a regression test.
- The on-device Wayland keyboard path, focus loss/reset and key-repeat behavior remain unverified.

The design of the shell is reasonable. Its existence cannot compensate for a player that fails its primary job.

---

# 4. Observability and debuggability

## 4.1 Replace the current evidence model

The project needs distinct evidence levels.

| Level | What it establishes |
|---|---|
| E0 — Input | Correct fixture, streams, metadata and timestamps |
| E1 — Declaration | Correct Load and codec descriptions |
| E2 — Transport | Packets accepted and backpressure handled |
| E3 — Pipeline | Expected playback states, buffer behavior and advancing clocks |
| E4 — Output | Visible video, audible audio, correct synchronization and composition |
| E5 — Qualification | Repeated controls, recovery, lifecycle, soak and owner verification |

Most currently reported M1 passes are E2 or partial E3.

The alpha incident proves E3 does not guarantee E4.

I would retrospectively relabel historical results without deleting them.

## 4.2 Minimum `/state` additions

A proposed snapshot shape follows. Values are illustrative.

```json
{
  "run": {
    "id": "run-042",
    "gitSha": "f44f93d",
    "binarySha256": "...",
    "fixtureSha256": "...",
    "firmware": "33.31.68",
    "platformCode": 10,
    "elapsedMs": 5965,
    "snapshotSeq": 412
  },
  "session": {
    "generation": 1,
    "segment": 1,
    "stage": "playing",
    "playAccepted": true,
    "playingObserved": true,
    "firstFailure": null,
    "outcome": "running"
  },
  "video": {
    "streamIndex": 0,
    "codec": "H265",
    "width": 3840,
    "height": 2160,
    "lastAcceptedPtsNs": 7215000000,
    "maxAcceptedEndNs": 7382000000,
    "presentationPtsNs": 5965000000,
    "queuePackets": 18,
    "feedFull": 4
  },
  "audio": {
    "streamIndex": 1,
    "sourceCodec": "dts",
    "wireCodec": "DTS",
    "profile": 20,
    "channels": 6,
    "sampleRate": 48000,
    "lastAcceptedPtsNs": 4098000000,
    "acceptedLeadMs": -1867,
    "presentedPtsNs": null,
    "bufferUsedBytes": null,
    "bufferTotalBytes": null,
    "trackSelected": null
  },
  "output": {
    "windowExported": true,
    "overlayClearAlpha": 0,
    "videoVisibleVerified": null,
    "audioAudibleVerified": null
  }
}
```

The `null` values are important. Unknown data must remain unknown.

### Additional required groups

**Per stream**

- Demuxed, selected, deliberately skipped, converted, queued and accepted counts.
- Packet sequence, original PTS/DTS/duration and submitted PTS.
- First and last timestamps.
- Maximum accepted end timestamp.
- Current and minimum submission lead.
- Queue bytes, packet count, duration and high-water marks.
- Refusal counts split by `FullBytes`, `FullPackets`, `TooFarAhead`, ABI `BufferFull` and pipeline-not-ready.
- Cumulative and longest refusal intervals.
- Last successful Feed wall timestamp.
- Per-second compressed bytes and packets.
- Timestamp regressions and missing timestamps.

For reordered video, retain both decode-order submission timestamps and presentation watermarks. Never sort HEVC packets into PTS order.

**Codec and route**

- Source codec ID, name, profile, level and codec tag.
- Effective wire codec.
- Channel count and actual layout.
- ASC length and relevant parsed details.
- Raw, ADTS or LATM framing.
- Passthrough or transcode.
- Selection reason.
- Capability evidence and active output route.
- DV profile, compatibility ID, BL/EL/RPU flags.
- Detected and removed metadata counts.
- Effective HDR signaling.
- Actual Load payload hash and sanitized payload.

**Transitions**

- Request, acceptance and event times for Load, Play, Pause, flush, seek, segment, EOS and Unload.
- State before and after every transition.
- Generation and segment IDs.
- All native boolean returns.
- Exact raw Feed result classes.
- First error, latest error and bounded error history.

**Performance**

- Render, swap and whole-loop timing.
- Wayland wait.
- Screenshot duration.
- Demux duration.
- Conversion duration.
- Feed duration per stream.
- Queue-fill duration.
- Callback interarrival.
- RSS and memory high-water mark.
- Network throughput, range fetch latency and read starvation.

## 4.3 Use the Starfish APIs already visible in the SDK

The inspected SDK `starfish-media-pipeline/StarfishMediaAPIs.h:43–47` declares useful candidates:

- `getCurrentPlaytime`
- `getVideoRenderQueueLength`
- `getAudioBufferSize`
- `getVolume`
- `getMediaID`

Probe symbol availability and actual return behavior on this firmware.

Call them from the pipeline owner, sample at a low rate initially, and measure call latency. Establish units and semantics before using them as assertions.

Kodi K:1295–1343 obtains certain queue measurements through underlying GStreamer elements. Replicating those private internals should be a later option if the declared API proves insufficient.

### Capture audio-related callbacks

The SDK event declarations around lines 81–116 include events for:

- Audio information.
- Audio track information.
- Number of audio tracks.
- Selected tracks.
- Source information.
- Buffer events.
- Need-data and enough-data states.
- Buffer-low and buffer-full states.
- Dropped frames.
- Errors and state changes.

Kodi K:1630–1665 logs raw callback type, number and string.

At `f44f93d`, Silo ignores most of these events.

The trail in `293cecf` is an improvement, but a 40-event window is inadequate on a long run. Preserve startup events separately and provide a bounded chronological trace with monotonic time and sequence numbers.

Avoid truncating UTF-8 strings at arbitrary byte offsets before JSON serialization. Test malformed callback text and unknown event IDs explicitly.

The recent `/tmp/awaken-events.log` contains HTTP 500 responses followed by successful polls. That is a debug reliability failure worth investigating. The available output does not establish its cause.

## 4.4 Be honest about audio presentation PTS

An important limitation: Kodi's `VideoPlayerAudioWebOS.cpp:83–86` returns the shared pipeline clock.

That is not independent proof of decoded audio reaching the speaker.

Unless the firmware exposes a verified audio presentation clock, retain separate fields for:

- Audio submitted PTS.
- Audio buffer occupancy.
- Shared pipeline presentation PTS.
- Independently measured audio output PTS, when available.

Never copy video presentation PTS into an audio-presented field to satisfy an assertion.

## 4.5 Recover automated output verification

The project explicitly requires on-TV debugging without a human continuously present. That remains achievable for many checks.

There is a hard boundary in the current implementation:

**The exported video plane and physical speaker output are outside the GLES readback path.**

Add a diagnostic media fixture containing:

- A moving high-contrast frame number.
- A changing color region.
- A visual flash at each second.
- A simultaneous audio chirp.
- Spoken time or track identifiers.
- A distinct final visual and audible marker.

Automated tests can then correlate:

1. Expected media events.
2. Submitted timestamps.
3. Starfish callback and buffer state.
4. Available external output observations.

If the owner wants automated physical verification, a fixed camera and microphone observing the panel can perform this without accessing protected internal video buffers. The measurements need calibration against Kodi on the same setup.

Until that exists, retain a small owner verification gate covering:

- Visible picture throughout.
- Audible audio throughout.
- Synchronization.
- Smooth movement and final seconds.
- Expected HDR/DV appearance.
- Subtitle composition.

Do not automatically promote output-unverified runs to PASS.

## 4.6 Replace the current TV runner's success criteria

`/tmp/fastrun2.sh` is useful for iteration speed and unsuitable as a qualification runner.

It currently:

- Leaves room for stale experimental flags.
- Downloads without a strong verified fixture identity.
- Does not establish reliable binary identity.
- Polls approximately once per second.
- Discards much of the available state.
- Can reach its final `COMPLETE` message after timeout or failure.
- Holds the application open after the player has already unloaded.
- Removes core files during cleanup.
- Contains persistent debug credentials.

I also found a saved run where the final fixture size no longer matched the media implied by its playback counters. Concurrent runner activity or a subsequent fixture replacement can explain this. Either way, artifact identity is insufficient.

Replace it with a runner that:

1. Acquires an exclusive device-run lease.
2. Verifies previous process closure.
3. Archives existing diagnostic evidence before cleanup.
4. Stages the exact binary and fixture.
5. Verifies both hashes and the selected independent flags.
6. Generates a unique run ID.
7. Waits for that exact run ID to appear in `/state`.
8. Saves full JSON snapshots with host and device monotonic timestamps.
9. Retrieves a final frozen trace.
10. Applies explicit acceptance assertions.
11. Returns nonzero on timeout, HTTP failure, crash, mismatch or rejected criteria.
12. Archives useful crash evidence.
13. Performs cleanup after artifact collection.

Keep credentials out of runner source and committed artifacts. Preserve the owner-approved file-and-token debug gating and loopback default.

---

# 5. Prioritized recovery plan

I recommend a playback stabilization cycle before continuing normal milestone development.

The initial goal is narrow: **one trustworthy, repeatable 4K playback path with continuous audio and smooth completion, plus a controlled AAC explanation.**

## P0.1 — Restore trustworthy host gates

**Hypothesis:** the ordinary green suite is masking undefined behavior and missing capabilities.

**Exact work**

Fix `tests/unit/test_load_payload.cpp:131–141`.

The test takes a reference into a JSON object:

```cpp
auto& c = j["args"][0]["option"]
           ["externalStreamingInfo"]["contents"]["DolbyHdrInfo"];
```

It later assigns a different JSON object to `j`. That destroys the old object referred to by `c`.

The subsequent assignment to `c` writes through a dangling reference. C++ references do not rebind.

Use separate immutable parsed objects and references for the P7 and P10 cases.

Make required bitmap fixtures mandatory and expose unavailable fixtures honestly.

**Gate**

- Full ordinary suite passes.
- Full ASan/UBSan/LSan gate passes.
- Full Valgrind gate passes.
- No required fixture silently returns early.

**Stop rule**

No milestone merge while the current sanitizer finding remains.

The actual audit logs are retained outside the repository in `/tmp/silo-review.R3PPoCEx/`, including `leak.log` and `val.log`.

## P0.2 — Repair evidence collection

**Hypothesis:** the current runner and debug snapshot can conceal the first actual fault.

**Exact work**

- Implement the run identity and snapshot changes in §4.
- Migrate the spike to immutable publication.
- Capture the complete event chronology.
- Record both stream leads and real elapsed time.
- Freeze statistics at completion.
- Preserve first failure and terminal status.
- Split instrumentation from behavior-changing patches.

**Gate**

A deliberately bad codec, missing file, zero-frame timeout and rejected Feed each produce distinct machine-readable failure outcomes. A concurrently polled host test remains race-free under an appropriate thread-sanitized build.

**Stop rule**

Do not run a large media matrix until the runner reliably distinguishes a failed case from a completed script.

## P0.3 — Correct audio selection and route construction

**Hypothesis:** invalid initial audio selection and mismatched descriptors contaminate baseline tests.

**Exact work**

- Select one initial track.
- Filter all non-selected streams.
- Introduce one typed audio-route descriptor used by Load, late attach, switching and software output.
- Reject unsupported route combinations explicitly.
- Record source and wire codec independently.
- Implement a host invariant that every fed audio packet belongs to the declared active route.

**Gate**

The 174-packet mixed-track control becomes a single selected track with the expected packet count. The other track contributes zero packets until an explicit switch.

**Stop rule**

Any unexplained audio decoder error blocks the audio gate. No more classification as harmless solely because video progresses.

## P0.4 — Replace the scheduler

**Hypothesis:** the current UI-coupled scheduler causes DTS starvation and contributes to slow or irregular video.

**Exact work**

Extract the following policy into host-testable code.

1. Bound producer memory independently of presentation pacing.
2. Start from the first valid segment timestamp.
3. Establish initial video segment setup before releasing dependent audio.
4. Pump multiple eligible packets per wake.
5. Compare each stream's accepted media lead to its own target.
6. Preserve decode order within each stream.
7. On `BufferFull`, retain the identical head and back off only that stream.
8. Give the other stream a chance to progress.
9. Avoid unbounded work per wake.
10. Use a monotonic timer or wakeup for the next eligible submission.
11. Decouple blocking demux and rendering from sustained Feed progress.

A single serialized pipeline owner is a reasonable starting implementation. Kodi's separate workers establish the required independence, but Silo need not duplicate its entire threading architecture immediately.

**Host gate**

Test 24/60 fps video, 46.875/93.75 packets/s audio, irregular UI cadence, reordered video, startup offsets, asymmetric buffer refusals, seek and drain.

The scheduler must demonstrate stable positive lead after startup while retaining packets correctly and maintaining bounded memory.

**TV gate**

Run the original `awaken-girl` DTS file three times.

Require:

- Continuous audible audio using a verified control.
- Video visible throughout.
- No sustained negative audio lead.
- No persistent clock slowdown.
- No end freeze.
- No unexplained pipeline error.
- Fresh EOS completion and clean unload.

**Stop rule**

If accepted lead remains positive and output still drops at approximately one second, stop scheduler tuning and move to native audio initialization and sink routing.

## P0.5 — Resolve AAC with bounded A/B tests

**Hypothesis:** AAC startup depends on priming timestamps, declaration shape, or track initialization.

**Exact work**

Run the following initial device batch after P0.2–P0.4.

| Run | Fixture | Changed factor |
|---|---|---|
| A1 | Long H.264 stereo AAC | Baseline |
| A2 | 4K mono AAC | Baseline |
| A3 | Same 4K AAC | Exclude negative initial PTS |
| A4 | Same 4K AAC | Kodi-style omission of positive `needAudio` |
| A5 | Same video, stereo AAC | Channel configuration |
| A6 | Matched 1080p AV1 AAC | Real-duration AV1 |
| A7 | Same AV1 video, E-AC3 | Audio codec |
| A8 | Original short AV1 AAC | Explicit EOF drain with zero-frame allowance |

Use the same corrected scheduler and equivalent video declaration throughout.

**Gate**

A repeatable hypothesis-specific difference, verified in at least two additional runs, and one sustained audible AAC path.

**Stop rule**

After eight exploratory runs, stop changing independent configuration fields. Examine the actual audio callbacks and Kodi route before adding a second batch. If a working/reference Kodi trace shows a different wire codec, test that difference explicitly.

## P0.6 — Repair drain and the stutter

**Hypothesis:** final HEVC reordering, late audio and synthetic drain time combine into an end freeze.

**Exact work**

- Replace `+=16` timers with actual monotonic deadlines.
- Track accepted end timestamps separately from last packet timestamps.
- Make converter and encoder completion explicit.
- Implement request-before-call EOS bookkeeping.
- Permit genuine EOF drain before the first frame where necessary.
- Run the S0–S4 stutter investigation.

**Gate**

- Real-time progression through the original 11-second sample.
- No multi-poll presentation plateau before completion.
- Correct final visual and audio markers.
- One valid EOS request per segment.
- Clean unload.
- No new dropped-frame burst relative to control.

**Stop rule**

If decoupled local playback with healthy leads still stutters, stop application-side pacing modifications. Investigate downstream queue depth, segment behavior, display cadence and the actual video route.

## P1.1 — Establish lifecycle safety

**Hypothesis:** the current one-shot launch behavior conceals callback and cleanup defects.

**Exact work**

Implement load generations, stable callback state, deterministic shutdown, Luna source ownership and surface cleanup.

Exercise:

- 20 consecutive load/play/unload cycles.
- Ten launch/close cycles.
- Five suspend/resume cycles.
- Failed Load.
- Missing exported window.
- Close while loading.
- Close while draining.
- A late callback after an invalidated generation.

**Gate**

No crashes, stale callback updates, leaked visible planes, permanently held service connections or unexplained monotonic memory growth.

**Stop rule**

A failure that jeopardizes process or callback lifetime takes precedence over additional codec qualification.

## P1.2 — Establish real switching and seeking

**Hypothesis:** current successful call counters are masking missing media continuity.

**Exact work**

Use a 60-second fixture with two distinguishable tracks and visual timestamp markers.

Perform switches at 5, 12 and 30 seconds.

Verify:

- Source and target track IDs.
- Accepted target packets near current playback time.
- Target sound.
- Absence of overlapping old audio.
- Load count remains one.
- No restart or silent fallback.

Then perform repeated forward and backward seeks with active subtitles and audio.

**Gate**

Each transition produces fresh correct output and visibly distinguishes success from failure.

**Stop rule**

If the firmware rejects the supported no-restart route, record a platform blocker and its exact evidence. The owner decides any product-level fallback.

## P1.3 — Qualify software audio conversion

**Hypothesis:** missing parameters and incorrect drain account for current AAC transcoder failure and potential tail loss.

**Exact work**

- Transfer full codec parameters to the decoder.
- Preserve padded packet storage and relevant side data.
- Carry actual channel layout.
- Negotiate encoder-supported formats.
- Implement complete send/receive/drain state.
- Account for decoder and encoder delay.
- Build Load options from encoded output.
- Decode generated output independently and compare duration, channel layout, signal content and timing.

**Gate**

The actual AAC and DTS inputs produce correctly timed, independently decodable output with no unexplained discarded samples and stable seek behavior.

**Stop rule**

No automatic selection of this path until it passes. No owner-quality decision based on convenience.

## P1.4 — Requalify HDR and Dolby Vision

**Hypothesis:** existing callback passes conceal output or metadata-route differences.

Use P5, P7, P8.1, P8.4, P10, HDR10 and HLG controls.

Require individual evidence for:

- Metadata parsing.
- Actual bitstream route.
- Load declaration.
- Panel mode.
- Color and geometry.
- Continuous audio wherever present.
- Smooth playback.
- Seek and completion.

Add known incompatible combinations to the rejection matrix.

**Stop rule**

Keep ambiguous routes explicitly unavailable until verified. Do not silently remove DV layers, downgrade resolution or disable HDR to turn an existing test green.

## P1.5 — Repair subtitles and network playback

These can proceed independently once the local playback baseline is reliable.

For subtitles, require genuine bitmap decoder resolution, colored composition, correct cue expiration and independently checked placement.

For networking, require a multi-window, high-bitrate fixture with cancellation, delayed responses, range failures and seek recovery.

Neither should be qualified using the current two-second clear fixture alone.

## P2 — Resume M2 in a controlled order

I would resume the remaining M2 plan in this sequence:

1. Complete immutable playback snapshot publication.
2. Wire the real Wayland keyboard listener and shell input handler.
3. Implement `--headless` with the same shell and input processing.
4. Extract shared rendering and establish alpha-aware goldens.
5. Add concurrency, shutdown and rapid-input integration tests.
6. Initialize OpenWiki with verified architectural decisions, known limitations and reproducible evidence.
7. Perform actual TV shell/focus verification.

The first item directly helps playback recovery and can proceed immediately. The remainder should be secondary to the P0 player work.

Do not start M3 product screens while M1's basic playback qualification remains unresolved.

---

# 6. Release risks, cleanup and restoration of trust

## 6.1 Reset the milestone status

My assessment of the current state is:

| Area | Status | Reason |
|---|---|---|
| Cross-toolchain | Green | Reproduced successful linking |
| EGL/Wayland shell bring-up | Green for basic bring-up | Owner-visible output achieved |
| Exported plane | Amber | Alpha fixed, geometry and lifecycle incomplete |
| FFmpeg local demux | Amber | Broad functionality, timestamp/probe issues |
| Starfish transport | Amber | Real acceptance and callbacks, lifecycle risks |
| Playback scheduling | **Red** | Demonstrated DTS deadline failure |
| DTS audio | **Red** | Owner reports early termination |
| AAC audio | **Red** | Silence and startup interaction |
| AV1/VPx plus audio | **Red** | Unresolved matrix |
| Software audio conversion | **Red** | Reproducible AAC decoder failure |
| Audio switching | **Red** | Initial mixed tracks and incomplete output proof |
| Seek | Amber/red | Some successful landings, incorrect failure handling |
| DV/HDR | Amber | Significant transport evidence, incomplete output verification |
| Text subtitles | Amber | Real library path, incomplete fidelity |
| Bitmap subtitles | **Red** | Missing fixture and decoder resolution defect |
| Range streaming | **Red for production** | Unbounded fallback and blocking transport |
| Debug API | Amber | Useful foundation, unsafe playback publication |
| M2 UI model | Green for host scope | Runtime integration incomplete |
| Lifetime/leak gate | **Red** | Reproduced ASan and Valgrind failures |
| M1 overall | **Red** | Exit criteria unmet |
| M2 overall | In progress | Host scaffolding only |
| Cutover | **No-go** | Existing web application remains the daily driver |

## 6.2 What I would delete, retain and rewrite

| Action | Item |
|---|---|
| Retain | Starfish BUFFERSTREAM architecture |
| Retain | Immutable packet and identical retry-head semantics |
| Retain | Defensive DV profile classification |
| Retain | Host UI tree, focus and deterministic layout |
| Retain | New render/swap measurements |
| Retain | Callback trail concept from `293cecf` |
| Delete after replacement | One-packet-per-frame submission |
| Delete | Counter-only definitions of playback success |
| Delete | Synthetic `+=16` timing |
| Delete | Hardcoded AAC switch route |
| Delete | Unconditional `any || true` success |
| Delete after migration | Legacy worker-thread playback state provider |
| Delete from production paths | Overwrite-after-accept and pressure experiments |
| Delete from runner | Unconditional completion message and automatic core destruction |
| Rewrite | Player stage machine |
| Rewrite | Session and callback lifetime ownership |
| Rewrite | Initial stream selection and codec route builder |
| Rewrite | Audio conversion initialization and drain |
| Rewrite | Range transport for bounded production streaming |
| Rewrite | Subtitle composition and update path |
| Consolidate | Load, attach, switching and transcode option construction |
| Consolidate | Playback observations and terminal failure handling |

Do not spend this recovery cycle building a general-purpose plugin system, a complex asynchronous framework, a full application-wide event bus or an elaborate capability negotiation engine.

The first scheduler and state machine can remain small enough to inspect completely.

## 6.3 Packet lifetime still needs stronger evidence

`progress.md:200–201` concludes that overwriting 206 accepted packets with `0xFF` on a short fixture proves immediate synchronous consumption.

That evidence is useful but narrow.

It covers a particular codec, fixture, pressure level and firmware behavior. It does not establish the lifetime contract under all high-bitrate, encrypted, asynchronous or backpressured routes.

Additionally, the experimental overwrite in `main.cpp:968–974` uses `const_cast` against the immutable packet representation. Keep such mutation strictly inside a dedicated controlled test allocation.

Use a longer fixture, force actual refusals, monitor memory and compare visible or decoded output markers. Preserve a documented ownership assumption with the tested scope.

Do not retain an unlimited history of all accepted packets. That creates another memory failure.

## 6.4 Release engineering risks

### Packaging

`tools/package-ipk.sh` needs an explicit production staging allowlist.

Prevent accidental inclusion of:

- Debug tokens.
- LAN-enable flags.
- Spike flags.
- Experimental fixture media.
- URL configuration containing credentials.
- Core dumps.
- Temporary logs.
- Test-only binaries.

Verify the packaged binary hash and build revision independently of potentially stale configure-time version text.

### Licensing and dependencies

The specification already acknowledges Kodi-derived GPL utility code. Preserve source attribution and provenance, and review distribution obligations before packaging for distribution.

Maintain an inventory covering FFmpeg build configuration, libass and its dependencies, Kodi-derived source, embedded third-party headers and firmware-linked components.

### Regression coverage

The test suite has grown substantially, but the highest-risk code still runs almost exclusively on hardware.

The missing investment is a host pipeline shim capable of simulating:

- Inline and delayed callbacks.
- Duplicate events.
- Buffer pressure on one stream.
- No first frame until EOF.
- Partial startup.
- Audio rejection with continued video.
- Seek races.
- Late callbacks after unload.
- Failed unload.
- Clock stalls.
- Slow network I/O.
- Empty and malformed callback strings.

Add deterministic fake-clock integration tests around the real player session, not only isolated queue and JSON helpers.

## 6.5 Process failures to reverse

### Stop accepting progressively weaker definitions of success

The design specification §§6 and 9 already requires media-matrix verification and zero sanitizer findings.

The M1 plan already requires visible video, qualified route behavior and explicit unsupported states.

The problem is enforcement.

Examples:

- The exported plane could be completely covered while counters passed.
- A two-track AAC fixture submitted both tracks simultaneously.
- An audio codec rejection was described as non-fatal.
- A successful codec-change call was accepted as an audio switch.
- A missing subtitle fixture produced a green test.
- Native P7 callback progression became a claim about dual-layer playback.
- A zero-frame short-fixture interaction became a broad conclusion about audio declaration.
- A sanitizer regression escaped the ordinary test gate.

These are evidence-quality failures that span the whole development process.

### Stop combining diagnostics and behavior changes

The requested commit `f44f93d` combines timing observability with significant playback changes. The subsequent `293cecf` combines callback history with scheduler changes.

This makes attribution difficult.

Future recovery commits should separate:

1. Instrumentation.
2. Reproducing regression tests.
3. The minimal behavior correction.
4. Device evidence.
5. Cleanup.

Each regression should have a stable fixture, binary hash, expected result and independent rollback point.

### Establish a permanent evidence ledger

For each capability, record:

- Exact input and hash.
- Git and binary SHA.
- Hardware and firmware.
- Active output route.
- Effective payload and codec.
- Experimental flags.
- Expected behavior.
- Observed counters.
- Output verification method.
- Known limitations.
- Artifact location.
- Date and regression status.

Use `PASS`, `FAIL`, `BLOCKED`, `UNSUPPORTED` and `OUTPUT UNVERIFIED` consistently.

A result cannot move to PASS merely because an alternative implementation avoids the feature.

## 6.6 What I would explicitly prohibit during recovery

- Silently removing audio to make AV1 or VP9 display.
- Globally converting DTS to lossy AC3 to hide submission starvation.
- Downgrading 4K content to 1080p as a product fix.
- Disabling DV or HDR without owner disposition.
- Removing enhancement layers or dynamic metadata without recording the effective route.
- Treating a native codec error as harmless because video continues.
- Increasing buffer sizes without measuring queue occupancy.
- Adding another arbitrary EOS delay.
- Forcing fixed 60 Hz submission as an audio scheduler.
- Inferring audible audio from Feed acceptance.
- Inferring displayed video from `frameReady`.
- Inferring seamless switching from a successful ABI return.
- Introducing an unapproved URL/file playback escape path.
- Merging around known sanitizer findings.
- Retiring the working web application before the parity gate.

## 6.7 The recovery exit criteria

I would consider the project out of its current low state when all of the following hold:

- The mandatory host suite and leak gates are genuinely green.
- The device runner produces attributable, machine-readable success and failure evidence.
- The original 4K DTS file plays continuously and smoothly, repeatedly.
- A controlled AAC fixture provides uninterrupted audible output.
- The VPx/AV1 interaction has a reproducible explanation and bounded support disposition.
- No selected playback route submits mixed audio streams.
- Real wall time and media time agree during stable playback.
- Reordered video and audio reach their final expected output markers.
- Repeated seek and switch operations produce actual output changes.
- Session teardown works repeatedly without stale callbacks or retained video planes.
- The owner confirms the relevant output appearance and sound.
- Remaining limitations are documented honestly.

---

**Bottom line:** I would continue the native port. The owner-visible alpha correction and the existing Kodi implementation give credible reasons to retain the architecture.

I would immediately stop counting additional codec spikes as progress toward M1 completion.

The next engineering change should be a measured, host-testable, multi-packet feed scheduler with correct single-track selection. The next TV run should establish sustained audio submission lead on the original DTS file. The next independent experiment should isolate negative AAC priming timestamps.

Those three actions have substantially more diagnostic value than another round of speculative Starfish flags, buffer tuning or renderer development.
