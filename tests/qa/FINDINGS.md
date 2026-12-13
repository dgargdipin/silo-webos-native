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
- Status: open

## F002 - Play cannot resume a paused seek
- Scenario: Open `spike-long-aac.mkv` in PlayerSession, wait for a frame, pause, deliver PAUSED, seek to 1 s and press Play once per second for 30 simulated seconds.
- Expected: Allow playback to resume and land the seek without reopening the movie.
- Observed: `QA Play can resume a seek made while paused` logged `pipeline->plays() - plays := 0`, `session.snapshot().fedVideo - packets := 0`, `session.snapshot().hasLanding := false` and `session.snapshot().phase == media::SessionPhase::Seeking := true`. The session error stayed empty.
- Risk: The viewer is stuck on pause with no explanation.
- Status: open

## F003 - A deferred HDR refusal still permits Feed and reports success
- Scenario: Open `spike-hdr10.mp4` before LOADCOMPLETED. The host adapter queues HDR metadata, then uses the production callback dispatcher to record one failed setHdrInfo call followed by successful Play and PLAYING.
- Expected: Report the refusal and fail the route before feeding any packets.
- Observed: `QA deferred HDR refusal stops playback before Feed` logged `adapter.evidence.lastError := setHdrInfo failed` and `core.snapshot().state == player::CoreState::Playing := true`. The signallingAccepted check gave `CHECK_FALSE( true )` and the Feed count gave `CHECK( 16 == 0 )`.
- Risk: The controller reports accepted HDR signalling and proceeds despite rejection. Panel output was unobserved.
- Status: open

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
- Status: open

## F006 - Parentheses in a movie filename expose the signed query in error text
- Scenario: A viewer shares an open-error line containing a signed movie URL with the year in parentheses. The signature is synthetic.
- Expected: Scrub the query value in free-form error text just as for the standalone URI.
- Observed: `QA signed query after a movie year stays private in error text` confirmed that redactUri hid the value, but redactText logged `line := open failed for https://cdn.example/Movie.(2025).mkv?sig=QA_ONLY_SIGNATURE (retrying)`.
- Risk: A shared diagnostic can disclose a still-valid download signature.
- Status: open

Pass 2026-12-13T20:26:03+05:30 (15d3840) added LPCM selection, paused seek, deferred HDR, redirect continuity, Ether 401 and signed URL redaction. QA 1 passed (smoke), 6 failed, 0 skipped.
