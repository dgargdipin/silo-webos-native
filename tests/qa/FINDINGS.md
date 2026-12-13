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
- Risk: The viewer is stuck on pause with no explanation.
- Status: fixed-in b214914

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

## F005 - Ether still reports Authenticated after Home returns 401
- Scenario: Complete the capabilities handshake using the Ether fixture over loopback, then open Home. The real HTTP client receives 401 from `/api/v2/home/sections`.
- Expected: Mark the credential Expired so the viewer can sign in again.
- Observed: `QA Ether expires an authenticated session on a real HTTP 401` confirmed Unauthorized and logged `response.status := 401` with `session.description() := Ether http://127.0.0.1:33307 state=Authenticated`.
- Risk: The session still claims access after rejection and can miss the sign-in prompt.
- Status: fixed-in b55396e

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
- Status: open

## F008 - Startup stalls when PLAYING depends on the first video packet
- Scenario: Start a 1080p H.264 movie. The scripted adapter completes Load and accepts Play. It will deliver PLAYING after the first accepted video Feed. The producer acknowledges preparation and queues a keyframe at zero.
- Expected: Feed the keyframe after Play acceptance, then report Playing on the actual callback.
- Observed: `QA startup can reach PLAYING when the callback needs the first Feed` logged `clip.pipeline.plays() := 1`, `clip.io.packetCount() := 1`, `result.fedVideo := 0` and `result.error := pipeline never observed playing after Play`. No frame arrived.
- Risk: The viewer waits through startup and gets an error on a pipeline with this callback ordering. The test does not establish a particular TV's callback order.
- Status: open

## F009 - Music after the last picture stalls playback instead of finishing
- Scenario: Let a clip play to the end. Script 75 frames of 25 fps H.264 and 84 stereo Opus packets of 60 ms each. Video ends at 3 s and the music continues to 5.04 s. Publish EOF once the core has collected all packets.
- Expected: Feed all 84 audio packets, submit EOS and reach natural completion.
- Observed: `QA a two second music tail drains after the last video frame` fed all 75 video packets but reported `CHECK( 76 == 84 )` for audio, `result.presentationNs := 2960000000`, `result.eosRequested := false` and `result.error := playback stalled (no fresh frame or presentation)`.
- Risk: The final 480 ms of music never reaches the adapter and the viewer gets a stall error instead of completion.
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
