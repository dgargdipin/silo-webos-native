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

## F001 - Default lossless PCM silently gives way to AC3
- Scenario: Press Play without choosing audio on a 2160p HEVC concert remux. The scripted inventory has default 5.1 `pcm_s24le` at index 1 and non-default 5.1 AC3 at index 2, both 48 kHz.
- Expected: Keep the lossless programme or require an explicit choice if it cannot be played.
- Observed: `QA default LPCM cannot silently become AC3` returned a playable route with `plan.audio.streamIndex := 2` and `plan.audio.wireCodec := AC3`. The index check reported `CHECK( 2 == 1 )`.
- Risk: The viewer gets the lossy compatibility mix without consent.
- Status: fixed-in b214914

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
- Risk: Playback can consume bytes from a different cut or corrupt the stream after a seek.
- Status: open

## F005 - Ether still reports Authenticated after playback/start returns 401
- Scenario: Complete the capabilities handshake using the Ether fixture over loopback, then open Home. The real HTTP client receives 401 from `/api/v2/home/sections`.
- Expected: Mark the credential Expired so the viewer can sign in again.
- Observed: `QA Ether expires an authenticated session on a real HTTP 401` confirmed Unauthorized and logged `response.status := 401` with `session.description() := Ether http://127.0.0.1:33307 state=Authenticated`.
- The Home case was fixed in `b55396e`. At `ded70ee`, `QA Ether expires the session when Play gets a 401` signs in with the capabilities fixture, requests original 9001 and retries after a scripted HTTP 401 on POST. The resolver returns Expired, but `session.description() := Ether https://ether.test state=Authenticated`. The retry sends the rejected grant again, giving `CHECK( 2 == 1 )` for the POST count.
- Risk: The session still claims access after rejection and can miss the sign-in prompt. Retry should wait for renewed credentials.
- Status: open

## F006 - Parentheses in a movie filename expose the signed query in error text
- Scenario: A viewer shares an open-error line containing a signed movie URL with the year in parentheses. The signature is synthetic.
- Expected: Scrub the query value in free-form error text just as for the standalone URI.
- Observed: `QA signed query after a movie year stays private in error text` confirmed that redactUri hid the value, but redactText logged `line := open failed for https://cdn.example/Movie.(2025).mkv?sig=QA_ONLY_SIGNATURE (retrying)`.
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

## F010 - A repeat chapter jump fails while new frames are advancing
- Scenario: Jump from zero to a chapter at 60 s. Once the first landing is verified at exactly 60 s, select that chapter again. Supply fresh 25 fps video from 60 s onward through the scripted producer.
- Expected: Ignore the redundant jump or accept the fresh presentation and keep playing with a verified position.
- Observed: `QA repeating a chapter jump at its exact start cannot time out` logged `clip.io.seeks := 2`, `result.requestedStartNs := 60000000000`, `result.presentationNs := 70000000000` and `result.error := seek did not land: no presentation within 5000 ms of the target from the new segment`. The verified position check returned false.
- Risk: Selecting the same chapter twice can terminate playback ten seconds later and leave no eligible resume point.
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

## F029 - A title-only commentary track displaces the default soundtrack
- Scenario: Press Play on an H.264 movie with default English 5.1 AAC at index 1 and non-default English stereo AC3 titled `Director's Commentary` at index 2. The scripted inventory has no COMMENT disposition.
- Expected: Keep the default programme or ask for an explicit choice when the title is the only commentary indication.
- Observed: `QA commentary identified only by its title cannot replace the default programme` verified both tracks were separately playable. Automatic routing logged `commentary.title := Director's Commentary`, `plan.audio.wireCodec := AC3` and `CHECK( 2 == 1 )` for the stream index.
- Risk: The viewer gets commentary in place of the film's main dialogue without choosing it.
- Status: open

Pass 2026-12-14T05:53:35+05:30 (777c9c6) added signed-link resume isolation, inline HDR10, queued audio switching, Back after failed unload, bitmap subtitle scaling and title-only commentary. New cases 0 passed, 6 failed. QA 14 passed, 17 failed, 0 skipped.

The following three failures were already in the QA suite and had no ledger entry. They reproduced at `ded70ee`. The longer closing music case extends F009 above.

## F030 - Play closes a TrueHD remux before the viewer can choose audio
- Scenario: Open the `spike-truehd.mkv` inventory with an added, playable AC3 track. Wait for the application to receive the required audio choice.
- Expected: Keep the file open for an explicit choice without starting AC3 automatically.
- Observed: `QA Play keeps a required audio choice open for the remote` logged `decision := audio track choice required: truehd: no Starfish codec for audio codec: truehd`, `status := Cannot play` and `app.snapshot().state.route := sources`. The close count gave `CHECK( 1 == 0 )`.
- Risk: The viewer cannot start the movie even when willing to select a supported track.
- Status: open

## F031 - A refused switch back to English appears applied
- Scenario: In `dual-audio.mkv`, switch from English (1) to French (2), request English before the first change completes, then deliver French audio and video at the requested position.
- Expected: Keep the refusal of the second request distinct from the successful French switch.
- Observed: `QA a second language request cannot take credit for the first switch` logged `error := an audio switch is already pending` and `result.state == player::AudioSelectionState::Applied := true`. Comparing the requested and active indices gave `CHECK( 1 == 2 )`.
- Risk: The player can report success for a language change it refused.
- Status: open

## F032 - Ether accepts a 1080p recipe as a 2160p original
- Scenario: Choose the 3840×2160 original in `playback-start-original.json`. Set only the effective recipe dimensions to 1920×1080.
- Expected: Reject the contradictory original-quality claim.
- Observed: `QA Ether cannot classify a smaller delivered picture as original quality` logged `parsed.value.delivery := original_http` and `CHECK_FALSE( true )` for `parsed.ok()`.
- Risk: A resolution reduction passes the contract parser. The resolver still blocks unverified releases, so no reduced-resolution playback was observed.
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

## F036 - Next offers a chapter beyond the end of a trimmed movie
- Scenario: Play a 90 s edit with the original chapter starts at 0, 60 and 120 s. At 75 s, press Right from Play and OK on Next.
- Expected: Stop chapter navigation at the last playable chapter, Finale.
- Observed: `QA Next cannot jump to a chapter cut out of the movie` emitted NextChapter with `hud.focusedId() := player-hud-chapter-next`, `next := 2`, `navigation.jumpTarget(next) := 90000000000` and `duration := 90000000000`.
- Risk: The remote can request a jump straight to EOF with 15 seconds of the film still to watch. The decoder landing was not tested.
- Status: open

Ran `tools/qa-run.sh` on an isolated checkout of `ded70ee` with all 43 QA cases while the shared sources were changing. All three standard checks passed there. The shared build stopped at an undefined `debugapi::appendElementTree` in `silo_shell_golden`, and a separate unit run had four failures. Added `qa_debug_support.cpp` to link the new snapshot dependency and remote key parser in QA. The QA target linked separately in the shared tree and the six new cases gave the same results. The loopback seek reached the 120 s chapter despite a 503 from the previous segment on all three additional runs.

Pass 2026-12-14T09:56:51+05:30 (ded70ee) added Sources restart, Back during a queued retry, subtitle read-ahead, trimmed chapters, Ether Play 401 (F005) and a delayed HTTP 503 on seek (passed). New cases 1 passed, 5 failed. QA 23 passed, 20 failed, 0 skipped.
