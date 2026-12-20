# QA findings ledger

Format per entry:

```
## F<nnn> - <one line>
- Scenario: the exact viewer action and inputs
- Expected: what a correct player must do
- Observed: what this build actually does (evidence: test name + output)
- Risk: what the viewer loses (quality demotion, wrong file, hang, leak...)
- Status: open | promoted-to-tests/unit | fixed-in <commit> | rejected-impractical
```

## F001 - Default lossless audio silently gives way to AC3
- Scenario: Press Play without choosing audio on a 2160p HEVC concert remux. The scripted inventory has default 5.1 `pcm_s24le` at index 1 and non-default 5.1 AC3 at index 2, both 48 kHz.
- Expected: Keep the lossless programme or require an explicit choice if it cannot be played.
- Observed: `QA default LPCM cannot silently become AC3` returned a playable route with `plan.audio.streamIndex := 2` and `plan.audio.wireCodec := AC3`. The index check reported `CHECK( 2 == 1 )`.
- The LPCM case was fixed in `b214914` and still passes. At `c24d864`, `QA a lossless MLP concert cannot default to the AC3 mix` scripts a DVD-Audio concert remux with default 96 kHz 5.1 MLP at index 1 and 48 kHz 5.1 AC3 at index 2. FFmpeg marked MLP lossless. With no viewer choice the planner logged `master.codecName := mlp`, `plan.audio.wireCodec := AC3` and `CHECK( 2 == 1 )`. This measures route selection only.
- At `39bdcbb`, `QA a concert with WMA Lossless cannot silently start in stereo AC3` used the `spike-ac3.mkv` inventory with stereo AC3 at index 1 and a scripted default 48 kHz 5.1 WMA Lossless master at index 2. FFmpeg marked the codec lossless. Explicit stereo selection worked. With no choice, the planner logged `master.codecName := wmalossless`, `automatic.audio.wireCodec := AC3` and `CHECK( 1 == 2 )`. This checks the planned route before Feed.
- Risk: The viewer gets the lossy compatibility mix without consent.
- Status: open

## F002 - Play cannot resume a paused seek
- Scenario: Open `spike-long-aac.mkv` in PlayerSession, wait for a frame, pause, deliver PAUSED, seek to 1 s and press Play once per second for 30 simulated seconds.
- Expected: Allow playback to resume and land the seek without reopening the movie.
- Observed: `QA Play can resume a seek made while paused` logged `pipeline->plays() - plays := 0`, `session.snapshot().fedVideo - packets := 0`, `session.snapshot().hasLanding := false` and `session.snapshot().phase == media::SessionPhase::Seeking := true`. The session error stayed empty.
- Regression at `f8b9fc0` after the original fix in `b214914`: the same test now logs `pipeline->plays() - plays := 1`, `session.snapshot().fedVideo - packets := 1`, `session.snapshot().hasLanding := true` and `session.snapshot().error := pipeline never observed playing after resume`. The adapter scripts PLAYING inside each Play call. The core compares a callback counter that this build's PipelineStats lacks.
- Risk: The viewer can land the seek and still lose playback to a resume timeout.
- Status: open

## F003 - A deferred HDR refusal still permits Feed and reports success
- Scenario: Open `spike-hdr10.mp4` before LOADCOMPLETED. The host adapter queues HDR metadata, then uses the production callback dispatcher to record one failed setHdrInfo call followed by successful Play and PLAYING.
- Expected: Report the refusal and fail the route before feeding any packets.
- Observed: `QA deferred HDR refusal stops playback before Feed` logged `adapter.evidence.lastError := setHdrInfo failed` and `core.snapshot().state == player::CoreState::Playing := true`. The signallingAccepted check gave `CHECK_FALSE( true )` and the Feed count gave `CHECK( 16 == 0 )`.
- Risk: The controller reports accepted HDR signalling and proceeds despite rejection. Panel output was unobserved.
- Status: fixed-in b214914

## F004 - A new ETag lets a seek splice two files
- Scenario: Open a loopback `/download` link that redirects to `/cut-a.mkv` without a validator. Read A, then seek to byte 524288. The same link now redirects to `/cut-b.mkv` with ETag `"cut-b"`. Both bodies are 1 MiB.
- Expected: Refuse the changed target. An ETag first seen on B cannot establish continuity with A.
- Observed: `QA a late ETag cannot authorize a different redirect target on seek` logged `input.httpCode() := 206`, `returned := B` and an empty lastError. The read returned one byte, giving `CHECK( 1 <  0 )`.
- At `39bdcbb`, `QA a late ETag on the same URL cannot splice a replacement into a seek` read A from an 8 MiB loopback download without a validator. The server replaced it at the same signed URL with 8 MiB of B and ETag `"cut-B"`. A seek to 6 MiB logged `input.httpCode() := 206`, an empty `input.lastError()`, `returned := B` and `CHECK( B != B )`. The existing late-validator unit case permits continued reads of unchanged bytes with uncertain identity. This case demonstrates a changed body reaching AVIO without a redirect.
- Risk: Playback can consume bytes from a different cut or corrupt the stream after a seek.
- Status: open

## F005 - Ether still reports Authenticated after a playback request returns 401
- Scenario: Complete the capabilities handshake using the Ether fixture over loopback, then open Home. The real HTTP client receives 401 from `/api/v2/home/sections`.
- Expected: Mark the credential Expired so the viewer can sign in again.
- Observed: `QA Ether expires an authenticated session on a real HTTP 401` confirmed Unauthorized and logged `response.status := 401` with `session.description() := Ether http://127.0.0.1:33307 state=Authenticated`.
- The Home case was fixed in `b55396e`. At `ded70ee`, `QA Ether expires the session when Play gets a 401` signs in with the capabilities fixture, requests original 9001 and retries after a scripted HTTP 401 on POST. The resolver returns Expired, but `session.description() := Ether https://ether.test state=Authenticated`. The retry sends the rejected grant again, giving `CHECK( 2 == 1 )` for the POST count.
- The earlier Play case passes on the working tree at `c24d864`. In `QA a revoked Ether direct play grant ends the authenticated session`, sign in with grant v1 capabilities and select file 9001. The injected `/api/v2/direct-play/grants` response explicitly revoked the credential. The client logged `answer.detail := direct-play problem AUTH_REVOKED (HTTP 401)` and `session.description() := Ether https://ether.test state=Authenticated`. Choosing the file again without signing in sent a second POST, giving `CHECK( 2 == 1 )`. No grant was issued.
- Risk: The session still claims access after rejection and can miss the sign-in prompt. Retry should wait for renewed credentials.
- Status: open

## F006 - Punctuation in a movie filename exposes the signed query in error text
- Scenario: A viewer shares an open-error line containing a signed movie URL with the year in parentheses. The signature is synthetic.
- Expected: Scrub the query value in free-form error text just as for the standalone URI.
- Observed: `QA signed query after a movie year stays private in error text` confirmed that redactUri hid the value, but redactText logged `line := open failed for https://cdn.example/Movie.(2025).mkv?sig=QA_ONLY_SIGNATURE (retrying)`.
- At `c24d864` the parentheses case passes. `QA an apostrophe in a film title keeps the AWS signature private` passed a synthetic HTTP 403 open error through playbackEvidenceJson. The standalone URI was scrubbed, but the published session error logged `line := open failed for https://cdn.test/Director's.Cut.mkv?X-Amz-Signature=QA_SIGNED (HTTP 403)`. The signature was visible at offset 68.
- Risk: A shared diagnostic can disclose a still-valid download signature.
- Status: open

Pass 2026-12-13T20:26:03+05:30 (15d3840) added LPCM selection, paused seek, deferred HDR, redirect continuity, Ether 401 and signed URL redaction. QA 1 passed (smoke), 6 failed, 0 skipped.

Harness maintenance at `bd75846` updated F002 and F003 in `qa_playback.cpp`. Both failed to compile because PlayerSession and PlaybackCore now take MediaIo instead of Demuxer. They retain the original fixture probes, script packet delivery and use the current HDR Play admission check. F001, F002, F003 and F005 passed on rerun. F004 and F006 still reproduced.

## F007 - Back leaves the next movie unable to open
- Scenario: Play `spike-long-aac.mkv` to the first scripted frame and stop successfully. Open `spike-clear.mkv` with a fresh PlayerSession on the same production MediaIoWorker, matching the lifetime of those objects in main.cpp.
- Expected: The second movie gets a fresh attempt and reaches its first frame without restarting the app.
- Observed: `QA Back then Play opens a second movie on the shared media worker` logged `previousAttempt := 1`, `session.snapshot().attempt := 1` and `error := media open was refused for this attempt`. The second open returned `REQUIRE( false )`.
- Risk: After leaving one movie the viewer cannot start the next one in that app session.
- Status: fixed-in 1a5133e

## F008 - Startup stalls when PLAYING depends on the first video packet
- Scenario: Start a 1080p H.264 movie. The scripted adapter completes Load and accepts Play. It will deliver PLAYING after the first accepted video Feed. The producer acknowledges preparation and queues a keyframe at zero.
- Expected: Feed the keyframe after Play acceptance, then report Playing on the actual callback.
- Observed: `QA startup can reach PLAYING when the callback needs the first Feed` logged `clip.pipeline.plays() := 1`, `clip.io.packetCount() := 1`, `result.fedVideo := 0` and `result.error := pipeline never observed playing after Play`. No frame arrived.
- Risk: The viewer waits through startup and gets an error on a pipeline with this callback ordering. The test does not establish a particular TV's callback order.
- Status: fixed-in 1a5133e

## F009 - Music after the last picture stalls playback instead of finishing
- Scenario: Let a clip play to the end. Script 75 frames of 25 fps H.264 and 84 stereo Opus packets of 60 ms each. Video ends at 3 s and the music continues to 5.04 s. Publish EOF once the core has collected all packets.
- Expected: Feed all 84 audio packets, submit EOS and reach natural completion.
- Observed: `QA a two second music tail drains after the last video frame` fed all 75 video packets but reported `CHECK( 76 == 84 )` for audio, `result.presentationNs := 2960000000`, `result.eosRequested := false` and `result.error := playback stalled (no fresh frame or presentation)`.
- Risk: The final 480 ms of music never reaches the adapter and the viewer gets a stall error instead of completion.
- Longer tail at `ded70ee`: the two-second case passed. The existing `QA closing music longer than the audio queue reaches natural end` uses AAC timing from `spike-long-aac.mkv` and ends the picture at 2 s of an 11 s clip. It logged `result.fedAudio := 166`, `audio := 454`, `io.packetCount() := 32`, `result.eosRequested := false` and `result.error := playback stalled (no fresh frame or presentation)`. The producer never drained enough to publish EOF.
- Status: open

## F010 - A chapter jump can stall while new frames are advancing
- Scenario: Jump from zero to a chapter at 60 s. Once the first landing is verified at exactly 60 s, select that chapter again. Supply fresh 25 fps video from 60 s onward through the scripted producer.
- Expected: Ignore the redundant jump or accept the fresh presentation and keep playing with a verified position.
- Observed: `QA repeating a chapter jump at its exact start cannot time out` logged `clip.io.seeks := 2`, `result.requestedStartNs := 60000000000`, `result.presentationNs := 70000000000` and `result.error := seek did not land: no presentation within 5000 ms of the target from the new segment`. The verified position check returned false.
- At `c24d864` the exact repeat passes. In `QA a chapter between pictures cannot time out while the movie advances`, select Act One at 60 s while the verified picture is at 59.990 s. The first new picture is at 60.030 s and the scripted 25 fps segment continues advancing. The core logged `io.seeks := 1`, `result.presentationNs := 70030000000` and `result.error := seek did not land: no presentation within 5000 ms of the target from the new segment`. The verified position check gave `CHECK( false )`.
- The forward seek case passes at `c24d864`. In the pre-existing `QA Prev ch on the first picture of an act keeps playing`, press Prev ch at 60.010 s, the first picture after the 60 s marker. The control five frames later passed. After the producer supplied 175 more pictures at 25 fps, the session logged `movie.io.seeks := 1`, `result.observedPositionNs := 61570000000` and an empty error. The phase check gave `CHECK( 10 == 7 )` (Seeking versus Playing) and the position check gave `CHECK( 0 >  60010000000 )`. This run establishes a stalled seek, without a terminal error.
- Risk: Even a single selection close to a chapter boundary can terminate playback ten seconds later and leave no eligible resume point.
- Status: open

## F011 - HLG signalling drops known colour fields without mastering data
- Scenario: Play a 3840×2160 50 fps HEVC recording. The scripted inventory declares HLG, BT.2020 primaries, BT.2020 non-constant luminance matrix and full range, with no mastering or content light metadata.
- Expected: Preserve the observed colour fields in the Starfish setHdrInfo payload independently of static mastering metadata.
- Observed: `QA HLG colour signalling survives the absence of static mastering metadata` obtained a playable route but logged only `payload := {"hdrType":"HLG"}`. The `json.contains("vui")` requirement returned false.
- Risk: The explicit signal omits the colour matrix, primaries and range. Whether the decoder recovers these from the stream and what the panel displays remain unknown.
- Status: open

## F012 - Ether stop loses its required JSON body
- Scenario: Back out of an Ether movie without a final position sample. Use the real HTTP client to DELETE `/api/v2/playback/qa-session` with `{"installation_id":"qa-tv","stop_id":"qa-stop"}`. The loopback server rejects an empty body.
- Expected: Deliver both IDs required by section 7 of the Ether API so the server can acknowledge the stop.
- Observed: `QA Ether stop delivers the installation and stop IDs over HTTP` logged `request.body.size() := 47`, `received.size() := 0` and `response.status := 400`. The response failed `CHECK( response.ok() )`.
- Risk: Ether can reject cleanup and leave a playback session active after the viewer exits.
- Status: open

Pass 2026-12-13T23:34:31+05:30 (bd75846) added second open, startup callback order, audio tail, repeat chapter jump, HLG colour and Ether stop. QA 5 passed, 8 failed, 0 skipped.

## F013 - A one-minute Matroska chapter jump targets four seconds
- Scenario: Select Act One after a minute of credits. Feed loadChapters the MKV time base 1/1000000000 and chapter starts 0 and 60000000000, then resolve the second entry through ChapterNavigation.
- Expected: Display 0:01:00 and seek to 60000000000 ns.
- Observed: `QA Matroska chapter selection skips the full minute of credits` logged `menu.entries()[1].label := 0:00:04 - Act One` and `CHECK( 4659767778 == 60000000000 )`.
- Risk: The viewer jumps back into the credits, over 55 seconds before the selected scene.
- Status: open

## F014 - A fast seek discards the new keyframe as stale
- Scenario: Start H.264 at zero with no old packets left in the handoff. Jump to 30 s. The scripted producer acknowledges segment 2 and queues its keyframe before the player finishes flushing. Tick for one simulated second.
- Expected: Feed the new keyframe once and verify the landing from the resulting frame.
- Observed: `QA a cached seek keeps the first keyframe of the new segment` logged `source.io.lastSequence() := 2`, `result.segment := 2`, `result.stale := 1` and `pipeline.stats().lastFedVideoPtsNs := 0`. Total video feeds gave `CHECK( 1 == 2 )` and hasLanding was false.
- Risk: A fast producer can lose the picture needed to decode the new scene. Playback may have to wait for another keyframe.
- Status: open

## F015 - Add Source accepts an uppercase HTTP scheme that playback cannot open
- Scenario: Open a loopback link to spike-hdr10.mp4 at /Movie.mp4?sig=Qa123. Change only http:// to HTTP://, press Down to Save and OK on Add Source, then give the submitted URL to MediaIoWorker.
- Expected: Both spellings open the same movie with path and signature intact.
- Observed: `QA uppercase HTTP links saved by the remote open like lowercase links` opened the lowercase control and confirmed the uppercase submission was classified as HTTP. The worker returned Failed instead of Opened, with `event.error := open failed: avformat_open_input failed: Protocol not found`.
- Risk: A valid pasted link fails after the viewer has saved it.
- Status: open

## F016 - Embedded MP4 cover art blocks the movie
- Scenario: Serve spike-hdr10.mp4 over loopback, then repeat with a one-pixel PNG embedded in the MP4 covr metadata. Both copies use a free box for padding. Video and audio bytes stay unchanged.
- Expected: Route the same HDR10 video and audio. The attached picture is poster art.
- Observed: `QA an MP4 cover image is not a second movie track` found a playable control. It logged `original.streams().size() := 2`, `decorated.streams().size() := 3`, `decorated.streams().back().codecName := png` and `plan.error := multiple video tracks are not supported`. The playable requirement returned false.
- Risk: Adding artwork to a playable original prevents playback altogether.
- Status: open

## F017 - An unfinished replay stays watched when duration is unknown
- Scenario: Finish a concert recording with no declared duration. Replay the same file the next day and leave at an observed 720 s. Record the new position with duration still unknown.
- Expected: Offer the 12-minute checkpoint in Continue Watching without inventing a duration.
- Observed: `QA an unfinished replay with unknown duration returns to Continue Watching` logged `entry->positionNs := 720000000000`, `entry->durationNs := 0` and `entry->watched := true`. The recent list gave `CHECK( 0 == 1 )` and checkpoint.has_value() returned false.
- Risk: The viewer loses access to the saved resume point on a rewatch.
- Status: open

## F018 - Ether's accepted final position disappears from a stop reply
- Scenario: Pause an Ether movie and exit. Parse a section 7 stopped response with stop_id qa-stop and an accepted sample of 1832.25 s, sequence 17, paused true. This tests the server reply independently of the outgoing DELETE in F012.
- Expected: Keep the final position, sequence and pause state that Ether says it recorded.
- Observed: `QA Ether preserves the accepted resume sample on a stopped reply` parsed the stop ID successfully and logged `reply.value.outcome := stopped`. Position gave `CHECK( 0 == 1832.25 )`, sequence gave `CHECK( 0 == 17 )` and isPaused gave `CHECK( false )`.
- Risk: The client cannot distinguish the confirmed final sample from a stop without one. The server's stored progress was not tested.
- Status: open

Pass 2026-12-14T00:25:28+05:30 (f8b9fc0) added MKV chapter timing, cached seek, uppercase HTTP, MP4 cover art, unknown-duration replay and Ether stop acknowledgement. QA 6 passed, 13 failed, 0 skipped.

Harness maintenance at `3dda8ce` restored the QA link after PlayerSession gained subtitle dependencies (`undefined reference to player::SubtitleService::stop()` and related symbols). QA-only translation units compile the omitted production sources, including the application, menus and Ether resolver for this pass. All 19 previous tests ran again. F011, F012 and F015–F018 still reproduced.

## F019 - Resume replaces an explicitly chosen French track with English
- Scenario: Probe `dual-audio.mkv` and call PlayerSession.openWithAudio with French stream 2. At AwaitingStartDecision, verify the planned track is 2 and accept Resume at 20 s through continueOpen without another audio choice.
- Expected: Prepare stream 2 at 20 s on the same open attempt. The optional audio argument defaults to keeping the plan.
- Observed: `QA accepting Resume keeps the explicitly planned French track` confirmed the requested start time but logged `io.opens := 1`, `preparedLanguage := eng` and `session.snapshot().audioStream := 1`. The producer selection gave `CHECK( 1 == 2 )`.
- Risk: The viewer's explicit language choice is silently replaced before playback. The test observes the session's prepare command, not TV sound output.
- Status: open

## F020 - A second Next command can jump backwards during a pending seek
- Scenario: Play at 75 s with chapters at 0, 60 and 120 s. In the application, press Right from Play to focus Next and press OK twice. The injected player clears its position after admitting the first jump, as it would while waiting for a landing.
- Expected: Keep the jump to the last chapter at 120 s. Ignore or defer another relative jump until a current position is available.
- Observed: `QA a second Next during a chapter seek cannot rewind the movie` logged `movie.jumps.size() := 2` and `movie.jumps.front() := 2`. The final index gave `CHECK( 1 == 2 )`, requesting 60 s.
- Retest in the working tree at `c24d864`: Next disappears during the jump and the second OK reached an unbound Pause callback (`bad_function_call`). Added Pause and Resume to the QA fake. The original rewind check now passes with `movie.jumps.size() := 1` and `CHECK( 2 == 2 )`. Focus moved to `player-hud-play` and `movie.model.paused := true`. The second OK paused the fake player.
- Risk: A double press during buffering can take the viewer back before the scene they were watching.
- Status: open

## F021 - The timeline loses focus after one ten-second skip
- Scenario: On a movie without chapters, press Up from Play at 75 s, then Right. Let the binding report no position during the seek and a landing at 85 s the next frame. Press Right again with the HUD still visible.
- Expected: The second Right requests 95 s without requiring another Up.
- Observed: `QA Right still seeks after the previous timeline jump lands` logged `focusAfterLanding := player-hud-play` and `movie.seeks.size() := 1`. The last target gave `CHECK( 85000000000 == 95000000000 )`.
- Risk: Repeated skips stop working after the first jump, forcing the viewer to refocus the timeline each time.
- Status: open

## F022 - Unknown HDR10 video range is signalled as limited
- Scenario: Plan 2160p HEVC with PQ transfer, BT.2020 primaries and matrix, MaxCLL 1000, MaxFALL 400 and AVCOL_RANGE_UNSPECIFIED.
- Expected: Keep the known HDR10 fields and leave range unspecified, or explicitly refuse a route that cannot represent it.
- Observed: `QA unspecified HDR10 range stays unknown in the Starfish declaration` logged `plan.hdr.colorRange := 0` but the setHdrInfo payload included `"videoFullRangeFlag":false`. The presence check gave `CHECK_FALSE( true )`.
- Risk: Starfish receives an unsupported assertion about black and white levels. Actual panel output remains unknown.
- Status: open

## F023 - Ether cleanup reports success for another stop ID
- Scenario: Retry original offer 9001 using the capabilities and original-plan fixtures. When the resolver quarantines the release, have the injected transport return HTTP 200 with outcome stopped and stop_id qa-previous for the new DELETE.
- Expected: Treat this attempt's cleanup as unconfirmed when the returned stop ID differs from the one sent.
- Observed: `QA Ether cannot confirm cleanup using a previous stop ID` logged `sent := qa-retry`, `returned := qa-previous` and `result.cleanup := playback/stop confirmed stopped`.
- Risk: A stale reply can hide an unconfirmed session cleanup. This tests acknowledgement matching independently of HTTP body delivery and progress parsing.
- Status: open

Pass 2026-12-14T05:03:13+05:30 (3dda8ce) added French audio on resume, double Next, repeated timeline skips, unknown HDR10 range, Ether stop ID matching and signed-link expiry (passed). QA 14 passed, 11 failed, 0 skipped.

## F024 - Different signed movie links share a resume point
- Scenario: Stop `dual-audio.mkv` at 30 s, then open `long-mixed.mkv` in a separate demuxer. The loopback server selects the films by `/download?key=ep1.mkv&sig=QA_ONE` and `/download?key=ep2.mkv&sig=QA_TWO`. Both have 5 MiB responses padded with Matroska Void elements and no validators.
- Expected: Give the films distinct identities or leave identity unknown. The second film must have no checkpoint from the first.
- Observed: `QA a different object key cannot inherit another movie's resume point` logged `one.durationNs() := 60021000000`, `two.durationNs() := 120021000000` and `idA == idB := true`. The library returned `30000000000` ns for the second film, giving `CHECK_FALSE( true )` for resume.has_value().
- At `c24d864` the object-key case passes. In `QA Recently Added cannot assign a legacy resume point to both episodes`, a verified E01 checkpoint predates source IDs. Save two links with different filename and signature values but identical redacted URLs. Press Down from Continue Watching and OK on E02. Detail showed `title := E02.mkv` and `button := Resume 0:15:00`. OK staged E02 with ResumeExact and `play->checkpointNs.value_or(-1) := 900000000000`. The empty checkpoint check gave `CHECK_FALSE( true )`. This measures a false offer before the playback probe. No seek into E02 was observed.
- Risk: The viewer can resume a new episode partway through or overwrite the first episode's progress. This occurs across independent opens without a redirect or seek.
- Status: open

## F025 - Inline Load completion starts Play before the HDR10 declaration
- Scenario: Start `spike-hdr10.mp4` through PlaybackCore. The injected adapter runs the production HDR declaration and callback dispatcher inside Load, with successful HDR and Play calls.
- Expected: Supply the required HDR10 payload before the inline LOADCOMPLETED callback can admit Play.
- Observed: `QA inline Load completion cannot start Play ahead of HDR10` logged `pipe.declaredAtLoad.size() := 0`, `pipe.evidence.playCalls := 1` and `pipe.acceptedHdr.size() := 185`. The payload at Play was empty. The full declaration arrived afterward.
- Risk: Playback can begin without the required HDR signalling on this callback order. The panel mode was unobserved.
- Status: open

## F026 - Switching languages with queued audio fails playback
- Scenario: Start `dual-audio.mkv` in English and establish a verified picture at zero. Hand the core 24 English AAC packets from the fixture in one burst. After one scheduler wake select French, with the adapter accepting the change and the producer acknowledging it.
- Expected: Retire the old audio safely, then verify the switch from accepted French packets near the current picture.
- Observed: `QA switching language survives queued English audio` logged `queued := 24`, `sent := 16`, `io.selection->audio := 2` and `core.snapshot().error := route invariant: submitted stream 1 is not part of the active route`. The core entered Failed on the next tick.
- Risk: A language change can end a working movie. This exercises the core selection command directly.
- Status: open

## F027 - Back hides a failed pipeline unload
- Scenario: Play the `spike-clear.mkv` inventory through PlayerSession. Press Back to hide the HUD and again to exit. The scripted pipeline refuses Unload. As in main.cpp, the binding posts the failure to Sources and returns true for handling the command.
- Expected: Keep the cleanup failure visible on return to Sources.
- Observed: `QA Back keeps a failed Unload visible on Sources` verified failed session cleanup but logged `session.snapshot().cleanupError := scripted Unload refused` and `status := Stopped` in the resulting screen snapshot.
- Risk: The viewer sees a successful stop after the pipeline refused to unload.
- Status: open

## F028 - A 1080p bitmap subtitle loses its last word on a 720p movie
- Scenario: Composite a 1500×90 bitmap at (210, 900) on a 1920×1080 subtitle canvas over 1280×720 video. At 2 s the cue is active, with a yellow strip marking its final 150 columns.
- Expected: Scale both placement and size to (140, 600) and 1000×60, retaining the yellow end of the line.
- Observed: `QA downscaling a bitmap subtitle keeps its final word on screen` confirmed the origin but logged `frame.width := 1140`, `frame.height := 90` and `CHECK( 0 >  0 )` for yellow pixels.
- Risk: A subtitle that fits the authored picture can be cut off before it reaches the screen.
- Status: open

## F029 - A track labelled only by title displaces the default soundtrack
- Scenario: Press Play on an H.264 movie with default English 5.1 AAC at index 1 and non-default English stereo AC3 titled `Director's Commentary` at index 2. The scripted inventory has no COMMENT disposition.
- Expected: Keep the default programme or ask for an explicit choice when the title is the only commentary indication.
- Observed: `QA commentary identified only by its title cannot replace the default programme` verified both tracks were separately playable. Automatic routing logged `commentary.title := Director's Commentary`, `plan.audio.wireCodec := AC3` and `CHECK( 2 == 1 )` for the stream index.
- The commentary case now passes in the working tree at `c24d864`. In `QA title-only Audio Description cannot displace the default mix`, the default is English 5.1 AC3 and the other track is stereo E-AC3. Explicit selection of the described mix worked. Automatic selection kept stream 1 with the accessibility flag set. Removing only that flag logged `described.title := English Audio Description`, `route.audio.wireCodec := AC3 PLUS` and `CHECK( 2 == 1 )`. Keep the main mix or ask the viewer.
- At `39bdcbb`, `QA automatic audio keeps dialogue over a disc's isolated score` used the `spike-ac3.mkv` inventory with a default English 5.1 AC3 programme and a scripted stereo DTS music-only extra. Both explicit choices worked. With no viewer choice the planner logged `dialogue.title := Original English 5.1`, `music.title := Isolated Score`, `plan.audio.wireCodec := DTS` and `CHECK( 2 == 1 )`. It should keep the dialogue mix or ask. This checks the planned stream before Feed.
- At `39bdcbb`, `QA MP4 handler names keep commentary out of automatic playback` served an in-memory two-AAC-track variant of `mp4-cover-control.mp4`. FFmpeg read `Commentary` and `Main Feature` from the sound handlers. Both explicit choices worked and copying the names into the titles selected stream 2. The actual probe left both titles empty and automatic Play gave `automatic.audio.streamIndex := 1` and `CHECK( 1 == 2 )`. The two tracks reference the same samples, so this proves which track was chosen only.
- Risk: The viewer can get commentary, descriptive narration or music without dialogue by pressing Play.
- Status: open

Pass 2026-12-14T05:53:35+05:30 (777c9c6) added signed-link resume isolation, inline HDR10, queued audio switching, Back after failed unload, bitmap subtitle scaling and title-only commentary. New cases 0 passed, 6 failed. QA 14 passed, 17 failed, 0 skipped.

The following three failures were already in the QA suite and had no ledger entry. They reproduced at `ded70ee`. The longer closing music case extends F009 above.

## F030 - Play closes a TrueHD remux before the viewer can choose audio
- Scenario: Open the `spike-truehd.mkv` inventory with an added, playable AC3 track. Wait for the application to receive the required audio choice.
- Expected: Keep the file open for an explicit choice without starting AC3 automatically.
- Observed: `QA Play keeps a required audio choice open for the remote` logged `decision := audio track choice required: truehd: no Starfish codec for audio codec: truehd`, `status := Cannot play` and `app.snapshot().state.route := sources`. The close count gave `CHECK( 1 == 0 )`.
- At `c24d864` the original AC3 compatibility case passes. In `QA an audio description track remains selectable beside unsupported TrueHD`, the sole alternative is an English 48 kHz stereo AC3 track flagged for audio description. Planning it explicitly succeeds. Without a choice the planner should ask, per the December 14 Astra pushed-fixes review. Instead it logged `plan.audioCandidates.back().supported := true`, `plan.disposition == player::RouteDisposition::Unsupported := true` and `plan.error := unsupported audio track: truehd: no Starfish codec for audio codec: truehd`. This blocks the viewer before the chooser opens.
- Risk: The viewer cannot start the movie even when willing to select a supported track.
- Status: open

## F031 - A refused switch back to English appears applied
- Scenario: In `dual-audio.mkv`, switch from English (1) to French (2), request English before the first change completes, then deliver French audio and video at the requested position.
- Expected: Keep the refusal of the second request distinct from the successful French switch.
- Observed: `QA a second language request cannot take credit for the first switch` logged `error := an audio switch is already pending` and `result.state == player::AudioSelectionState::Applied := true`. Comparing the requested and active indices gave `CHECK( 1 == 2 )`.
- Risk: The player can report success for a language change it refused.
- Status: open

## F032 - Ether accepts reduced resolution, frame rate, dynamic range or lossy audio as original quality
- Scenario: Choose the 3840×2160 original in `playback-start-original.json`. Set only the effective recipe dimensions to 1920×1080.
- Expected: Reject the contradictory original-quality claim.
- Observed: `QA Ether cannot classify a smaller delivered picture as original quality` logged `parsed.value.delivery := original_http` and `CHECK_FALSE( true )` for `parsed.ok()`.
- At `39bdcbb`, `QA Ether cannot label a half rate sports replay original quality` kept both images at 3840×2160. The v3 plan parser accepted matching 59.94 fps rates. Changing only the recipe to 29.97 fps still gave `parsed.value.delivery := original_http` and `CHECK_FALSE( true )` for `parsed.ok()`.
- At `39bdcbb`, `QA Ether refuses an SDR recipe for the HDR10 original` accepted the intact HDR10 fixture. Changing only the recipe's dynamic range logged `source.at("dynamic_range").dump() := "hdr10"`, `recipe.at("dynamic_range").dump() := "sdr"`, `parsed.value.delivery := original_http` and `CHECK_FALSE( true )`. The v3 parser accepted an SDR recipe for an HDR10 original. This does not exercise grant playback or measure panel output.
- At `39bdcbb`, `QA an Ether original plan cannot substitute AC3 for TrueHD` accepted a six-channel TrueHD source with matching recipe and claims. Changing the recipe and audio claim to AC3 should invalidate the original plan. The v3 parser logged `source.at("audio_codec").dump() := "truehd"`, `recipe.at("audio_codec").dump() := "ac3"`, `parsed.value.delivery := original_http` and `CHECK_FALSE( true )` for `parsed.ok()`.
- Risk: An SDR picture or lossy replacement for the concert's lossless soundtrack passes the original-quality check. The earlier resolution and frame-rate cases passed in this working tree. These tests cover the contract parser only. No reduced-quality playback was observed.
- Status: open

## F033 - Repasting one link can make every saved source unreadable
- Scenario: Save `https://cdn.test/E01.mkv?sig=QaOne` and `https://cdn.test/E02.mkv?sig=QaTwo` via ShellRuntime. Add the second again with `HTTPS://` and reload the saved list.
- Expected: Reject or merge the duplicate and reload both original episodes.
- Observed: `QA repasting a link with HTTPS in capitals keeps Sources readable after restart` logged `duplicate.outcome == platform::SourceOutcome::Applied := true`. Reload failed with `invalid sources document: duplicate source uri`, `restored.needsReset() := true` and `restored.sources().size() := 0`.
- Risk: The viewer loses access to the whole list after restart and the model blocks further saves.
- Status: open

## F034 - Back can start the movie it cancelled
- Scenario: Press OK on a saved movie before the TV exports its video plane. While Sources is still visible, queue OK then Back in one frame. Make the plane available on the following frame.
- Expected: Discard both pending opens and stay on Sources.
- Observed: `QA Back cancels a queued retry while waiting for the video plane` confirmed Back completed as Applied. The open count then gave `CHECK( 1 == 0 )` with `app.snapshot().state.route := player` and `app.snapshot().playerOwnsSurface := true`.
- Risk: A delayed retry takes over the screen after the viewer has backed out.
- Status: open

## F035 - Enabling subtitles at the opening picture skips the first line
- Scenario: Prepare `long-mixed.mkv` with subtitles off. Let MediaIoWorker queue at least 220 A/V packets, take the opening video packet at zero, then enable the embedded subtitle track. Compare the next delivered cue against a separate demux of the same file.
- Expected: Deliver the upcoming two-second cue even though the producer has already read ahead.
- Observed: `QA enabling subtitles during read-ahead keeps the first upcoming line` logged `picture->packet.ptsNs := 0`, `worker.subtitleState().dropped := 0` and `CHECK( 30000000000 == 2000000000 )` for the first subtitle timestamp.
- Risk: The subtitle stream starts at 30 s, leaving the opening dialogue untranslated. This measures packet delivery before rendering.
- Status: open

## F036 - Chapter navigation offers a scene cut from a trimmed movie
- Scenario: Play a 90 s edit with the original chapter starts at 0, 60 and 120 s. At 75 s, press Right from Play and OK on Next.
- Expected: Stop chapter navigation at the last playable chapter, Finale.
- Observed: `QA Next cannot jump to a chapter cut out of the movie` emitted NextChapter with `hud.focusedId() := player-hud-chapter-next`, `next := 2`, `navigation.jumpTarget(next) := 90000000000` and `duration := 90000000000`.
- Next passes in the working tree at `c24d864`. In `QA the Chapters list cannot seek to deleted credits`, open Chapters at 75 s on the same edit, move Down from Finale and press OK. The HUD logged `label := 0:01:30 - Credits` and emitted SeekTo with `CHECK( 90000000000 <  90000000000 )` for target versus duration.
- Risk: The remote can request a jump straight to EOF with 15 seconds of the film still to watch. The decoder landing was not tested.
- Status: open

Ran `tools/qa-run.sh` on an isolated checkout of `ded70ee` with all 43 QA cases while the shared sources were changing. All three standard checks passed there. The shared build stopped at an undefined `debugapi::appendElementTree` in `silo_shell_golden`, and a separate unit run had four failures. Added `qa_debug_support.cpp` to link the new snapshot dependency and remote key parser in QA. The QA target linked separately in the shared tree and the six new cases gave the same results. The loopback seek reached the 120 s chapter despite a 503 from the previous segment on all three additional runs.

Pass 2026-12-14T09:56:51+05:30 (ded70ee) added Sources restart, Back during a queued retry, subtitle read-ahead, trimmed chapters, Ether Play 401 (F005) and a delayed HTTP 503 on seek (passed). New cases 1 passed, 5 failed. QA 23 passed, 20 failed, 0 skipped.

Harness maintenance at `c24d864` kept all 43 previous cases. Updated saved-link opening from Home, the audio chooser's probe facts, delayed teardown reporting, audio reload via Prepare, timeline preview/OK and the loopback fixtures for 2 MiB reads. Both Next tests now check focus after three Right presses. One Right reached +10s and gave F036 a false pass.

## F037 - Ether can stage a different cut after a second edition was played
- Scenario: Use the Ether item-detail fixture with two versions. Auto originally chose ed-A. Save 75 s for A, then 30 s for explicitly selected ed-B. From cold Home press Right to the older Continue Watching card, OK, then OK on Resume. The injected Ether service still resolves an exact request for A to A, but a fresh Auto now returns B.
- Expected: Request the saved edition and representation of A or decline Resume. Never rerun Auto for that checkpoint.
- Observed: `QA Ether Resume keeps the older Auto edition when two cuts have progress` confirmed ResumeExact and a 75 s checkpoint on the pending open. It logged `button := Resume 0:01:15`, `grant.selection := auto`, `CHECK( ed-B == ed-A )` and `CHECK( rep-B == rep-A )`.
- Resume now passes in the working tree at `c24d864`. In `QA Ether Start Over keeps the selected Continue Watching cut`, press Right and OK on Start Over from that same older card. Only the position should change. The pending open carried StartOver at zero but logged `button := Resume 0:01:15`, `action := Start Over`, `grant.selection := auto`, `CHECK( ed-B == ed-A )` and `CHECK( rep-B == rep-A )`.
- Risk: The shell hands playback the other cut without a new version choice. Both tests end at the staged open, before any media read.
- Status: open

## F038 - Continue Watching can start a replacement movie at the same HTTP link
- Scenario: Keep a verified 75 s checkpoint for film A at `https://cdn.test/current.mkv`. Open its Continue Watching card and press OK on Resume. The injected probe now identifies verified film B at the same link. B has no saved progress.
- Expected: Stop before starting B and require a fresh choice. Preserve A's checkpoint.
- Observed: `QA Resume on a replaced link cannot start the replacement at zero` logged `button := Resume 0:01:15`, `movie.probe.resourceIdentity := verified-B`, `movie.app->snapshot().state.resume.identityKnown := false` and `startNs := 0`. The no-start check gave `CHECK( false )`.
- Resume passes in the working tree at `c24d864`. In `QA Start Over on a saved film cannot start a replacement download`, choose Start Over on Opening Night with 15 minutes saved. The matching film A control started once at zero. With the same link now serving verified B, the binding logged `shown := detail-start-over`, `title := Opening Night`, `identity := film-B`, `movie.app->snapshot().state.resume.identityKnown := false` and `startNs := 0`. The start count gave `CHECK( 1 == 0 )`.
- In the pre-existing `QA matching resume times cannot authorize another episode`, both episodes have verified 90 s checkpoints at one rotating link. Choose Episode One after the link rotates to Episode Two. The matching control started at 90 s. The replacement also started there, logging `title := Episode One`, `button := Resume 0:01:30`, `identity := verified-B`, `app.snapshot().state.resume.identityKnown := true` and `CHECK( 1 == 0 )` for the start count. Matching timestamps do not prove which episode the viewer chose.
- Risk: The player silently starts a different movie when the viewer asks to continue or restart A.
- Status: open

## F039 - Retry accepts a length-only match as proof of the same movie
- Scenario: Play a manual link without a validator. At 75 s inject a refill timeout and press OK on Retry. Both probes return the same Uncertain locator and length identity.
- Expected: Keep the viewer in recovery or request an explicit choice when exact Retry cannot establish continuity.
- Observed: `QA Retry cannot auto-start on a length-only match` logged `movie.opens := 2`, identity strength `uncertain` and `movie.starts.back() := 75000000000`. The start count gave `CHECK( 2 == 1 )`.
- Risk: Retry can start 75 s into a same-length replacement without warning. The test observes the automatic start under weak evidence, not a byte change.
- Status: open

## F040 - OK seeks ten seconds beyond the visible preview
- Scenario: At 75 s press Up twice from Play, then Right to preview 85 s. Queue one further Right repeat and OK in the same frame.
- Expected: Commit the displayed 85 s or wait for OK on a newly displayed target.
- Observed: `QA a queued Right repeat cannot commit an unseen scrub time` logged `label := Preview 0:01:25`, `*shown := 85000000000` and `movie.seeks.size() := 1`. The binding received `CHECK( 95000000000 == 85000000000 )`.
- Risk: A delayed frame or remote repeat skips an extra ten seconds of dialogue.
- Status: open

## F041 - A Latin-1 filename prevents a resume checkpoint from being saved
- Scenario: Save one film's checkpoint, then add `https://cdn.test/download?filename=Caf%E9.mkv&sig=QA_ONLY` and record 15 minutes using its display title and redacted URL. Save and reload the library.
- Expected: Use a safe display label and preserve both checkpoints.
- Observed: `QA a legacy encoded filename cannot block saving a checkpoint` returned `CHECK( false )` on save with `[json.exception.type_error.316] invalid UTF-8 byte at index 4: 0x2E`. Reload kept the first checkpoint but logged `restored.entries().size() := 1` and `REQUIRE( false )` for the second checkpoint.
- Risk: A filename supplied by the download service costs the viewer their place after restart.
- Status: open

## F042 - Subtitles cannot be enabled after a failed language switch
- Scenario: Play `long-mixed.mkv` on MediaIoWorker. Select French and have the scripted pipeline return BufferFull during that reload. Wait for the player to restore English and return to Playing, then enable the embedded subtitle track.
- Expected: Admit the valid subtitle selection on the restored playback attempt.
- Observed: `QA subtitles remain selectable after an audio rollback` confirmed three loads and logged `session.audioSelection().activeIndex := 1`, `subtitles := 3` and `session.subtitleSelection().error := media producer refused the subtitle selection`. Admission gave `CHECK( false )`. After a seek to 30 s, the same worker accepted stream 3. Subtitle rendering was unobserved.
- Risk: After the preferred audio fails, the viewer cannot turn on subtitles to follow the restored soundtrack.
- Status: open

All three standard checks passed. The nine earlier failures were F005, F012, F018, F019, F020, F023, F029, F032 and F036. All six new cases also reproduced in three focused runs.

Pass 2026-12-18T01:25:09+05:30 (c24d864) added Ether edition resume, replaced HTTP links, uncertain Retry, queued scrub, filename encoding and subtitles after audio rollback. New cases 0 passed, 6 failed. QA 34 passed, 15 failed, 0 skipped.

## F043 - Resume can hide the warning for an unverified download
- Scenario: Save 15 minutes of a two-hour film at `https://cdn.test/download/movie.mkv?sig=QA_DOWNLOAD` with only a locator and length match. From Home press OK on Continue Watching and OK on Resume. The injected probe still reports Uncertain.
- Expected: Disclose the weak match before committing the jump, either on Detail or in the usual unverified resume prompt.
- Observed: `QA Continue Watching discloses an unverified link before resuming` logged `button := Resume 0:15:00`, `caption := Resume from 15:00`, `warned := false` and `app.snapshot().state.resume.identityStrength := uncertain`. The start binding received `startNs := 900000000000` and the empty-start check gave `CHECK( false )`.
- At `39bdcbb`, `QA Large text keeps the unverified Resume warning readable` exercised the separate Resume prompt with an uncertain match at 1:02:03. The viewer should be able to read the warning before pressing OK. The focused row held `Resume from 1:02:03 - this link could not be verified`. Matching the host painter's glyphs against the fixture font logged `px := 32` and `painted := Resume from 1:02:03 - this link coul`. The words “not be verified” never appeared.
- Risk: A viewer may resume a different same-length download without seeing why the match is uncertain. This affects the Detail shortcut and the Large text prompt.
- Status: open

## F044 - Home displays the signature of a movie URL wrapped by a proxy
- Scenario: Save `https://proxy.test/play?file=https%3A%2F%2Fcdn.test%2FFilm.mkv%3Fsig%3DQA_INNER_SECRET&sig=QA_OUTER_SECRET`. Both credentials are synthetic.
- Expected: Preserve the full link for playback and omit both signatures from viewer-facing labels.
- Observed: `QA Home keeps the signature inside a proxy file URL private` verified the exact pending URI but logged `label := https://cdn.test/Film.mkv sig QA_INNER_SECRET` and `exposedBy := home-marquee-title`. The empty exposure check gave `CHECK( false )`.
- The absolute URL case passes at `c24d864`. In `QA Home hides the signature of a relative proxy file link`, save `https://proxy.test/play?file=%2Fmovies%2FDune.mkv%3Fsig%3DQA_INNER%26expires%3D1900000000&sig=QA_OUTER`. The exact link reached the pending open and the outer signature stayed hidden. The Home preview logged `title := /movies/Dune.mkv sig QA_INNER expires 1900000000`. The inner signature was visible at offset 21.
- Risk: A viewer sharing a Home screenshot or diagnostic snapshot can disclose the origin signature. The leak occurs during title extraction without any playback error.
- Status: open

## F045 - Ether reports Playing on a frozen picture
- Scenario: Start an explicit Ether grant with the inventory of `dual-audio.mkv`. Script successful byte verification and PLAYING, then just one frame at zero for one simulated second. Supply a second frame at 40 ms as a control.
- Expected: Keep the Bytes verified stage and withhold the Original file claim until presentation advances.
- Observed: `QA Ether withholds the playing claim on a frozen opening frame` logged `session.pipelineStats().frameReady := 1` and `session.snapshot().observedPositionNs := 0`. The published stage was `"playing"` with claim `"Direct Play — Original file"`, giving `CHECK_FALSE( true )` for playing. The later advancing control passed.
- The opening-frame test passes at `c24d864`. In the pre-existing `QA a frozen Ether skip cannot count as advancing playback`, freeze the first picture at zero, skip 10 s, then freeze on the single landing frame for one second. With no presentation PTS after flush, the session still logged `waiting.segment := 2`, `waiting.observedPositionNs := 0` and `CHECK_FALSE( true )` for an observed position. At `frozen.landingNs := 10000000000` it logged `frozen.directPlay.claim := Direct Play — Original file` and `CHECK_FALSE( true )` for that claim. The control advanced by 40 ms.
- Risk: Playback diagnostics can certify a stalled start as successful. The test measures session evidence with scripted callbacks and no live Ether server or panel.
- Status: open

## F046 - One decoder error during an audio switch also kills the original track
- Scenario: Start English on the `dual-audio.mkv` inventory. Select French and deliver one STR_ERROR while the change is pending. Allow the English reload to reach PLAYING and supply fresh English audio and video.
- Expected: Refuse French, give the new English pipeline a chance to prove recovery and continue the movie.
- Observed: `QA a French decoder error cannot also fail the English reload` logged `pipe.stats().loads := 3`, `pipe.stats().errors := 1` and `audio switch failed (pipeline error: STR_ERROR French decode failed) and the previous track could not be restored: pipeline error: STR_ERROR French decode failed`. The active index gave `CHECK( -1 == 1 )` and the core entered Failed.
- Risk: One error from the new language ends the film even though the restoration received no error of its own.
- Status: open

## F047 - Switching back to remembered French leaves English saved
- Scenario: Open `long-mixed.mkv` with a verified French preference. Use the remote Audio menu to switch to English, wait for Applied and an English save, then switch back to French and wait for Applied again.
- Expected: Store French as the last successfully chosen soundtrack for the next viewing.
- Observed: `QA sampling English then returning to restored French saves French` logged `film.session.audioSelection().revision := 2`, `film.session.snapshot().audioStream := 2` and `film.session.snapshot().playingObserved := true`. The library updated by the preference sink gave `CHECK( eng == fra )`.
- Retest in the working tree at `c24d864`: one full run and one of three grouped reruns timed out at `qa_remembered_tracks.cpp:54` with `REQUIRE( false )` for `ready()`. Four isolated reruns reached and passed the French save check. The timeout does not identify which wait failed or establish that the saved language was wrong.
- Risk: A future open can restore the intermediate language instead of the viewer's final choice. Both switches succeeded in the current session.
- Status: open

## F048 - Turning subtitles Off leaves the embedded track saved
- Scenario: Play `long-mixed.mkv` on MediaIoWorker. Select embedded subtitle stream 3 with the remote, wait for the preference to reach the library, then select Off and step another 20 frames.
- Expected: Replace the saved track with explicit Off once the session clears the selection.
- Observed: `QA explicit subtitle Off replaces the saved embedded track` confirmed continued PLAYING and no selection error. It logged `film.worker.subtitleState().streamIndex := -1`, `film.session.subtitleSelection().appliedKnown := false` and `preference()->codec := subrip`. The explicitOff check gave `CHECK( false )`.
- Risk: The embedded subtitles can return the next time the movie opens. This checks the preference sink and the producer selection, without measuring subtitle pixels.
- Status: open

All three standard checks passed. The same 15 earlier failures reproduced. All six new cases also failed in three focused runs.

Pass 2026-12-18T02:17:24+05:30 (c24d864) added unverified Resume disclosure, proxy URL privacy, frozen Ether startup, decoder error recovery, audio preference reversal and subtitle Off. New cases 0 passed, 6 failed. QA 34 passed, 21 failed, 0 skipped.

## F049 - Conflicting HTTP validators let the reader deliver bytes from another cut
- Scenario: Open a 3 MiB loopback resource with an Ether grant pinned to `"cut-A"`. The control serves A with that single ETag. Open a freshly signed URL for the same grant expectations. The proxy now serves B at the same length with two ETag headers, `"cut-B"` followed by stale `"cut-A"`.
- Expected: Reject the conflicting validators before verifying the grant or releasing bytes to the demuxer.
- Observed: `QA conflicting ETags cannot verify a different Ether cut` read A in the control. For the conflicting response it logged `reader.httpCode() := 206`, `reader.grantVerified() := true`, `returned := B` and an empty error. The byte count gave `CHECK( 1 <= 0 )`.
- At `39bdcbb`, `QA conflicting Last-Modified dates cannot splice a replacement into a skip` opened a signed 8 MiB HTTP link without an ETag. The first byte was A, dated 5 May 2026. A skip to byte 6291456 correctly refused a same-size replacement dated 6 May. When the proxy appended the stale 5 May date to that response, the reader logged `edge := proxy`, `input.httpCode() := 206`, `returned := B`, an empty `input.lastError()` and `CHECK( 1 <  0 )` for the read count. Conflicting dates should stop the read before it returns any replacement bytes.
- Risk: A skip can splice a different file into an ongoing download. The earlier Ether ETag case passed in this working tree. The loopback bodies use marker bytes to distinguish the cuts.
- Status: open

## F050 - The Audio menu hides the only difference between two soundtracks
- Scenario: Play a remux with English active and French and Spanish AC3 alternatives at indices 2 and 3. Both dubs have six channels and the muxer title `Surround 5.1`. Press Right twice from Pause and OK on Audio.
- Expected: Use the observed language tags `fra` and `spa` to distinguish the choices before the viewer presses OK.
- Observed: `QA the Audio menu distinguishes French and Spanish Surround tracks` confirmed two focusable rows for indices 2 and 3. Their labels gave `CHECK( Surround 5.1 - AC3 6 channels != Surround 5.1 - AC3 6 channels )`.
- The language case passes in the working tree at `c24d864`. In `QA the startup chooser distinguishes DTS-HD MA from core DTS`, open the `spike-truehd.mkv` inventory with two added English six-channel 48 kHz alternatives. The required chooser should distinguish the source profiles before OK. The probe reported profiles `20` and `60` but the focusable rows gave `CHECK( eng - DTS 6 channels != eng - DTS 6 channels )`. Playback had not started.
- In `QA painted dub labels distinguish languages after a long mix title`, open Audio with French and Spanish AC3 dubs both titled `Dolby Digital Surround 5.1 - Theatrical Mix - 640 kbps`. The short `5.1` control painted distinct text. With the long title, the row details were `AC3 6 channels · fra` and `AC3 6 channels · spa` but the host painter using DejaVu Sans produced the same 47 glyph cells for each row, giving `CHECK_FALSE( true )` for identical output.
- Risk: Identical rows can hide the intended language or prevent the viewer from identifying the lossless mix. This measures the labels only. Receiver output remains unknown.
- Status: open

## F051 - Right leaves the controls hidden during full-screen playback
- Scenario: Play a saved link at 75 s, let the HUD hide after five seconds of inactivity and tap Right once.
- Expected: Reveal the controls without seeking, as specified by the clean-player ruling in the December 15 Astra audit.
- Observed: `QA Right reveals idle playback controls without seeking` logged `movie.seeks := 0` and `movie.app->hud()->visible() := false`. OK on the following frame successfully revealed the controls.
- Risk: The remote appears unresponsive to a viewer trying to bring back the timeline or reach Audio.
- Status: open

## F052 - A second OK on the visible Pause button immediately resumes the movie
- Scenario: With Pause focused, tap OK twice during a 250 ms gap between frames. Feed RemoteInput two separate 70 ms presses starting 160 ms apart and queue both releases before the next application step.
- Expected: Pause once. Wait until the viewer has seen Play before letting another OK resume, following Astra H1's rule for a changed action on the same control.
- Observed: `QA queued OK on Pause cannot immediately resume the movie` logged `movie.pauses := 1`, `movie.resumes := 1` and `movie.model.paused := false`. The resume count gave `CHECK( 1 == 0 )`. This uses two remote taps. The existing command-order unit case deliberately pairs a remote tap with a debug command.
- Risk: When the first tap seems to have done nothing, trying again can leave the movie running as the viewer walks away.
- Status: open

## F053 - A single frozen credits frame qualifies a chapter jump as watched
- Scenario: Resume a verified 100 s film at 40 s, advance one frame, then jump to Credits at 96 s. Deliver only the landing picture for one simulated second and stop successfully with UserStop.
- Expected: Keep the old checkpoint until the new chapter actually progresses, per owner ruling 8. The landing alone cannot establish watched status.
- Observed: `QA a frozen credits chapter cannot qualify the film as watched` logged `stopped.landingNs := 96000000000`, `stopped.observedPositionNs := 96000000000`, `stopped.positionVerified := true` and `session.pipelineStats().frameReady - before := 1`. Applying the stop path's position checks and shouldRetireProgress to the terminal snapshot gave `CHECK_FALSE( true )` for retire.
- Risk: Back during a frozen chapter jump can remove an unfinished movie from Continue Watching. The test measures retirement eligibility without writing a library file.
- Status: open

All three standard checks passed. The same 21 earlier failures reproduced. Three focused reruns agreed on all six new cases. The Dolby Vision test found the original 203-byte RPU in the first video packet from MediaIoWorker both before and after rewind. Panel output was unobserved.

Pass 2026-12-18T03:10:35+05:30 (c24d864) added conflicting Ether ETags, dub labels, HUD reveal, two OK taps, credits retirement and Dolby Vision rewind. New cases 1 passed, 5 failed. QA 35 passed, 26 failed, 0 skipped.

## F054 - A remux with intact Dolby Vision RPUs gets a plain HEVC route
- Scenario: Play `dv-p81.mp4` over loopback after replacing only the trailing `dvvC` box type with `free` in memory. This models an MP4 remux that kept the HEVC stream but lost the container's DV declaration.
- Expected: Recognize the DV stream if its profile can be established, or refuse the ambiguous route before playback.
- Observed: `QA an in-band Dolby Vision RPU cannot silently take the plain HDR route` confirmed Profile 8 on the original and an identical opening RPU on the remux. It logged `rpu.size() := 203`, `plan.videoCodec := H265`, `plan.hdr.colorTransfer := 16` and `plan.playable() := true`. The Dolby profile gave `CHECK( 0 == 8 )`.
- The opening RPU case passes in the working tree at `c24d864`. In `QA a short HDR intro cannot hide Dolby Vision from the playback route`, the same loopback remux starts with 12 pictures using equal-length HEVC filler in place of their RPUs. Picture 13 retained its RPU. The playable route logged `picture.ptsNs := 183333333`, `rpu.size() := 203`, `plan.videoCodec := H265`, `plan.hdr.colorTransfer := 16` and `CHECK( 0 == 8 )` for the Dolby profile.
- Risk: The player admits the remux without declaring Dolby Vision to Starfish. The test verifies route selection. It did not observe metadata stripping or panel output.
- Status: open

## F055 - Retry loses a live track choice when the save has not committed
- Scenario: Use the Audio menu to switch from English to French on the `dual-audio.mkv` inventory. Script Applied and let the preference sink receive the write without updating the committed library. At 20 s inject a refill timeout and press OK on Retry with the same verified identity.
- Expected: Keep the applied French track for this retry or ask for an audio choice before restarting.
- Observed: `QA Retry keeps the applied dub when saving preferences failed` confirmed French stream 2 and logged `movie.attemptedSave := fra`, `movie.starts.size() := 2` and `movie.starts.back() := 20000000000`. The production route planner applied to the second start command gave `CHECK( 1 == 2 )` for the active audio index.
- The dub case now passes in the working tree at `c24d864`. In `QA Retry respects subtitle Off before its save reaches the library`, restore SubRip stream 3 from `long-mixed.mkv`, choose Off in the HUD and leave the library unchanged after the application submits the write. Retry the same verified file after a refill timeout. Off was applied before the timeout and should persist. The binding logged `attemptedOff := true`, `starts.back() := 20000000000`, `enables := 2` and `CHECK( 3 == -1 )` for the applied subtitle stream.
- Risk: The movie resumes at the right scene with an unwanted dub or captions. This tests recovery across two opens with an uncommitted preference, independent of F019's single open.
- Status: open

## F056 - Ether Resume can lose or replace the saved cut after exact reissue
- Scenario: Keep one Auto pin for edition A with two catalogue offers. Start from cold Home at 15 minutes. Let the injected Ether service issue an exact grant for A, save the resulting pin through the shell's sink, advance to 30 minutes and reopen from a fresh shell. Both offers and the profile stay unchanged.
- Expected: Offer Resume again and request the same pinned edition and representation.
- Observed: `QA Ether Auto remains resumable after an exact grant reissue` verified the first ResumeExact at 900 s for A. On the next open it logged `evening := 3`, `saved.pins().front().selection := explicit`, an empty fileId and `label("detail-resume") := Pinned version unavailable`. The Resume button check gave `REQUIRE( false )`.
- At `c24d864`, `QA Ether Resume cannot infer the saved cut from a lone offer` starts with that explicit pin for A without a file ID. Only offer 9002 for B remains listed. The injected service can still issue A by exact selector. From cold Home, OK twice produced `button := Resume 0:15:00` and staged ResumeExact at 900 s with `grant.fileId := 9002`, `CHECK( ed-B == ed-A )` and `CHECK( rep-B == rep-A )`.
- Risk: Continue Watching can lose the resume action with multiple offers or stage another cut with a single offer. Both tests stop at the shell and library boundary, before decoder playback.
- Status: open

## F057 - Probed subtitle names fail to open installed decoders
- Scenario: Select a forced PGS subtitle track on a remux. Use the name Demuxer obtains from `avcodec_get_name(AV_CODEC_ID_HDMV_PGS_SUBTITLE)` and compare it with the installed decoder for the same codec ID.
- Expected: Open the bundled PGS bitmap decoder for the demuxed track.
- Observed: `QA forced PGS can use the installed Blu-ray subtitle decoder` opened the bitmap decoder under `control.codecName := pgssub`. With `track.codecName := hdmv_pgs_subtitle` it logged `error := subtitle decoder not found: hdmv_pgs_subtitle` and `CHECK( false )` for opened.
- The PGS case passes at `c24d864`. In the pre-existing `QA DVB recording captions open using the probed codec name`, choose a hearing-impaired DVB track from a TV recording. The installed decoder opened with its decoder name and DVB page IDs 1 and 1. Using FFmpeg's probed name logged `track.codecName := dvb_subtitle`, `error := subtitle decoder not found: dvb_subtitle` and `CHECK( false )` for both opening and bitmap classification.
- At `39bdcbb`, `QA a recording can open its EIA-608 closed captions by probe name` selected a separate English hearing-impaired stream. The installed text decoder opened under `cc_dec`. Using the name returned by FFmpeg for the same codec ID logged `track.codecName := eia_608`, `error := subtitle decoder not found: eia_608` and `CHECK( false )` for opened.
- Risk: The viewer cannot enable a translation or closed captions. These tests cover decoder admission only.
- Status: open

## F058 - One Next press near a boundary skips the displayed chapter
- Scenario: At 59 s focus Next with three Right presses and queue OK once. The next application frame arrives 1.02 s later, just inside Act One. The next chapter after Act One starts at 120 s.
- Expected: Honor the displayed Act One target or discard the stale activation.
- Observed: `QA Next at the chapter boundary cannot skip the displayed act` logged `shown := Next: 0:01:00 - Act One (0:00:01 left)` and `*movie.model.positionNs := 60020000000`. The seek binding received chapter index `CHECK( 2 == 1 )`.
- Risk: A delayed frame can skip a whole act on a single OK, with a known position and no prior seek.
- Status: open

## F059 - A changed MP4 exposes both raw ETags in playback diagnostics
- Scenario: Open a signed manual link to `dv-p81.mp4` through PlayerSession and MediaIoWorker. Change the loopback server's ETag after the opening range while the player reads the trailing MP4 index. Inspect the published session error.
- Expected: Refuse the changed representation and describe the mismatch without publishing either validator.
- Observed: `QA changed MP4 validators stay out of playback failure evidence` confirmed a failed open and a hidden query signature. The error ended with `range-avio: resource changed mid-stream: ETag "QA_OLD_TAG" -> "QA_NEW_TAG"`. The two synthetic tags appeared at offsets 159 and 175.
- Risk: Sharing a playback report discloses both origin validators. The test did not observe any bytes from the replacement reaching playback.
- Status: open

All three standard checks passed. The same 26 earlier failures reproduced. All six new cases also failed in three focused runs.

Pass 2026-12-18T07:03:24+05:30 (c24d864) added in-band Dolby Vision, Retry audio, repeat Ether Resume, forced PGS, Next at a chapter boundary and ETag privacy. New cases 0 passed, 6 failed. QA 35 passed, 32 failed, 0 skipped.

## F060 - A partial MKV qualifies as watched before its midpoint
- Scenario: Play the first 2 MiB of `long-mixed.mkv` as a cached download. The loopback server returns complete ranges for the partial object with a strong ETag. MediaIoWorker reads the movie and the scripted pipeline acknowledges EOS.
- Expected: Preserve the checkpoint when the file ends prematurely, with over a minute of the declared programme missing.
- Observed: `QA a partial MKV download cannot retire the movie as watched` produced FFmpeg's `File ended prematurely`. The session had a verified identity and position, an empty error, `result.positionNs := 49933000000`, `result.durationNs := 120021000000` and `naturalEnd := true`. Teardown succeeded and shouldRetireProgress gave `CHECK_FALSE( true )`.
- Risk: The viewer can lose the Continue Watching entry after seeing only 49.933 s of 120.021 s. The test checks eligibility for the watched update without writing the library.
- Status: open

## F061 - Detail exposes download credentials in the path or a bare query
- Scenario: Save `https://cdn.test/bcdn_token=QA_PATH_SECRET&expires=1900000000/Film.mkv` and press OK on the Recently Added card. The synthetic credential is in the path and the URL has no query.
- Expected: Keep the full URL for playback and hide the token in the visible version label and diagnostic snapshot.
- Observed: `QA Detail keeps a CDN path signature private` verified that Play staged the exact URI. The visible version row in the snapshot logged `label := https://cdn.test/bcdn_token=QA_PATH_SECRET&expires=1900000000/Film.mkv (http)`. The empty exposure check gave `CHECK( false )`.
- At `39bdcbb`, `QA Detail hides a bare download ticket that grants access to the film` saved a link with one opaque query ticket and opened Detail from Recently Added. The loopback server returned 403 without the ticket and 200 for the exact link staged by Play. The visible version row logged `row.text := http://127.0.0.1:45939/Concert.mkv?QA_7nYtC5is8upQwL9mfSB2V (http)`, giving `CHECK_FALSE( true )` for exposure. The original path test passes.
- Risk: Sharing the Detail snapshot can give another person the complete signed download link.
- Status: open

## F062 - A delayed +10s press seeks past the end of the movie
- Scenario: Focus +10s at 595 s of a 600 s movie. Queue one OK and let the next frame arrive 250 ms later with the player at 595.25 s.
- Expected: Bound the final seek request to the known duration or ignore the action.
- Observed: `QA a late OK on plus ten cannot seek beyond the movie duration` recorded one call to the application's seek binding. The target check gave `CHECK( 600250000000 <= 600000000000 )`.
- Risk: Skipping credits requests a position beyond the last picture. The test measured the command, leaving the decoder's response unknown.
- Status: open

## F063 - The controls disappear during a slow skip and one Back ends playback
- Scenario: Press +10s at 75 s, keep the injected player in Seeking with no landed position for six seconds, then press Back once.
- Expected: Keep the interactive HUD visible during the seek under Astra M2. The first Back should dismiss the controls.
- Observed: `QA Back during a slow skip does not leave the movie` confirmed the 85 s request. It logged `visible := false` before Back and `movie.app->snapshot().state.route := home` afterwards. The stop count gave `CHECK( 1 == 0 )`.
- Risk: The viewer exits the movie while waiting for the new scene and must reopen it.
- Status: open

## F064 - Subtitle history drops active or upcoming lines after 4,096 cues
- Scenario: Leave an embedded SubRip track on during a long film. Supply one second of dialogue every two seconds on one selection. Deliver line 4,097 at 2:16:30.5, before it is due at 2:16:32.
- Expected: Reclaim expired lines while retaining active and upcoming dialogue within the history limit.
- Observed: `QA subtitle history rollover keeps the next line of dialogue` logged `before.cues := 4096`, `after.diagnostics.packetsDecoded := 4097` and `CHECK( 0 >  0 )` for retained cues, with no subtitle error. The QA target omits libass. A separate host run linked the same test with the unit target's subtitle objects and libass. It logged `renderedPrevious := true` and `CHECK( false )` for `service.frame().visible` half a second into line 4,097.
- At `39bdcbb`, the next-line test passes. In `QA subtitle history rollover leaves a paused caption on screen`, pause at 2:16:31 with XSUB caption 4,096 presented until 2:16:32. Let the worker read caption 4,097. The clock and selection stayed fixed. The service logged `state.clock.presentationNs := 8191000000000`, `paused.cueEndMs := 8192000`, `state.diagnostics.packetsDecoded := 4097`, `state.diagnostics.cuesActive := 0` and `after.rgba.size() := 0`. Visibility gave `CHECK( false )`. Advancing the clock to 2:16:33 showed the next caption. The scripted bitmaps carry their own timecodes without packet PTS to isolate F087.
- Risk: A viewer pausing to read a line can lose it while the picture is still paused. The test observes the composed overlay on the host.
- Status: open

All three standard checks passed. The same 32 earlier QA failures reproduced. All six new cases failed in three focused reruns.

Pass 2026-12-18T08:03:45+05:30 (c24d864) added MLP selection (F001), partial MKV completion, path signature privacy, skip bounds, Back during seeking and subtitle history. New cases 0 passed, 6 failed. QA 35 passed, 38 failed, 0 skipped.

## F065 - A full video or audio queue can stall playback after the download recovers
- Scenario: Start a ten-minute 1080p H.264 movie with Opus audio. Script 25 fps at 32 KiB per picture, supply one second up front, then keep both lanes supplied as soon as the player pauses to refill. Use the default PlaybackCore limits and a virtual clock.
- Expected: Resume feeding once the full queue holds 10.24 seconds of video. At this bitrate the 256-packet limit prevents reaching the 48 MiB refill target.
- Observed: `QA a full video queue can restart a modest bitrate download` logged `lead := 960000000` ns on entering the hold. It reached `result.bufferedVideoBytes := 8388608` with 256 pictures queued and `io.packetCount() := 32` still available. After 20 simulated seconds it reported `REFILL_TIMEOUT`, `pipe.plays() - plays := 0` and `CHECK( 25 >  25 )` for video packets fed.
- At `39bdcbb`, the existing `QA interleaved AAC cannot block video refill after a download recovers` uses the real worker on `long-mixed.mkv` and a scripted pipeline. After 15 pictures and 47 audio packets, withhold packets until refill begins, then release the rest. A 1024-packet audio limit let video resume. The default `config.audioLimits.maxPackets := 256` gave `io.video := 181`, `io.audio := 303`, `io.lastVideo := 12000000000`, `pipe.plays() - plays := 0` and `REQUIRE( 15 >  15 )` for video fed. Refill ended in `REFILL_TIMEOUT` after 20 simulated seconds.
- Risk: The viewer is sent to recovery despite having enough downloaded video to continue.
- Status: open

## F066 - The remote cannot reach later Ether versions
- Scenario: Open a saved 15-minute checkpoint from Home. Supply twelve available releases numbered 9001 through 9012 using the Ether item-detail fixture. From Resume press Down twelve times, one key per shell step.
- Expected: Scroll the version list to keep the focused release visible and let the viewer reach 9012.
- Observed: `QA Ether Detail lets the remote reach the twelfth version` gave `CHECK( 7 == 12 )` for the last row reached. The twelfth row existed with `target->rect.y := 1384`, `target->clip.h := 1080` and `target->visible := false`.
- Risk: The viewer cannot choose a preferred original below the visible rows. This checks focus and layout on the host.
- Status: open

## F067 - Missing channel metadata is reported as a TV codec limitation
- Scenario: Play 1080p H.264 with one 48 kHz AAC track. The control reports stereo. Repeat with the channel count unknown and pass the refused plan to the same audioRefusalText formatter used by main.cpp.
- Expected: Explain that the audio parameters were incomplete. The probe did not test the TV's AAC support.
- Observed: `QA missing AAC channels cannot establish a TV codec limitation` admitted the stereo control. With zero known channels it logged `plan.error := unsupported audio track: aac: audio stream reports no channels or frequency` and `reason := AAC audio is not supported by this TV and no other track exists`.
- At `39bdcbb`, the existing `QA a TrueHD refusal cannot blame the TV for an incomplete AAC alternate` adds a 48 kHz stereo AAC track to the `spike-truehd.mkv` inventory. The planner requested a choice. Setting only the AAC channel count to zero gave `why := audio stream reports no channels or frequency` and `text := TRUEHD/AAC audio is not supported by this TV and no other track exists`. Checking for unsupported claims about the TV gave `CHECK_FALSE( true )`.
- Risk: The viewer may give up on AAC releases that the player could otherwise open.
- Status: open

## F068 - Unknown transfer becomes an explicit HDR type of none
- Scenario: Plan a 2160p HEVC remux with BT.2020 primaries and matrix, MaxCLL 1000, MaxFALL 400 and AVCOL_TRC_UNSPECIFIED. Compare playback evidence with the HDR declaration built for Starfish.
- Expected: Preserve the light levels and leave the type unknown, or refuse a route that cannot express the uncertainty.
- Observed: `QA an unknown transfer with content light metadata stays unknown` logged `reported.dump() := null` for the diagnostic HDR type. The playable route built `{"hdrType":"none","sei":{"maxContentLightLevel":1000,"maxPicAverageLightLevel":400},"vui":{"colorPrimaries":9,"matrixCoeffs":9}}`.
- Risk: The declaration conflates missing transfer information with an absence of HDR. The test did not establish how firmware interprets `none` or what the panel displays.
- Status: open

All three standard checks passed. The six new failures reproduced with identical output in three focused reruns.

Pass 2026-12-18T08:57:27+05:30 (c24d864) added signed error privacy (F006), single-offer Ether Resume (F056), refill capacity, version navigation, AAC refusal and unknown HDR transfer. New cases 0 passed, 6 failed. QA 35 passed, 44 failed, 0 skipped.

## F069 - Ether follows an unapproved redirect before verifying the original
- Scenario: Open a grant-bound movie in strict RangeAvio. The granted origin redirects to a second loopback port, which redirects back to the same movie with a fresh signature. The final length and ETag match the grant.
- Expected: Check every hop under owner ruling 15 and stop before contacting the unapproved origin.
- Observed: `QA a matching Ether destination cannot excuse an untrusted redirect hop` verified the direct control with zero visits to the second port. The redirected open logged `CHECK( 1 == 0 )` for visits, `reader.httpCode() := 206`, `reader.grantVerified() := true` and an empty error.
- Risk: Playing an original can contact an unrelated service without permission. This tests the reader with loopback HTTP. It did not establish credential forwarding or a change in media bytes.
- Status: open

## F070 - Backspace gives no visible feedback at the end of a long link
- Scenario: Open Add Source with a 210-byte signed link. Press Down twice, Right twice and OK on Bksp to remove the last character. Compare the entry line drawn by FramePainter using the fixture DejaVu Sans face.
- Expected: Keep the edit visible so the viewer can tell that the last character was removed.
- Observed: `QA backspacing a long signed link changes the painted entry` saw the short-link control change. The long link logged `uri.size() := 210`, `screen.draft().size() := 209`, `before.size() := 75` and `after.size() := 75`. Comparing the complete glyph lists gave `CHECK( false )` for changed.
- Risk: The viewer can delete more of the signature than intended while trying to correct a pasted link.
- Status: open

## F071 - Unknown AAC profile becomes profile -98 in Starfish options
- Scenario: Plan a stereo 48 kHz AAC recording with no extradata. Compare AAC LC with a probe reporting AV_PROFILE_UNKNOWN.
- Expected: Leave the profile unspecified or refuse the incomplete route with a reason.
- Observed: `QA an unknown AAC profile stays unspecified in BUFFERSTREAM options` confirmed profile 2 for the LC control. The route builder accepted `track.profile := -99` and logged `info.dump() := {"channels":2,"format":"adts","frequency":48.0,"profile":-98}`. The null check gave `CHECK( false )`.
- Risk: A recording with incomplete headers can reach decoder setup with a fabricated profile. Firmware acceptance and audio output were unobserved.
- Status: open

## F072 - Subtitles misreports whether a language change is pending
- Scenario: With English SubRip active, select French from the remote menu. Have the binding immediately refuse the change and retain English. Reopen Subtitles three seconds later.
- Expected: Mark English active and clear the pending indicator for French once the request is refused.
- Observed: `QA the subtitle menu clears pending after a refused language change` confirmed English remained active. It logged `selection.error := media producer refused the subtitle selection`, `french->text := fra - subrip (pending)` and `CHECK( 1 == -1 )` for the pending row.
- The immediate refusal case passes at `c24d864`. In `QA first subtitle selection stays pending while its decoder starts`, select French from Off and reopen the menu before the worker confirms its first track. The binding admitted `film.subtitles.requested := 2`, but the menu logged `off->text := * Off`, `french->text := fra - subrip` and `CHECK( -1 == 0 )` for the pending row. Once the binding confirmed French the active row and cleared pending state both passed. The viewer gets no indication that the initial request is underway.
- Risk: The viewer can wait for a refused change or repeat a request that is still underway and miss dialogue.
- Status: open

All three standard checks passed. The 44 earlier QA failures reproduced. All six new cases failed in three focused runs and the full suite.

Pass 2026-12-18T12:08:44+05:30 (c24d864) added between-frame chapter landing (F010), legacy episode resume (F024), Ether redirect hops, long-link editing, unknown AAC profile and refused subtitle status. New cases 0 passed, 6 failed. QA 35 passed, 50 failed, 0 skipped.

## F073 - Ether renewal discards the buffered ending of a film
- Scenario: Open a 4 MiB loopback object in strict RangeAvio. Read 2 MiB plus 64 KiB, then pause consumption with the final window already fetched. Advance the clock 96 seconds into a 100-second grant. Return a fresh URL, grant ID and handle for the same edition, representation, length and strong ETag.
- Expected: Keep the remaining 2,031,616 verified bytes readable. There is no missing range to probe at EOF.
- Observed: `QA Ether renewal keeps the last verified window readable` logged `requests.load() := 2`, `renewals.load() := 1`, `reader.grantFailureReason() := RANGE_UNSUPPORTED` and `CHECK( -5 == 2031616 )`. All three isolated reruns reproduced the terminal read error. The server received no third request.
- Risk: The viewer can lose the ending during the credits even when the complete file has already arrived.
- Status: open

## F074 - Prev ch does nothing during the opening chapter
- Scenario: Play a three-minute film with chapter starts at 0 and 60 seconds. At 25 seconds press Right twice from Pause and OK on Prev ch.
- Expected: Restart at zero. The December 13 Astra device consult defines Previous as the last chapter start strictly before the current picture.
- Observed: `QA Prev ch restarts the opening chapter after the first line` confirmed a no-op at zero and a Previous command at 75 seconds. At 25 seconds navigation found `index := 0` with target zero, but the HUD logged `command == Kind::None := true` and `CHECK( 0 == 5 )`.
- Risk: A viewer who missed the opening dialogue cannot restart that chapter with Prev ch.
- Status: open

## F075 - Sources gives two different signed episodes the same label
- Scenario: Save `https://cdn.test/download?filename=E01.mkv&sig=QA_ONE` and `https://cdn.test/download?filename=E02.mkv&sig=QA_TWO`. Move Down from the first Sources row and press OK on the second.
- Expected: Distinguish the episodes before playback using their available filenames while keeping both signatures private.
- Observed: `QA Sources distinguishes two episodes before OK starts playback` verified distinct display titles and the correct selected URI for each row. Comparing the visible labels gave `CHECK( https://cdn.test/download (parameters redacted) != https://cdn.test/download (parameters redacted) )`.
- Risk: The viewer has to guess which episode to open and may see spoilers.
- Status: open

## F076 - Home or Detail promises Resume when playback cannot honour it
- Scenario: Return to Home with five seconds of verified progress on a saved two-hour HTTP movie. Read the focused Continue Watching preview and press OK.
- Expected: Only advertise Resume when Detail offers it. The player requires at least ten seconds of progress.
- Observed: `QA Home only promises Resume when Detail can offer it` passed at ten seconds. At five seconds it logged `position := 5000000000`, `home := Resume · 120m left`, `button := Play` and `label("detail-resume") := No resume point`.
- At `39bdcbb`, `QA Ether shelf cannot promise Resume from server progress alone` placed the captured Ether movie on Recently Added with 1,830.5 s of server progress and an empty local library. Pressing OK on the first card logged `home := 2019 · movie · 138m · Resume · 108m left`, `action := Play` and `film.label("detail-resume") := Ether direct play`. The Resume button check gave `CHECK( false )`. There was no saved local edition to resume.
- At `39bdcbb`, `QA a five second Ether checkpoint cannot turn the same film into a changed edition` opened Recently Added with a local checkpoint on file 9001. Pressing OK on Resume at ten seconds started at ten seconds. At five seconds the same grant identity, length and ETag matched, but the application logged `action := Resume 0:00:05`, `tv.app->snapshot().state.resume.identityKnown := true`, `This version changed. Choose Versions or Back` and `EDITION_CHANGED`. Start count gave `REQUIRE( 0 == 1 )`. Below the threshold Detail should offer Play from zero.
- Risk: The viewer can be sent to a missing action or told that an unchanged film was replaced.
- Status: open

## F077 - Yellow XSUB captions decode as cyan
- Scenario: Select a bitmap subtitle track on a concert recording with colour-coded singers. Send the installed XSUB decoder a two-second DXSB cue with a 2×2 block of opaque yellow pixels.
- Expected: Preserve the authored yellow RGB palette entry (255, 255, 0) in the RGBA bitmap passed to the compositor.
- Observed: `QA a yellow XSUB caption stays yellow after decoding` decoded one bitmap and logged `red := 0`, `green := 255`, `blue := 255` and `alpha := 255`. This measures decoder output before display.
- Risk: Red and blue are swapped, changing the colour cues viewers use to identify speakers.
- Status: open

Pass 2026-12-18T13:01:11+05:30 (c24d864) added Ether renewal at EOF, opening chapter replay, signed episode labels, short Resume, XSUB colour and audio description (F030). New cases 0 passed, 6 failed. QA 35 passed, 56 failed, 0 skipped.

## F078 - Steady playback repeatedly pauses with a healthy decoder buffer
- Scenario: Start a ten-minute 1080p H.264 movie with Opus audio. Supply two seconds up front and another 32 KiB picture every 40 ms with matching audio. Run the default PlaybackCore for four simulated seconds with PAUSED and PLAYING acknowledgements.
- Expected: Keep playing while the decoder has at least the configured 1.5 s healthy lead and packets arrive at playback speed.
- Observed: `QA a steady download with healthy decoder lead plays without refill pauses` logged `minLead := 1560000000` ns, `core.snapshot().bufferedVideoBytes := 1966080`, `core.snapshot().underruns := 51` and `pipe.plays() - initialPlays := 50`. The adapter received 51 Play calls including startup, giving `CHECK( 51 == 1 )`.
- Risk: Repeated buffering can interrupt a healthy download. This measures unnecessary transport commands with scripted callbacks. F065 separately covers failure to restart from a full queue.
- Status: open

## F079 - A remote repeat in Sources opens the next episode before it is shown
- Scenario: Save E01, E02 and E03 as separate HTTP links. Enter Sources through the top bar and focus E02. Queue one further Down and OK before the next application step.
- Expected: Open the last displayed selection or discard the stale OK under Astra H1.
- Observed: `QA Sources cannot play an unseen episode on a queued Down and OK` logged `shown := https://cdn.test/E02.mkv`. The single call to the open binding gave `CHECK( https://cdn.test/E03.mkv == https://cdn.test/E02.mkv )`.
- Risk: The viewer can start the wrong episode and see spoilers. The test stops at open admission.
- Status: open

## F080 - Home and Search reveal another Ether profile's viewing and search history
- Scenario: Record completion of Midnight Mystery on the adult profile, search for Midnight, then go Back and switch to the kids profile on the same server and account. Reopen Search with the same query. The injected catalogue returns 503.
- Expected: Keep the previous profile's watched status private under owner ruling 14.
- Observed: `QA Search keeps completed Ether movies inside their viewing profile` verified the adult result first. It then logged `shell.etherProfileScope() := ether|server|family|kids` and `result := Midnight Mystery - local library - ether:movie:ed-A:rep-A - watched`. Checking for an empty result gave `CHECK( false )`.
- At `c24d864`, `QA Continue Watching scopes the first Home preview to the Ether viewer` saved Space Camp at 15 minutes for the kids and a newer Midnight Mystery checkpoint at 45 minutes for the adult. Both films run two hours. With the catalogue returning 503, switching from adult to kids on Home logged `shell.etherProfileScope() := ether|server|family|kids`, `shell.focusedId() := home-cw-0`, `label("home-marquee-meta") := Resume · 75m left` and `CHECK( Midnight Mystery == Space Camp )`. The adult title remained visible in both the preview and the first Continue Watching tile.
- At `39bdcbb`, `QA recent searches stay with the Ether profile that submitted them` entered Midnight Mystery as the adult, pressed OK on Results, cleared the entry and confirmed the query in Recent. After Back, switching profiles and reopening Search with no input, the shell logged `shell.etherProfileScope() := ether|server|family|kids`, `field->text := |` and `CHECK( Midnight Mystery != Midnight Mystery )`. The previous profile's query should stay private. This reproduces with no local history or catalogue results.
- Risk: A shared TV can reveal another profile's viewing history. Even with no saved movies, a second viewer can see the previous viewer's search terms.
- Status: open

## F081 - Search loses the reason a signed link failed to open
- Scenario: Search for Concert, choose Results and press OK on the saved signed Concert.mkv link. Have the player binding report HTTP 403 on the first probe poll.
- Expected: Show the refusal on the screen that regains focus so the viewer knows why playback stopped.
- Observed: `QA Search shows the refusal when a signed result returns HTTP 403` logged `state.route := search`, `state.focusedElement := search-result-0` and `browser->sourceStatus() := Cannot play: media open failed: avformat_open_input failed (range-avio): HTTP 403`. The visible Search status was empty and checking the visible elements for the failure gave `CHECK( false )`.
- Risk: The viewer can keep retrying a refused link with no indication that a new link may be needed.
- Status: open

## F082 - Profile 7 recovery offers only the file it just refused under Versions
- Scenario: Save only `https://cdn.test/Film.DV.mkv`, open Detail from Home and press Play. Report a 2160p HEVC Dolby Vision Profile 7 stream with an enhancement layer. Press OK on the focused recovery action.
- Expected: Offer Back when there is no alternative release, per Astra's December 15 M2 qualification case.
- Observed: `QA a lone Dolby Vision link offers no dead end Versions action` confirmed zero starts and one stop. It logged `action := Versions` and `row := https://cdn.test/Film.DV.mkv (http)`. The rejected URI began at offset 0 in the focused row.
- Risk: The viewer is directed back to the same unplayable file. The Profile 7 refusal itself held.
- Status: open

## F083 - Next stays enabled in the final chapter
- Scenario: Play a two-minute movie with chapter starts at 0 and 60 s. At 90 s press Right three times from Pause.
- Expected: Disable Next when there is no later chapter, per owner ruling 5.
- Observed: `QA Next is disabled during the final chapter` confirmed Next was reachable at 30 s. At 90 s navigation returned index -1, but the check for a visible, enabled, focusable Next button receiving focus gave `CHECK_FALSE( true )`.
- Risk: The viewer lands on a control with no destination while navigating to Chapters. The chapter table is complete and within the duration.
- Status: open

All three standard checks passed. All six new failures reproduced with identical output in three focused reruns.

Pass 2026-12-18T13:53:41+05:30 (c24d864) added healthy decoder lead, queued Sources activation, Ether profile history, Search HTTP 403, Profile 7 recovery and final-chapter Next. New cases 0 passed, 6 failed. QA 35 passed, 62 failed, 0 skipped.

## F084 - Ether Retry restarts a film after Resume gets HTTP 403
- Scenario: From cold Home choose Resume at 15 minutes on Ether offer 9001. Have the first media probe report HTTP 403 before any picture. Press OK on Retry. The injected Ether service issues a different signed URL for the same profile, edition, representation, length and ETag.
- Expected: Start at the chosen checkpoint once the new probe verifies the same original, or ask again before starting over.
- Observed: `QA Ether Retry keeps Resume when the first media probe gets 403` logged `button := Resume 0:15:00`, `grants.load() := 2` and `app.snapshot().state.resume.identityKnown := true`. The only start command gave `CHECK( 0 == 900000000000 )`.
- At `39bdcbb`, `QA a second Ether probe failure keeps the original Resume position` repeated the 15-minute Resume with two successive HTTP 403 responses and two manual Retry presses. Each grant had a distinct URL and the same pinned identity and ETag. Neither refused probe started playback. The third probe logged `tv.grants.load() := 3`, `tv.app->snapshot().state.resume.identityKnown := true` and `CHECK( 0 == 900000000000 )` for the first start command.
- Risk: The viewer has to find the scene again after renewing access. The test measured the start command and did not observe a change to stored history.
- Status: open

## F085 - A late PAUSED callback stalls playback after a quick Play
- Scenario: Using the `spike-long-aac.mkv` inventory, pause on the opening picture and press Play 200 ms later. Deliver PAUSED then PLAYING after the accepted Play call. Supply another picture and audio at 40 ms.
- Expected: Resume feeding after the acknowledged Play, as in the control where PAUSED arrives before Play.
- Observed: `QA quick Play survives a delayed PAUSED followed by PLAYING` passed the control. With `delayed := true` it logged `pipe.plays() := 2`, `pipe.stats().playingCallbacks := 2`, `pipe.stats().feedReady := false` and `io.packetCount() := 2`. Video feeds gave `CHECK( 1 == 2 )` and the core reported `picture exhausted and no further media arrived before the producer reached its end`.
- Risk: A quick pause and resume can end the movie despite queued media. The callback order was scripted and its frequency on LG is unknown.
- Status: open

## F086 - Switching dubs at zero loses the opening keyframe
- Scenario: Prepare English on `long-mixed.mkv` and leave the picture paused at zero while the default audio lane fills. Request French on MediaIoWorker using PlaybackCore's Select then Prepare sequence with a new track revision and start position zero.
- Expected: Deliver the original keyframe at zero to the replacement decoder.
- Observed: `QA switching dubs at zero replays the opening keyframe` verified a keyframe at zero on the initial read. After French preparation it logged `tracks.startNs := 0` and `event->selection.audio := 2`. The first video packet for that revision gave `CHECK( false )` for keyframe and `CHECK( 5533000000 == 0 )` for its timestamp.
- Risk: The viewer can miss opening dialogue or wait for a later decodable picture. This checks the worker's output before decoder submission.
- Status: open

## F087 - A matching packet timestamp makes an XSUB caption disappear
- Scenario: Play a DivX recording with a white bitmap caption timed from 60 to 62 seconds. Decode the same DXSB bytes first with only the embedded times, then with the matching 60-second packet timestamp.
- Expected: Produce one bitmap starting at 60,000 ms and lasting 2,000 ms in both cases.
- Observed: `QA XSUB timecodes stay in sync after the opening minute` decoded the control at the authored time. With `packet.hasPts := true` and `packet.ptsNs := 60000000000`, FFmpeg reported `time code not representable in 32bit`. The wrapper returned success with `decoder.packetsSkipped() := 1` and the bitmap count gave `REQUIRE( 0 == 1 )`.
- Risk: The viewer misses the line entirely even when the packet and caption agree on its timing.
- Status: open

The first host run stopped at the existing subtitle seek unit test (`test_subtitle_service.cpp:539,541`, `CHECK( false )` and `CHECK( 0 == 2 )`). All three standard checks passed on rerun without unit changes. Three focused reruns reproduced all four new failures. The queued Exit check passed. Over loopback HTTP the worker preserved the fixture's single 12-byte HDR10+ metadata NAL byte for byte. Panel output remains unverified.

Pass 2026-12-18T17:50:36+05:30 (c24d864) added Ether Resume after HTTP 403, delayed PAUSED, opening dub switch, XSUB timing, signed HTTP HDR10+ and queued Exit. New cases 2 passed, 4 failed. QA 37 passed, 66 failed, 0 skipped.

## F088 - Resume stops feeding video before the requested picture
- Scenario: Resume `dual-audio.mkv` at 29.900 s. Feed the fixture's demuxed packets from the preceding keyframe at 28 s. The scripted decoder accepts preroll and reports a frame once fed through the first picture at or after the checkpoint.
- Expected: Feed through the picture at 29.933 s so playback can start, as it does for a 29 s checkpoint after the same keyframe.
- Observed: `QA Resume feeds through the keyframe gap to the requested picture` passed at 29 s. At `target := 29900000000` it logged `keyframe := 28000000000`, `due := 29933000000`, `pipe.stats().lastFedVideoPtsNs := 29600000000` and `core.snapshot().bufferedVideoBytes := 38197`. The landing check gave `CHECK( false )` with `seek did not land: no presentation within 5000 ms of the target from the new segment`.
- Risk: Resume can time out with video already buffered if the decoder waits for the requested picture. LG callback timing remains unverified.
- Status: open

## F089 - Refusing the first packet of a new dub ends playback without a restoration attempt
- Scenario: Play English at 20 s using the `dual-audio.mkv` inventory and choose French. The scripted pipeline accepts the new Load and video, then returns an error from Feed for the first French audio packet. Further submissions are allowed.
- Expected: Report that French was refused and make one fresh attempt to restore the previously working English track at 20 s.
- Observed: `QA a French Feed error allows one English restoration` logged `failed.streamIndex := 2`, `io.selection->audio := 2`, `core.snapshot().error := pipeline refused a packet` and `core.audioSelection().state == AudioSelectionState::Pending := true`. The load count gave `CHECK( 2 == 3 )` and the core entered Failed. F046 reaches the third Load after an asynchronous decoder error. This synchronous Feed refusal never starts it.
- Risk: Trying a different language can end the movie and leave the track change pending.
- Status: open

## F090 - A large HTTP 503 page prevents retry of the final byte range
- Scenario: Read a signed loopback HTTP link serving 2 MiB plus 512 bytes with a stable strong ETag. The first request for the final 512 bytes returns 503. The next request would serve the correct ending. Vary only the size of the error page.
- Expected: Apply the same bounded retry to both 503 responses and return the original 512 bytes intact.
- Observed: `QA a temporary 503 page cannot cost the final range of a download` recovered all 512 bytes with a 128-byte page. With `pageBytes := 4096` it logged `range := bytes=2097152-2097663`, `attempts.load() := 1`, `input.httpCode() := 503` and `input.lastError() := response exceeded the requested range window`. The read gave `CHECK( -5 == 512 )`.
- Risk: One temporary CDN failure can make the ending or a trailing media index unreadable. The test measures the range reader.
- Status: open

## F091 - Restoring saved subtitles hides a missing font warning
- Scenario: Open an episode from Home with a verified SubRip preference and the `long-mixed.mkv` inventory. Give SubtitleService an unreadable font path. Watch for a notice during the first simulated second, then choose the same track manually in the HUD.
- Expected: Keep playback active and warn the viewer that the font is unavailable when restoring the saved track.
- Observed: `QA a missing font during subtitle restoration warns the viewer` confirmed NoFont and continued player ownership of the surface. It logged `manual := Subtitles refused: no subtitle font: /src/tests/fixtures/qa-absent.ttf is not a readable face` but `restored := ` was empty. The warning check gave `CHECK( 18446744073709551615 != 18446744073709551615 )`.
- Risk: A viewer relying on saved captions can miss opening dialogue without learning why. The test injected a missing font and did not inspect the installed TV package.
- Status: open

## F092 - A fully transparent caption counts as a visible subtitle after clipping
- Scenario: On a 1920×800 recording, show a 300×48 bitmap at y=740, then repeat it at y=792. Only the eight transparent rows above the lettering fit on screen the second time.
- Expected: Count the first caption as rendered. With no visible pixels after clipping, keep the second caption hidden and leave the render count unchanged.
- Observed: `QA a clipped bitmap needs visible ink before counting a subtitle render` verified a visible pixel in the control. At 5 s it logged `opaque := 0` and `clipped.height := 8`, yet visibility gave `CHECK_FALSE( true )` and the render serial gave `CHECK( 2 == 1 )`.
- Risk: The compositor reports a line as shown when the viewer gets no readable caption.
- Status: open

All three standard host checks passed. Three focused runs reproduced all six new failures.

Pass 2026-12-18T18:43:14+05:30 (c24d864) added Resume preroll, dub Feed refusal, HTTP 503 at EOF, Ether Home privacy (F080), saved subtitle font warnings and clipped bitmap visibility. New cases 0 passed, 6 failed. QA 37 passed, 72 failed, 0 skipped.

## F093 - A Blu-ray translation outlasts its clear command or packet duration
- Scenario: Enable a forced PGS track. Supply a 1920×1080 display set with a small opaque white bitmap at 1 s, followed by a zero-object composition at 3 s. Neither packet specifies a duration. Check the SubtitleService overlay at 2 s and 4 s.
- Expected: Show the first bitmap, then remove it when the empty composition takes effect.
- Observed: `QA a PGS clear display set removes the previous translation` verified the caption at 2 s and a fresh composition after both packets. At 4 s it logged `caption.cueEndMs := 4294968295`, `service.state().diagnostics.cuesActive := 1` and `after.rgba.size() := 16`. Visibility gave `CHECK_FALSE( true )`.
- At `39bdcbb`, `QA a timed PGS translation ends at its Matroska block boundary` supplied a two-second duration on the packet at 1 s, with no separate clear command. The bitmap should expire at 3 s. The decoder and compositor logged `sample.durationNs := 2000000000`, `during.cueEndMs := 4294968295` and `after.rgba.size() := 16`. At 4 s visibility still gave `CHECK_FALSE( true )`.
- Risk: Old translations can cover later scenes. This checks overlay pixels after decoding, independently of F057's decoder lookup.
- Status: open

## F094 - Sources leaves an expired HTTP link without a Remove action
- Scenario: Save a signed episode link and open it from Sources. After the probe returns HTTP 403, hold OK on the same row, then tap OK if Remove is still absent.
- Expected: Let the viewer remove the expired link with the remote without having to open it successfully.
- Observed: `QA Sources offers removal after a signed download expires` logged `failure := Cannot play: media open failed: avformat_open_input failed (range-avio): HTTP 403`, `browser->focusedId() := source-0` and `attempts := 2`. The visible, enabled, focusable Remove action check gave `CHECK( false )`.
- Risk: Dead links accumulate in the bounded Sources list. Retrying them repeats the failure.
- Status: open

## F095 - The player announces a restored dub before receiving any audio
- Scenario: Open the `dual-audio.mkv` inventory with a verified French preference. Have the adapter acknowledge PLAYING inline, then hold all packets for ten 20 ms ticks. Supply video and French audio afterward as a control.
- Expected: Wait for evidence that the selected audio is active before announcing restoration.
- Observed: `QA saved French is not announced before any audio reaches Feed` verified stream 2 was selected. During the stall it logged `stalled.playingObserved := true`, `stalled.fedAudio := 0` and `text := Restored saved audio choice`. The notice check gave `CHECK_FALSE( true )`. The same session accepted audio once supplied.
- Risk: A viewer hears nothing while the HUD reports success. This measures the notice and packet submissions, with no receiver output measurement.
- Status: open

## F096 - A ten-second skip loses a delayed subtitle already due at the destination
- Scenario: In the existing `qa_delayed_cue_seek.cpp` case, select stream 3 of `long-mixed.mkv` and use +5 s delay. Compare playing through from 27 s with skipping directly to 37 s. The line authored at 30–34 s is due at 35–39 s.
- Expected: Supply that line in the new segment even though its original packet precedes the destination keyframe.
- Observed: `QA a ten second skip retains the caption due after positive delay` confirmed stream 3 was still selected and both runs reached 40 s. It logged `controls.delayMs := 5000`, `cueTime := 32000000000` and `CHECK( -1 == 30000000000 )` for the cue timestamp after the skip versus continuous playback. The worker returned no matching cue after the skip.
- Risk: Viewers correcting subtitle sync can miss dialogue immediately after a skip. This tests packet delivery with subtitles already enabled, independently of F035.
- Status: open

Tested the working tree at `c24d864` with pre-existing changes. Used `BUILD_ARGS=-DSILO_M2_MESA=OFF tools/qa-run.sh` because the cached Mesa experiment required missing EGL/GLES headers. The QA binary built. Both standard runs stopped before QA with 12 unit failures and `home route QA FAILED: add card logical rect`. Shell goldens passed. Ran the script's Docker QA stage separately without filters. After the F020 fake repair, the first run had 110 passed and 9 failed including the intermittent F047 timeout. F047 passed in the final run after CTest finished. All six new failures reproduced in three focused runs. F096 records a previously unlisted existing case.

Pass 2026-12-19T04:01:27+05:30 (c24d864) added title-only narration (F029), Ether Start Over (F037), Retry after subtitle Off (F055), PGS clear, expired link removal and early dub confirmation. New cases 0 passed, 6 failed. QA 111 passed, 8 failed, 0 skipped.

## F097 - An Ether seek delivers the preceding window despite contradictory offsets
- Scenario: Play an 8 MiB loopback original with four 2 MiB windows marked A through D and one stable strong ETag. Seek to 6 MiB. The cache returns C and two Content-Range headers, `bytes 4194304-6291455/8388608` followed by `bytes 6291456-8388607/8388608`.
- Expected: Refuse the ambiguous response before handing any of C to the demuxer. The clean seek should read D.
- Observed: `QA an Ether seek refuses contradictory byte offsets` verified the opening grant and read A in both runs. The clean seek returned D. The conflicting response logged `input.httpCode() := 206`, an empty lastError and `returned := C`. The read gave `CHECK( 1 <  0 )`.
- Risk: A jump can deliver the wrong part of the same original, corrupting playback. F049's conflicting ETag test passes here. This response has a single correct validator.
- Status: open

## F098 - A forced UHD translation disappears when only the PGS packet declares its canvas
- Scenario: Select a forced Blu-ray subtitle on a 3840×2160 film with a 1920×1080 overlay. At 60 s the first PGS display set declares a 3840×2160 canvas and places a 2×2 opaque white marker at (1600, 1800). Sample the overlay at 61 s with and without dimensions in the opening track inventory.
- Expected: The marker should reach (800, 900) in both cases.
- Observed: `QA a late UHD translation fits when only PGS supplies the canvas` verified the position and opacity with known track dimensions. With `known := false` it logged `state.diagnostics.packetsDecoded := 1`, `state.diagnostics.cuesActive := 1`, `frame.rgba.size() := 0` and `REQUIRE( false )` for visibility.
- Risk: Viewers can miss translations near the bottom of the picture. F028's scaling test with known dimensions passes. This case checks the service's composed frame with a scripted packet and no opening canvas size.
- Status: open

Both runs of `BUILD_ARGS=-DSILO_M2_MESA=OFF tools/qa-run.sh` built the QA binary on the working tree with pre-existing changes. CTest stopped the script before QA with 12 unit failures and `home route QA FAILED: add card logical rect`. Shell goldens passed. Ran the script's Docker QA command separately without filters. All six new failures also reproduced in three focused runs. The other eight failures were F029, F037, F055, F087 and F093–F096. No TV was used.

Pass 2026-12-19T04:55:28+05:30 (c24d864) added deleted credits in Chapters (F036), HTTP Start Over (F038), DTS profiles (F050), late Dolby Vision (F054), Ether seek offsets (F097) and UHD PGS placement (F098). New cases 0 passed, 6 failed. QA 111 passed, 14 failed, 0 skipped.

## F099 - HTTP and Ether downloads can hand gzip bytes to the demuxer
- Scenario: Play `long-mixed.mkv` from two loopback URLs. One serves the fixture unchanged and the other serves a gzip representation with `Content-Encoding: gzip`. Both serve byte ranges and supply their own strong ETags.
- Expected: Deliver the original Matroska header at media offset zero or refuse the encoded response before exposing bytes to the demuxer.
- Observed: `QA a gzip cache cannot pass compressed ranges to the MKV demuxer` read the correct four-byte header on the plain link. On the gzip link the standard reader logged `input.httpCode() := 206`, `input.size() := 5038405`, an empty error and `gzipHeader := true`. The Matroska header check gave `CHECK( false )`.
- At `39bdcbb`, `QA a second encoding header cannot certify gzip as an Ether original` used the strict Ether reader with a grant matching the cached object's length and ETag. On loopback, gzip alone produced `ENCODING_MISMATCH`. Appending a second `Content-Encoding: identity` header to the same compressed response should still fail. Instead the reader logged `input.httpCode() := 206`, `gzipHeader := true`, an empty error, `CHECK_FALSE( true )` for grant verification and `CHECK( 2 <= 0 )` for the bytes returned.
- Risk: A proxy can make a playable download unreadable. The strict reader can also mark compressed bytes as verified original media.
- Status: open

## F100 - Scrolling past refused audio tracks can hide a mix or lose focus
- Scenario: Open a remux listing six AC3 dubs before the default Japanese TrueHD track titled `Original`. Press Down ten times in the required startup chooser.
- Expected: Let the viewer see the original track and its refusal reason without selecting a substitute.
- Observed: `QA the remote can reveal a refused original below six playable dubs` found seven model rows and a visible Portuguese dub. The last row carried `no Starfish codec for audio codec: truehd`. The remote stopped at `film.menu().focusedRow() := 5` with `film.menu().windowStart() := 0`. Checking for the original title in the visible elements gave `CHECK( false )`. Playback had not started.
- The original case now passes in the working tree at `39bdcbb`. In `QA scrolling past refused mixes cannot strand the Audio chooser`, open the chooser on English AC3 followed by six unsupported FLAC dubs. Press Down once to inspect the remaining tracks, then Up seven times and OK to select AC3. The menu logged `scrolled := 1` with empty focus. After Up, `menu.windowStart() := 1` and `menu.focusedRow() := -1`. OK gave `CHECK( -1 == 1 )` for the chosen stream. The remote should be able to return to the playable mix.
- Risk: A viewer can miss the original's refusal reason or lose the ability to select any mix without leaving the chooser.
- Status: open

## F101 - A subtitle setup failure leaves the selection result error empty
- Scenario: In the existing `qa_subtitle_admission.cpp` case, select French while a movie is playing. Use the `ass-styled.mkv` inventory with script comments extending the ASS header past the service limit.
- Expected: Pass the worker's refusal to the session selection result so the caller can explain why subtitles did not start.
- Observed: `QA a late subtitle installation failure reaches the selection result` logged `admitted := true` and `session.snapshot().subtitles.errorDetail := subtitle header is 262191 bytes`. Installation finished without applying stream 2. The result logged `result.requested := 2` and an empty error, giving `CHECK_FALSE( true )` for `result.error.empty()`.
- Risk: The viewer can wait for captions after the worker has given up. Video remained in Playing. This tests the selection result, without measuring HUD notices.
- Status: open

## F102 - Large text hides the seconds in consecutive scrub previews
- Scenario: In the existing `qa_remote_checkpoints.cpp` case, pause a two-hour film at one hour with Large text enabled. Move to the timeline, press OK and step Right twice.
- Expected: The preview clock should let the viewer distinguish 1:00:10 from 1:00:20 before pressing OK.
- Observed: `QA Large text keeps ten second scrub previews distinguishable` logged `first.first := Preview 1:00:10`, `next.first := Preview 1:00:20` and `first.second.size() := 10`. The two glyph sequences were identical, giving `CHECK_FALSE( true )`. The commit correctly targeted `3620000000000` ns.
- Risk: Viewers using Large text can lose track of the destination. This compares the host painter's clock glyphs only. The marker position was excluded.
- Status: open

Six cases already on disk had no ledger evidence. They are covered in F010, F038, F045, F057, F101 and F102. In `qa_remote_checkpoints.cpp` the Large text case initially stopped at `REQUIRE( 3 == 0 )` because Up then OK activated −10s. Added the second Up and checked timeline focus so the test measures the intended preview.

Both `BUILD_ARGS=-DSILO_M2_MESA=OFF tools/qa-run.sh` runs built QA on the working tree with pre-existing changes. CTest stopped the script before QA with 12 unit failures and `home route QA FAILED: add card logical rect`. Shell goldens passed. Ran the script's Docker QA command separately without filters. All six new failures also reproduced in three focused runs. All 26 failing cases map to 24 ledger entries. No TV or live Ether server was used.

Pass 2026-12-19T09:38:28+05:30 (c24d864) added Ether revocation (F005), relative proxy signatures (F044), clipped dub labels (F050), pending captions (F072), gzip downloads (F099) and hidden TrueHD (F100). New cases 0 passed, 6 failed. QA 111 passed, 26 failed, 0 skipped.

## F103 - Ether offers a different movie under the selected Home card
- Scenario: Press OK on Sanitized Movie, item `00000000000000010000000000002a2f`, in Ether Recently Added. Have the injected catalogue return HTTP 200 with Detail for item `00000000000000010000000000002bbb`, titled Another Movie, with file 9200. Press Down.
- Expected: Reject the mismatched reply and keep the other movie's version out of the selected card's actions.
- Observed: `QA Ether shelf refuses another movie in the Detail response` logged `title := Another Movie`, `action := Play` and an offer ending in `Another.Movie.mkv`. Down focused the row keyed by the requested item and file 9200, giving `CHECK_FALSE( true )` for selectable.
- Risk: A stale catalogue reply can lead the viewer to choose a file from another title. The test stopped before requesting a grant.
- Status: open

## F104 - Ether Versions hides the difference between the original and a redub
- Scenario: Open a movie with two 2160p HDR HEVC/EAC3 offers, 9001 and 9002. Their filenames share `Sanitized.Movie.2019.2160p.UHD.BluRay.REMUX.HEVC.HDR.EAC3.5.1.` and end in `Original.mkv` and `Redub.mkv`. Press Down twice from Play and compare the focused rows painted with the fixture font.
- Expected: Show enough of the filename to distinguish the two releases before OK.
- Observed: `QA Ether shelf shows which original the remote will select` reached both file IDs and verified distinct labels. Both sizes displayed as 19 GB. The painter logged `first.size() := 67` and `CHECK_FALSE( true )` for identical glyph sequences.
- Risk: The viewer can choose the wrong release even when Ether supplied the distinguishing text. This compares the host painter's row glyphs.
- Status: open

## F105 - HTTP 429 retries run out before the advertised reopening time
- Scenario: Open a signed link on loopback. The server replies 429 with an HTTP-date Retry-After four seconds ahead, then serves a 2 MiB object once the deadline arrives.
- Expected: Wait until the announced time and retry within the reader's 60 s budget.
- Observed: `QA a dated CDN cooldown leaves a retry for the movie` logged `range-avio open failed: range 0-2097151 failed after 4 attempts: HTTP 429`, `early.load() := 3`, `servedDuringOpen := 0` and `CHECK( false )` for opened. Reopening the same URL at the deadline returned HTTP 206.
- Risk: A brief rate limit makes a working download fail to open and forces a manual retry.
- Status: open

## F106 - Subtitle diagnostics count a discarded caption as decoded
- Scenario: Enable XSUB on a damaged recording. Supply a packet truncated at `[00:00:01.000-` followed by an intact 2×2 white caption for 4–6 s. Sample the composed frame at 5 s.
- Expected: Report one decoded packet, matching the decoder's count on the same pair.
- Observed: `QA a skipped XSUB caption is not a successful decode` reproduced FFmpeg's `coded frame size 14 too small` and confirmed the second caption was visible in the composed frame. It logged `decoder.packetsSkipped() := 1`, `state.cues := 1` and an empty error detail. Comparing the service's decoded count with the decoder gave `CHECK( 2 == 1 )`.
- Risk: When the viewer reports missing lines, diagnostics overstate how many packets the decoder accepted.
- Status: open

`BUILD_ARGS=-DSILO_M2_MESA=OFF tools/qa-run.sh` built QA. CTest stopped the script before doctest with 13 unit failures and `home route QA FAILED: add card logical rect`. Shell goldens passed. Two unfiltered runs of the script's Docker QA command returned the same 33 failures. All six new cases also failed in each of three focused runs. The existing F047 timed out at `qa_remembered_tracks.cpp:54` with `REQUIRE( false )` for `ready()` in both full runs and once in isolation. That timeout does not establish which language was saved. No TV or live Ether service was used.

Pass 2026-12-20T03:52:53+05:30 (39bdcbb) added WMA Lossless selection (F001), Ether shelf Resume (F076), mismatched Detail (F103), release labels (F104), dated HTTP 429 retries (F105) and XSUB decode counts (F106). New cases 0 passed, 6 failed. QA 110 passed, 33 failed, 0 skipped.

## F107 - An Ether UHD offer can open a different file under the UHD label
- Scenario: Open Sanitized Movie from Recently Added with no checkpoint. Press Down from Play and OK on the 2160p HDR version, file 9001. The injected catalogue reuses an old 1080p offer ID. The grant service returns the extended UHD cut for today's offer and the theatrical HD cut for its saved exact selector.
- Expected: Resolve the selected current offer or refuse the conflict. A previous viewing must not override a fresh version choice.
- Observed: `QA an explicit Ether version row cannot reopen a retired offer` staged the extended UHD cut without a saved pin. With `priorPin := true`, both the focused row and `grant.versionLabel` still said 2160p HDR and 19 GB. The staged PlayDefault grant logged `grant.byteLength := 4000000000`, `CHECK( theatrical == extended )` and `CHECK( hd == uhd )`.
- At `39bdcbb`, `QA a fresh Ether grant cannot contradict the selected file size` selected file 9001 with no pin or checkpoint. The matching grant reached the open binding. When the injected grant instead identified a 4 GB replacement, the player should have refused the conflict or asked again. Both the focused offer and `grant.versionLabel` still said 2160p HDR and 19 GB. The open binding logged `grant.representationId := hd` and `CHECK( 4000000000 == 19044761600 )` for the granted versus advertised byte count. This establishes a mismatch before transfer. No picture resolution was measured.
- At `39bdcbb`, `QA Ether refuses ambiguous version rows sharing a file ID` used two current 2160p HDR offers with no saved pin. With IDs 9001 and 9002, two Down presses reached Redub. With both IDs set to 9001, Detail exposed two buttons under the same ID ending in `Original.mkv` and `Redub.mkv`. Down and OK logged `focused := true`, `tv.opens := 1` and `CHECK( false )` for `tv.starts.empty()`. Refuse conflicting selectors before starting. The injected grant cannot tell the two choices apart.
- Risk: The viewer can receive a different cut or soundtrack under the selected label. These tests inspect selection and playback commands before media transfer. F037 covers Resume and Start Over from older checkpoints.
- Status: open

## F108 - Search stops scrolling at the eighth saved episode
- Scenario: Save nine signed HTTP links named `Harbour.S01E01.mkv` through `Harbour.S01E09.mkv`. Search for Harbour, press OK on Results and press Down eight times from the first episode, one tap per shell step.
- Expected: Scroll to episode nine and let OK stage its exact link.
- Observed: `QA Down reaches the ninth episode in Search` first verified that searching for `S01E09` alone staged the ninth URI. The season query logged `narrow := false`, `tv.shell.focusedId() := search-result-7` and a row beginning `Harbour.S01E08.mkv`. The ninth episode check gave `REQUIRE( false )`.
- Risk: Viewers browsing a season have to know a more specific search term to reach later episodes.
- Status: open

## F109 - Ether Search loses the episode numbers shown on Home
- Scenario: Use the episode in the Ether Home fixture and a second card with a distinct content ID for the following episode. Search for Sanitized Series. Read the first result and press Down to the second.
- Expected: Distinguish season 2 episodes 4 and 5 using the supplied metadata.
- Observed: `QA Ether Search distinguishes episodes with the same series title` verified `S2 E4` in the Home preview. Focus moved from `search-result-0` to `search-result-1`. The two labels failed `CHECK( first != second )` with identical text `Sanitized Series - Ether catalogue - cached (remote) - 2021 - episode`.
- Risk: The viewer cannot tell which episode to open from the results and may see spoilers.
- Status: open

Both runs of `BUILD_ARGS=-DSILO_M2_MESA=OFF tools/qa-run.sh` built QA on the working tree with pre-existing changes. CTest stopped the script before the QA step with 12 unit failures and `home route QA FAILED: add card logical rect`. Shell goldens passed. Two unfiltered runs of the script's Docker QA command produced the same 38 failures. All six new cases also failed in each of three focused runs. The F047 timeout from the previous pass did not recur. No TV or live Ether service was used.

Pass 2026-12-20T04:47:36+05:30 (39bdcbb) added isolated score selection (F029), bare query tickets (F061), paused caption rollover (F064), reused Ether offers (F107), Search scrolling (F108) and episode labels (F109). New cases 0 passed, 6 failed. QA 111 passed, 38 failed, 0 skipped.

## F110 - Playback diagnostics report an unknown HEVC profile as -99
- Scenario: Share a playback report for a 4K HEVC remux. Probe `u4k10bit.mkv` and repeat route planning with only the video profile changed to FFmpeg's `AV_PROFILE_UNKNOWN` to simulate incomplete metadata.
- Expected: Keep the observed HEVC codec and width. Publish a null video profile when the probe cannot identify it.
- Observed: `QA an unreported HEVC profile stays unknown in playback evidence` confirmed profile 2 for the intact inventory. With the scripted unknown, the report logged `report.at("width").dump() := 3840`, `report.at("profile").dump() := -99` and `CHECK( false )` for the null check.
- Risk: A viewer troubleshooting a refusal can send a report that presents an internal sentinel as a measured video profile. This checks diagnostic JSON only. F071 covers AAC decoder options.
- Status: open

`BUILD_ARGS=-DSILO_M2_MESA=OFF tools/qa-run.sh` built the QA binary. CTest stopped the script before doctest with 12 unit failures and `home route QA FAILED: add card logical rect`. Shell goldens passed. Running the script's Docker QA stage separately twice produced the same 44 failures. All six new cases failed in three focused runs as well. The tests used host fixtures, loopback and injected responses. No TV or live Ether service was used.

Pass 2026-12-20T05:41:00+05:30 (39bdcbb) added Large text Resume (F043), search history (F080), repeated 403s (F084), conflicting encodings (F099), fresh grant size (F107) and unknown HEVC profile (F110). New cases 0 passed, 6 failed. QA 111 passed, 44 failed, 0 skipped.

## F111 - Add Source silently drops the last signature character at the entry limit
- Scenario: Start Add Source with a 2,048-byte HTTPS movie link ending in a partial signature. Press OK on the keyboard's `a` key to finish the signature, move down to Save and press OK.
- Expected: Keep the full link, warn that the key was refused or block submission until the viewer corrects the entry.
- Observed: `QA Add Source warns when the remote cannot finish a long signature` submitted the complete link from a 2,047-byte draft. At `size := 2048` it logged an empty `warning`, `submitted := true` and `result.uri.size() := 2048`. Comparing the submission with the intended link gave `CHECK( false )` for `intact`.
- Risk: The viewer can submit an incomplete signature with no indication that a key was lost. This checks the editor's submission only. F070 covers a successful edit hidden by clipping.
- Status: open

## F112 - A valid MP4 subtitle track gets an ASS header complaint
- Scenario: Select English `mov_text` with a binary tx3g sample description, a DejaVu Sans font table and a length-prefixed `Hello` cue.
- Expected: Accept MP4 timed text without requiring an ASS script section.
- Observed: `QA MP4 timed text does not need an ASS script header` decoded `0,0,Default,,0,0,0,,Hello` and selected stream 2. The service reported error code `none` alongside `state.errorDetail := subtitle header has no [Script Info] section` and `state.degradation := built_in_style`. The forbidden section name appeared at offset 23.
- Risk: The selection state gives a misleading reason to suspect a damaged track when investigating subtitles. The test checks the service detail only. No on-screen warning or loss of text was established.
- Status: open

## F113 - Skipping to the exact end of the credits can fail playback
- Scenario: Press +10s once with five seconds left in `dual-audio.mkv`. Use the HUD target immediately, feed the demuxed packets through end of input and model a decoder that presents only pictures at or after the seek target.
- Expected: Ignore the skip, land on a playable picture or finish cleanly when there are no pictures left.
- Observed: `QA skipping the last seconds cannot wait for a picture past the final frame` landed the control skip with 11 seconds left. With five left it logged `*io.seekTargetNs := 60021000000`, `lastPicture := 59933000000` and `core.snapshot().eosRequested := false`. The core entered Failed with `seek did not land: no presentation within 5000 ms of the target from the new segment`. The pending seek check gave `CHECK_FALSE( true )`.
- Risk: A viewer skipping the credits can hit a playback error instead of reaching the end. Unlike F062, this occurs with no input delay and a target exactly equal to the duration. Presentation callbacks were scripted.
- Status: open

`BUILD_ARGS=-DSILO_M2_MESA=OFF tools/qa-run.sh` built QA. CTest stopped the final run before the QA stage with 13 unit failures and `home route QA FAILED: add card logical rect`. Shell goldens passed. Three unfiltered runs of the script's Docker QA command had the same 50 failures, including the F047 timeout at `qa_remembered_tracks.cpp:54` (`REQUIRE( false )` for `ready()`). Three focused runs agreed on the six new cases. Search discarded the queued OK and a fresh OK opened E03 once shown. Both caption failures also reproduced against the unit target's libass-enabled objects. No TV or live Ether service was used.

Pass 2026-12-20T09:39:42+05:30 (39bdcbb) added Search repeat handling, Ether frame rate (F032), timed PGS (F093), signed-link entry (F111), MP4 subtitle diagnostics (F112) and credits skipping (F113). New cases 1 passed, 5 failed. QA 111 passed, 50 failed, 0 skipped.

## F114 - The Starfish Load request omits a known Dolby Digital Plus Atmos profile
- Scenario: Play the `spike-eac3.mkv` inventory with a scripted 48 kHz six-channel E-AC3 mix. Start PlaybackCore with the profile unknown, then repeat with FFmpeg's `AV_PROFILE_EAC3_DDP_ATMOS`.
- Expected: Include `"immersive":"ATMOS"` in BUFFERSTREAM contents for the known Atmos profile as documented in `docs/kodi-reference.md`. Leave it absent for the unknown control.
- Observed: `QA an observed EAC3 Atmos mix reaches the BUFFERSTREAM declaration` selected the same stream both times. The control passed. With `mix.profile := 30`, the serialized Load included `"ac3PlusInfo":{"channels":6,"frequency":48.0}` and `"audio":"AC3 PLUS"` but omitted `immersive`. Reading it with an empty default gave `CHECK(  == ATMOS )`.
- Risk: The adapter lacks the explicit immersive signal for a known Atmos mix. The test stops at Load. It establishes neither metadata loss in the packets nor receiver output.
- Status: open

## F115 - An Ether seek fails when a cache omits Last-Modified despite matching If-Match
- Scenario: Open an 8 MiB loopback original with a strong ETag and Last-Modified. Read A at zero and seek to 6 MiB. The server verifies If-Match and returns the same final 2 MiB of D with the pinned ETag, total and exact offsets. Omit only Last-Modified on this response.
- Expected: With the same locator, validated range and matching strong grant validator, read D. This is a compatibility concern for review. The reader header explicitly treats disappearing Last-Modified as fatal, while Astra's grant v1 requirements do not require this date.
- Observed: `QA an Ether seek survives a cache hit without Last-Modified` read D with the date present. The cache run logged `matched.load() := 2` across the two seeks, `input.httpCode() := 206`, `input.lastError() := resource changed mid-stream: Last-Modified is missing from this response` and `REQUIRE( -5 == 1 )` for the one-byte read.
- Risk: A cache that omits an optional date can interrupt a chapter jump on an unchanged original. The test measures AVIO reads only.
- Status: open

## F116 - Search misses a saved remux when the viewer types spaces between words
- Scenario: Save `https://cdn.test/Harbour.Lights.2024.2160p.mkv?sig=QA`. Enter `harbour lights` in Search, move to Results and press OK.
- Expected: Match the two adjacent title words across the filename separator and let the viewer open that exact link.
- Observed: `QA a two word movie search finds a dotted download filename` staged the exact URI for `harbour.lights`. With `query := harbour lights` it logged `message := No matches`, `shell.focusedId() := search-results` and `REQUIRE( false )` for reaching a result row.
- Risk: Finding a saved movie by title requires remembering how its release filename was punctuated. This occurs with a single saved source, independently of F108's scrolling limit.
- Status: open

Both runs of `BUILD_ARGS=-DSILO_M2_MESA=OFF tools/qa-run.sh` built QA. CTest stopped the script before the QA step with 12 unit failures and `home route QA FAILED: add card logical rect`. Shell goldens passed. The script's unfiltered Docker QA command ran all 167 cases twice. The first run had 112 passed and 55 failed. Only F047 changed on the second run, timing out at `qa_remembered_tracks.cpp:54` with `REQUIRE( false )` for `ready()`. The timeout does not establish which language was saved. All six new failures also reproduced in three focused runs. No TV or live Ether server was used.

Pass 2026-12-20T10:34:43+05:30 (39bdcbb) added EIA-608 admission (F057), short Ether Resume (F076), conflicting file IDs (F107), Atmos signalling (F114), cache seek (F115) and dotted filename Search (F116). New cases 0 passed, 6 failed. QA 111 passed, 56 failed, 0 skipped.

## F117 - Pause during a slow skip leaves the movie running
- Scenario: Play the `dual-audio.mkv` inventory, press +10s at 40 ms and withhold the next packets for one simulated second. Move Left to the enabled Pause button and press OK before the first picture at the destination. Supply ten more pictures and their audio.
- Expected: Accept or queue Pause so playback stays paused when data returns, or clearly disable the action while seeking.
- Observed: `QA Pause during a slow skip holds the movie when the picture returns` got TogglePause from the HUD while PlayerSession was Seeking. The session logged `target := 10040000000`, `accepted := false`, `after.fedVideo - before := 10`, `after.hasLanding := true` and `after.positionNs := 10400000000`. The phase was Playing, giving `CHECK( 7 == 9 )` against Paused.
- Risk: A viewer stepping away while a download catches up can miss the next scene. The host test uses scripted packets and presentation callbacks. F002 covers the reverse order of operations.
- Status: open

Six tests already in the working tree had no ledger evidence. They failed in both full runs and in a separate focused run. Two extend F065 and F067. The other four follow.

## F118 - The shell forwards Ether links that expired in transit
- Scenario: Renew the current Ether original with a fake transport that holds each response for 100 ms. Compare a 15-minute grant with one expiring 50 ms after the reported server time.
- Expected: Accept the long-lived grant. Report a renewal failure when the new link has no remaining lifetime.
- Observed: `QA an Ether renewal that expires in transit cannot replace the playing link` received a positive lifetime for the control. For `expiry := 2026-12-20T10:00:00.050Z` the shell sent the new binding to the renewal callback with `remaining := 0` and an empty `reason`. Both the rotation and empty-reason checks gave `CHECK_FALSE( true )`.
- At `39bdcbb`, `QA first Play cannot stage an Ether link already expired in transit` pressed Play on Sanitized Movie with no checkpoint. The 15-minute grant had positive remaining time after a 100 ms delay. A 50 ms grant should be refused before opening. Instead the pending Play logged `grant.expiresAt := 2026-12-20T10:00:00.050Z`, `grant.grantRemainingNs := 0`, `grant.grantDeadlineSteadyNs := 0` and `CHECK_FALSE( true )` for `tv.play->source.available`.
- Risk: The first download or a later range request could use an expired link. The tests stop at pending Play and the renewal callback, before a media request.
- Status: open

## F119 - Add Source rejects a local movie filename containing a space
- Scenario: Enter `/media/usb/Harbour Lights.mkv` in Add Source, press Down to Save and press OK.
- Expected: Submit the absolute local path with the space intact.
- Observed: `QA Add Source preserves spaces in a local movie title` submitted `/media/usb/Harbour.Lights.mkv` unchanged. The spaced title logged `path := /media/usb/Harbour Lights.mkv`, `warning := A URL or path cannot contain spaces` and `REQUIRE( false )` for submission.
- Risk: A viewer cannot save a common movie filename. The editor rejected it before any filesystem access.
- Status: open

## F120 - A late seek in a shifted TV recording skips the last keyframe
- Scenario: Scan `ts-shifted.ts` to the end, seek to 11.5 seconds and read the remaining video packets.
- Expected: Supply the preceding keyframe so a flushed decoder can start decoding the last pictures.
- Observed: `QA a late skip in a shifted TV recording still supplies a decodable picture` logged `movie.timeOrigin().ns := 299976778000`, `precedingKey := 11023222000` and `finalPicture := 11923222000`. The demuxer accepted the seek and returned `pictures := 6`. The keyframe count gave `CHECK( 0 >  0 )`.
- Risk: The viewer could lose the ending after a skip. The target precedes the final picture and the missing keyframe was observed at the demuxer, before any decoder or Feed calls.
- Status: open

## F121 - Untimed SubRip dialogue gets an opening timestamp
- Scenario: Decode the first SubRip packet from `long-mixed.mkv`. Reopen the decoder and repeat with both PTS and DTS absent, simulating a damaged download.
- Expected: Discard the untimed cue or keep its start unknown.
- Observed: `QA an untimed SubRip line cannot become an opening caption` logged `original.text.front().startMs := 2000`. The untimed packet produced `line.ass := 0,0,Default,,0,0,0,,{\an8}TOP CUE scene two`, `line.durationMs := 4000` and `CHECK( 0 != 0 )` for the start time.
- Risk: Dialogue from a later scene could appear over the opening picture. This checks the decoded cue only.
- Status: open

Both runs of `BUILD_ARGS=-DSILO_M2_MESA=OFF tools/qa-run.sh` built the QA binary. CTest stopped the script before QA with 15 then 17 unit failures, `home route QA FAILED: add card logical rect` and three shell image mismatches. The script's Docker QA command ran all 179 working-tree cases twice. The first run had 128 passed and 51 failed. Only F047 changed, timing out at `qa_remembered_tracks.cpp:54` with `REQUIRE( false )` for `ready()` on the first run and passing on the second. Three focused runs agreed on the six new cases. No TV or live Ether server was used.

Pass 2026-12-20T15:29:44+05:30 (39bdcbb) added same-URL replacement (F004), MP4 commentary (F029), Ether HDR10 (F032), Audio chooser focus (F100), Pause during a skip (F117) and the Large text clock (passed). New cases 1 passed, 5 failed. QA 129 passed, 50 failed, 0 skipped.

## F122 - Ether orders an unresolved Auto slot as an explicit UHD file
- Scenario: Open Sanitized Movie from Recently Added with no checkpoint. Press Down from Play and OK on the 2160p HDR row. Compare a concrete file 9001 with the same numbered row marked `placeholder: true` and `auto_slot: true` by the injected catalogue.
- Expected: Only the concrete file may issue an explicit grant request. An unresolved slot cannot promise the displayed version.
- Observed: `QA a numbered Ether placeholder cannot be ordered as a specific original` confirmed both flags survived parsing. The concrete file issued one explicit request. The placeholder still showed 2160p HDR and 19 GB, logged `focused := true` and `tv.play.has_value() := true`, and gave `CHECK( 1 == 0 )` for explicit requests naming file 9001.
- Risk: The viewer thinks a specific release is selected when Ether has yet to resolve it. This observes the grant request and staged Play, before any media transfer.
- Status: open

## F123 - The playback report keeps the previous Next request after a Chapters selection
- Scenario: At 20 seconds, press Right three times and OK on Next. At 61 seconds in Act, press Right and OK to open Chapters, then Down and OK on Finale.
- Expected: While the current picture still belongs to Act (index 1), the report should show Finale (index 2) as the latest requested chapter.
- Observed: `QA the Chapters list replaces the earlier Next request in diagnostics` confirmed Next first requested index 1. The menu then logged `shown := 0:02:00 - Finale` and the player binding received `jumps.back() := 2`. The UI snapshot's requested index gave `CHECK( 1 == 2 )`.
- Risk: A viewer reporting a stalled jump can supply a playback report that names the wrong request. The binding received the right target. The test stops before landing.
- Status: open

## F124 - Rewind stops working while the last pictures are still playing
- Scenario: Play the last second of `dual-audio.mkv` with a scripted decoder. After the second picture at 59.133 seconds, press Left and OK on -10s. Compare the same packets with and without the reader's end-of-input signal, before the decoder reports playback complete.
- Expected: Both presses should seek to 49.133 seconds while the control remains available.
- Observed: `QA rewind still works while the final pictures are playing` accepted the seek before end of input. After end of input it logged `before.positionNs := 59133000000`, `pictures.back() := 59933000000`, `target := 49133000000`, `draining := true`, `io.seeks := 0` and an empty session error. The session returned `CHECK( false )` for `accepted`.
- Risk: Someone who missed the final line cannot replay it with the visible skip button. The fixture has 800 ms of pictures left at the tested position. The test measures session admission with scripted callbacks.
- Status: open

`SILO_BUILD_TARGET=qa_tests BUILD_ARGS=-DSILO_M2_MESA=OFF tools/qa-run.sh` built the QA binary. Rebuilding after concurrent shell header edits cleared two crashes. CTest stopped the runner before QA with 15 unit failures on the last invocation, `home route QA FAILED: add card logical rect` and three shell image mismatches. The runner's Docker QA command ran all 185 working-tree cases twice with the same 56 failures. Both focused runs reproduced all six new failures. No TV or live Ether server was used.

Pass 2026-12-20T16:52:22+05:30 (39bdcbb) added TrueHD substitution (F032), conflicting HTTP dates (F049), expired first Play (F118), a numbered Auto slot (F122), chapter diagnostics (F123) and final-scene rewind (F124). New cases 0 passed, 6 failed. QA 129 passed, 56 failed, 0 skipped.
