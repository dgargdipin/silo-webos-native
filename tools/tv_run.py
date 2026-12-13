#!/usr/bin/env python3
"""Evidence-collecting TV run wrapper (replaces ad-hoc /tmp/fastrun*.sh).

A run is identified, snapshotted, classified and archived before anything is
cleaned up. Everything device-specific (staging, launch, cleanup) is passed in
as a command; this file contains no credentials, host names or tokens, and the
debug token is never written to the artifacts.

  SILO_DEBUG_TOKEN=... tools/tv_run.py --fixture a.mkv --binary silo.ipk \
      --binary-elf /tmp/silo-pkg/silo --staged-fixture /tmp/silo-pkg/fixture.mkv \
      --stage-cmd './tools/stage-tv.sh' --launch-cmd './tools/launch-tv.sh' \
      --cleanup-cmd './tools/close-tv.sh'

Artifact identity is the executable the TV runs, not the container it came in:
an IPK is hashed through its packaged ELF (or --binary-elf names the staged
ELF), and the fixture hash is of the artifact actually staged
(--staged-fixture, or a hash the stage command declares in
SILO_STAGE_MANIFEST). A stage declaration that contradicts an explicitly
pinned artifact is an input failure, never an override. The run identity goes
to staging and launch in the environment and to launch-env.sh
(SILO_LAUNCH_ENV_FILE), which a launch wrapper can source on the TV so it
reaches the app process; /state must echo it.

The runner also writes spike.identity.json (SILO_STAGE_IDENTITY), the file the
app reads once at startup: a JSON object with "runId" (the run id the app
echoes in /state.run.id), and "binarySha256"/"fixtureSha256" (64 lowercase hex
digits, or null when that artifact was not staged). The document is also passed
inline as SILO_STAGE_IDENTITY_JSON (and in launch-env.sh), because a TV-side
wrapper cannot read a host path. The stage command installs it in the app
directory; after the stage manifest is merged the runner rewrites the same path
with the exact final identity, so the install command must install the final
SILO_STAGE_IDENTITY_JSON as spike.identity.json on the DEVICE. The runner does
not trust a reread of its own host file: the install command copies the
descriptor it reads back from the device into SILO_IDENTITY_READBACK, and a
readback that is not the final identity aborts the run before Luna is
dispatched. The app publishes the staged identity back in /state.run, and ok
requires it to match the runner's final identity, so a wrapper that installed
something else fails as artifact-mismatch instead of silently running with a
stale descriptor.

Token: SILO_DEBUG_TOKEN or --token-file (never logged).
Exit: 0 only for outcome "ok"; every other outcome is nonzero and named in
out/final.json (machine-readable, distinct per failure class).

/state groups (audit section 4.2) are normalized in normalize_state(): fields
the app does not expose stay null. Unknown data is never guessed -- in
particular audio.presentedPtsNs is never filled from the video clock.
"""
import argparse
import fcntl
import hashlib
import io
import json
import os
import shlex
import subprocess
import sys
import tarfile
import tempfile
import time
import urllib.request

TERMINAL_LOG_MARKERS = ("spike: done", "spike-failed")
AR_MAGIC = b"!<arch>\n"
ELF_MAGIC = b"\x7fELF"

# Player windows a zero-frame run must outlast before the runner rejects it:
# the 5s first-frame deadline, the 5s bounded preroll escape and the 10s EOS
# completion timeout. Measured from the first Feed, not from process startup.
PLAYER_FIRST_FRAME_MS = 5000
PLAYER_PREROLL_ESCAPE_MS = 5000
PLAYER_EOS_COMPLETION_MS = 10000
MIN_ZERO_FRAME_GRACE_MS = (PLAYER_FIRST_FRAME_MS + PLAYER_PREROLL_ESCAPE_MS
                          + PLAYER_EOS_COMPLETION_MS)

FAILED_STAGES = ("failed", "error")
FAILED_OUTCOMES = ("failed", "error", "rejected", "timeout", "cancelled")
SUCCESS_OUTCOMES = ("ok", "success", "completed", "done")

# The exact EOS identity the app may publish in /state.session. A value that is
# not a whole number (a boolean, a fraction or an explicit null) is corrupt
# evidence: it is never truncated and never aliases a different request.
EOS_IDENTITY_FIELDS = ("generation", "eosRequested", "eosCompleted", "eosPending",
                       "eosPendingGeneration", "eosSettledRequest",
                       "eosSettledGeneration")


# ---------------------------------------------------------------- helpers


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def is_sha256(value):
    """A published or declared hash is 64 hex digits, nothing else."""
    return (isinstance(value, str) and len(value) == 64
            and all(ch in "0123456789abcdef" for ch in value.lower()))


def _ar_members(path):
    """(name, bytes) for each member of a System V/GNU ar archive (an IPK)."""
    with open(path, "rb") as f:
        if f.read(len(AR_MAGIC)) != AR_MAGIC:
            raise ValueError("%s: not an ar archive" % path)
        while True:
            header = f.read(60)
            if not header:
                return
            if len(header) != 60 or header[58:60] != b"`\n":
                raise ValueError("%s: malformed ar header" % path)
            name = header[:16].decode("utf-8", "replace").strip().rstrip("/")
            size = int(header[48:58].decode("ascii").strip())
            data = f.read(size)
            if len(data) != size:
                raise ValueError("%s: truncated ar member %s" % (path, name))
            if size % 2:
                f.read(1)  # members are two-byte aligned
            yield name, data


def ipk_payload_elf(path):
    """The app executable packaged in an IPK, as bytes.

    An IPK is an ar archive of debian-binary, control.tar.* and data.tar.*;
    the installed app is usr/palm/applications/<id>/<appinfo main> inside
    data.tar. Those are the bytes /proc/self/exe holds at run time.
    """
    payload = next((data for name, data in _ar_members(path)
                    if name.startswith("data.tar")), None)
    if payload is None:
        raise ValueError("%s: no data.tar payload" % path)
    with tarfile.open(fileobj=io.BytesIO(payload), mode="r:*") as tar:
        appinfo = next((m for m in tar.getmembers()
                        if m.isfile()
                        and m.name.startswith("usr/palm/applications/")
                        and m.name.endswith("/appinfo.json")), None)
        if appinfo is None:
            raise ValueError("%s: no usr/palm/applications/*/appinfo.json" % path)
        main = json.load(tar.extractfile(appinfo)).get("main") or "silo"
        member = appinfo.name[:-len("appinfo.json")] + main
        try:
            executable = tar.extractfile(member)
        except KeyError:
            executable = None
        if executable is None:
            raise ValueError("%s: no %s in the payload" % (path, member))
        return executable.read()


def binary_artifact_sha256(path, binary_elf=None):
    """SHA-256 of the executable the TV runs, never of its container.

    The app hashes /proc/self/exe (the installed ELF), so hashing the IPK
    itself can never match. ``binary_elf`` names the staged ELF explicitly
    (e.g. $STAGING/silo); otherwise an IPK is read through to its payload ELF
    and a bare ELF is hashed as-is.
    """
    source = binary_elf or path
    with open(source, "rb") as f:
        magic = f.read(len(AR_MAGIC))
    if magic.startswith(ELF_MAGIC):
        return sha256_file(source)
    if magic == AR_MAGIC and not binary_elf:
        return hashlib.sha256(ipk_payload_elf(source)).hexdigest()
    raise ValueError("%s: not an ELF%s; pass --binary-elf" %
                     (source, " or an IPK" if not binary_elf else ""))


def read_staged_identity(path):
    """Hashes the stage command declares for the artifacts it actually staged.

    The stage command writes SILO_STAGE_MANIFEST as a JSON object with
    optional binarySha256/fixtureSha256. A declared value that is not a
    sha256 is an input failure: untrusted identity is worse than none.
    """
    if not os.path.exists(path):
        return {}
    with open(path) as f:
        raw = json.load(f)
    if not isinstance(raw, dict):
        raise ValueError("%s: expected a JSON object" % path)
    identity = {}
    for key in ("binarySha256", "fixtureSha256"):
        value = raw.get(key)
        if value is None:
            continue
        if not is_sha256(value):
            raise ValueError("%s: %s is not a sha256: %r" % (path, key, value))
        identity[key] = value.lower()
    return identity


def merge_staged_identity(expected, declared):
    """The run identity with stage declarations checked against expectations.

    A declaration may fill a hash the inputs did not pin, but it must never
    replace one: the stage command does not get to redefine the artifact the
    caller explicitly supplied. A conflict is a ValueError; ``expected`` is
    left untouched so the pinned identity survives the failure.
    """
    merged = dict(expected)
    for key, value in declared.items():
        pinned = expected.get(key)
        if pinned is not None and value != pinned:
            raise ValueError("%s: stage manifest declares %s but the pinned artifact is %s"
                             % (key, value, pinned))
        merged[key] = value
    return merged


def identity_document(run_meta):
    """The spike.identity.json document the app reads once at startup.

    Format: a JSON object with "runId" (the run id the app must echo in
    /state.run.id) and "binarySha256"/"fixtureSha256" (64 lowercase hex
    digits of the ELF the TV runs and the staged fixture, or null when that
    artifact is unavailable). Extra keys are not part of the format. The app
    parses this exact document with player::parseRunIdentity
    (src/player/load_payload.cpp), which reads these three keys.
    """
    return {"runId": run_meta.get("id"),
            "binarySha256": run_meta.get("binarySha256"),
            "fixtureSha256": run_meta.get("fixtureSha256")}


def identity_json(run_meta):
    """The identity document as one environment-safe JSON string."""
    return json.dumps(identity_document(run_meta), sort_keys=True)


def write_identity_file(path, run_meta):
    write_json(path, identity_document(run_meta))


def write_launch_env(path, identity):
    """Shell snippet exporting the run identity for the TV-side launcher.

    ares-launch starts the app from Luna, so the launching shell's
    environment does not cross into the app process. The launch command gets
    this file's path (SILO_LAUNCH_ENV_FILE) in addition to the variables
    themselves: a wrapper with a TV shell can source it in the app's
    environment, and the file is evidence of exactly what was transported.
    """
    with open(path, "w") as f:
        for key in sorted(identity):
            f.write("export %s=%s\n" % (key, shlex.quote(identity[key])))


def mono_ms():
    return time.monotonic() * 1000.0


def generate_run_id(stamp=None):
    """Run id unique even when two runs start in the same wall-clock second."""
    stamp = stamp or time.strftime("%Y%m%d-%H%M%S")
    return "run-%s-%s" % (stamp, os.urandom(6).hex())


def player_of(state):
    p = state.get("player") if isinstance(state, dict) else None
    return p if isinstance(p, dict) else {}


def as_int(value):
    if isinstance(value, bool):
        return None
    if isinstance(value, int):
        return value
    if isinstance(value, float):
        return int(value)
    return None


def as_ms(value):
    """Milliseconds with the fraction intact.

    int() truncates toward zero, so a -0.8 ms minimum lead (starvation) would
    be reported as 0 and look healthy.
    """
    if isinstance(value, bool):
        return None
    if isinstance(value, (int, float)):
        return value
    return None


_INVALID = object()


def exact_int(value):
    """An exact unsigned identity value: None when absent, _INVALID otherwise.

    A typed identity is a whole non-negative number. A boolean is not one,
    and 2.8 is not 2 -- truncating a fractional id would let a corrupt
    counter settle a different request. A negative id is corrupt too: these
    fields are unsigned, so -1 must never alias a real request or generation.
    Integral JSON numbers (2.0) are accepted because they denote exactly that
    integer.
    """
    if value is None:
        return None
    if isinstance(value, bool):
        return _INVALID
    if isinstance(value, int):
        return value if value >= 0 else _INVALID
    if isinstance(value, float) and value.is_integer():
        return int(value) if value >= 0 else _INVALID
    return _INVALID


def terminal_flags(session, log):
    """(failed, successful) from the authoritative typed stage/outcome.

    When the app publishes a typed stage it is authoritative: only stage
    ``done`` is success, even when a stale outcome says done. Without a stage
    the typed outcome decides, and a stale "spike: done" log marker cannot
    promote a non-terminal state to success. A failure in any source always
    wins.
    """
    stage = str(session.get("stage") or "").strip().lower()
    outcome = str(session.get("outcome") or "").strip().lower()
    failed = ("spike-failed" in log or stage in FAILED_STAGES
              or outcome in FAILED_OUTCOMES)
    if stage:
        successful = stage == "done"
    elif outcome:
        successful = outcome in SUCCESS_OUTCOMES
    else:
        successful = "spike: done" in log
    return failed, successful


def eos_completion(session, counters):
    """EOS evidence for the snapshot's current generation.

    Returns (settled, settledGeneration, settledRequest): settled is True
    only when the request reserved in the current generation has settled,
    False when the app explicitly reports a pending or unsettled request, and
    None when it publishes no EOS fact. The generation/request pair is the
    exact identity of the completion (None when unknown), so saved evidence
    is validated against the current request instead of being one boolean.

    The app's exact fields are authoritative. eosRequested/eosCompleted are
    cumulative across generations, so completed=1/requested=1 from generation
    1 must not look settled in generation 2: eosSettledGeneration decides.
    One firmware callback settles exactly one reserved request, so a pending
    request is never settled and completed=1/requested=2 is not a completion.
    An explicitly unsettled flag vetoes stale counters inherited across a
    flush. A typed identity is a whole number and complete: a fractional id,
    a boolean, or a settled generation without its settled request is corrupt
    evidence and is rejected before any legacy fallback. The flat settled flag
    is a legacy fallback only when the app publishes no typed counters.

    An ABSENT identity field is legacy: the app never had it, so the counters
    fallback may still apply. An EXPLICIT null is different -- the app claims
    the identity exists but is unknown -- and it is rejected exactly like a
    fraction or a boolean: an unknown identity cannot prove the current
    request settled.
    """
    explicit_null = session.get("eosExplicitNull") or ()

    def identity(name):
        value = exact_int(session.get(name))
        if value is None and name in explicit_null:
            return _INVALID
        return value

    gen = identity("generation")
    req = identity("eosRequested")
    comp = identity("eosCompleted")
    pending = identity("eosPending")
    pending_gen = identity("eosPendingGeneration")
    settled_req = identity("eosSettledRequest")
    settled_gen = identity("eosSettledGeneration")
    flat = counters.get("eosSettled")

    # A noninteger identity cannot prove anything: never truncate it, never
    # let it fall through to the flat flag or to inherited legacy counters.
    if any(v is _INVALID for v in (gen, req, comp, pending, pending_gen,
                                   settled_req, settled_gen)):
        return False, None, None

    # A reserved request is pending until its callback settles it: neither a
    # stale flat flag nor an inherited completion may satisfy it.
    if pending:
        return False, settled_gen, settled_req
    if flat is False:
        return False, settled_gen, settled_req
    if settled_req is not None or settled_gen is not None:
        # Exact identity published: it must be complete. Zero means nothing
        # has settled yet, and a completion is only the current request when
        # BOTH its generation and its request id match. A missing generation
        # cannot prove the current one, and counters that contradict the
        # settled id are inconsistent.
        if settled_req is None or settled_gen is None or gen is None:
            return False, settled_gen, settled_req
        if settled_req <= 0:
            return False, settled_gen, settled_req
        if settled_gen != gen:
            return False, settled_gen, settled_req
        if req is None or comp is None:
            return False, settled_gen, settled_req
        if settled_req != req or settled_req != comp or comp > req:
            return False, settled_gen, settled_req
        return True, settled_gen, settled_req
    if req is not None or comp is not None:
        # Typed counters without a settled identity: both counts are needed,
        # so a half-published pair is incomplete, not permission to fall back.
        if req is None or comp is None:
            return False, None, None
        # The last request is settled only when it is also the last
        # completion, exactly.
        return req > 0 and comp == req, gen, comp
    return flat, None, None


# ------------------------------------------------------- state normalization


def normalize_state(state, run_meta, seq, elapsed_ms):
    """Map /state into the player.schemaVersion=1 groups.

    Typed groups are read from ``player``: the app never publishes root-level
    run/session/video groups. Without schemaVersion=1 the flat compatibility
    fields are used only where they mean the same fact. Everything the app
    does not publish stays null -- a resolution cap is not a stream dimension,
    a segment dispatch is not a Play acceptance, and the video clock is not
    audio presentation.
    """
    p = player_of(state)
    schema = as_int(p.get("schemaVersion"))
    typed = schema == 1

    def group(name):
        g = p.get(name) if typed else None
        return g if isinstance(g, dict) else {}

    run_g = group("run")
    session_g = group("session")
    clock_g = group("clock")
    video_g = group("video")
    audio_g = group("audio")
    pipeline_g = group("pipeline")
    timing_g = group("timing")

    # Flat compatibility fields (existing app). -1 is the app's unknown
    # sentinel; other negative media timestamps are preserved.
    def flat(key, sentinel=-1):
        n = as_int(p.get(key))
        return None if n is None or n == sentinel else n

    def num(g, key, flat_key=None):
        if typed and key in g:
            return as_int(g.get(key))
        return flat(flat_key) if flat_key else None

    pres = num(clock_g, "presentationPtsNs", "presentationPtsNs")
    last_video = num(video_g, "lastFedPtsNs", "lastFedVideoPtsNs")
    last_audio = num(audio_g, "lastFedPtsNs", "lastFedAudioPtsNs")
    max_video_end = num(video_g, "maxFedEndNs")
    max_audio_end = num(audio_g, "maxFedEndNs")

    def lead(accepted_end):
        # player.schemaVersion=1: leadMs = (maxFedEndNs - presentationPtsNs)/1e6.
        # Positive means fed ahead of the clock; negative is starvation. The
        # last accepted PTS is not the accepted end: without maxFedEndNs the
        # lead is unavailable (null), never a different fact.
        if pres is None or accepted_end is None:
            return None
        return round((accepted_end - pres) / 1e6, 3)

    first_failure = None
    if p.get("startupFailed"):
        first_failure = "startup-failed: " + str(p.get("lastError") or "")
    elif pipeline_g.get("firstError"):
        first_failure = str(pipeline_g.get("firstError"))
    elif pipeline_g.get("lastError") is not None:
        first_failure = str(pipeline_g.get("lastError"))
    elif p.get("lastError"):
        first_failure = str(p["lastError"])

    stage_names = {1: "feeding", 2: "draining", 3: "done", 4: "failed"}
    stage = session_g.get("stage")
    if isinstance(stage, int):
        stage = stage_names.get(stage, stage)
    if stage is None:
        stage = stage_names.get(as_int(p.get("spikeStage")))

    def flat_bool(key):
        return bool(p[key]) if key in p else None

    def timing(name):
        v = timing_g.get(name)
        if not isinstance(v, dict) and name in ("renderMs", "swapMs"):
            v = p.get(name)  # same measurement, flat compatibility field
        if not isinstance(v, dict):
            return None
        return {"n": as_int(v.get("n")), "avg": v.get("avg"),
                "p95": v.get("p95"), "max": v.get("max")}

    return {
        "schemaVersion": schema,
        "run": {
            # Only the app's own id counts as run identity; the host id is
            # recorded as expectedId so an existing process cannot pass.
            "id": run_g.get("id"),
            "idSource": "app" if run_g.get("id") is not None else "unavailable",
            "expectedId": run_meta.get("id"),
            "gitSha": run_g.get("gitSha"),
            "binarySha256": run_g.get("binarySha256"),
            "fixtureSha256": run_g.get("fixtureSha256"),
            # The identity the app actually read (descriptor or launch env).
            # A stale descriptor is visible here and never silently accepted.
            "binarySha256Staged": run_g.get("binarySha256Staged"),
            "fixtureSha256Staged": run_g.get("fixtureSha256Staged"),
            "mode": run_g.get("mode"),
            "firmware": run_g.get("firmware"),
            "platformCode": flat("platformCode"),
            "elapsedMs": (as_int(run_g.get("elapsedMs"))
                          if typed and run_g.get("elapsedMs") is not None
                          else round(elapsed_ms, 1)),
            "snapshotSeq": (as_int(run_g.get("snapshotSeq"))
                            if typed and run_g.get("snapshotSeq") is not None else seq),
        },
        "session": {
            "generation": session_g.get("generation"),
            "segmentId": session_g.get("segmentId"),
            "stage": stage,
            "loaded": session_g.get("loaded") if "loaded" in session_g else flat_bool("loaded"),
            # startSegmentAccepted is only a segment dispatch, not Play().
            "playAccepted": session_g.get("playAccepted"),
            # A flat "playing" is Play()'s return, not observed presentation.
            "playingObserved": session_g.get("playingObserved"),
            "demuxEof": session_g.get("demuxEof"),
            "eosRequested": session_g.get("eosRequested"),
            "eosCompleted": session_g.get("eosCompleted"),
            # Exact identity of the completion (generation and request id).
            # Cumulative counters alone cannot tell generation 2 that
            # generation 1 settled. Kept raw: eos_completion rejects a
            # fractional or boolean identity instead of truncating it here.
            "eosPending": session_g.get("eosPending"),
            "eosPendingGeneration": session_g.get("eosPendingGeneration"),
            "eosSettledRequest": session_g.get("eosSettledRequest"),
            "eosSettledGeneration": session_g.get("eosSettledGeneration"),
            # Identity keys the app published as an explicit null: a claim of
            # unknown identity, not an absent legacy field (see eos_completion).
            "eosExplicitNull": sorted(k for k in EOS_IDENTITY_FIELDS
                                      if k in session_g and session_g[k] is None),
            "unloadCompleted": session_g.get("unloadCompleted"),
            "firstFailure": first_failure,
            "outcome": session_g.get("outcome"),
        },
        "clock": {
            "presentationPtsNs": pres,
            "presentationAgeMs": as_int(clock_g.get("presentationAgeMs")),
            "frameReadyCount": num(clock_g, "frameReadyCount", "frameReady"),
            "playbackRate": clock_g.get("playbackRate"),
            "maxCallbackGapMs": as_int(clock_g.get("maxCallbackGapMs")),
            "droppedFrames": num(clock_g, "droppedFrames", "droppedFrames"),
        },
        "video": {
            "streamIndex": as_int(video_g.get("streamIndex")),
            "codec": video_g.get("sourceCodec"),
            "sourceCodec": video_g.get("sourceCodec"),
            "wireCodec": video_g.get("wireCodec"),
            # Actual stream geometry only; maxResWidth/Height are firmware caps.
            "width": as_int(video_g.get("width")),
            "height": as_int(video_g.get("height")),
            "fpsRate": as_int(video_g.get("fpsRate")),
            "fpsScale": as_int(video_g.get("fpsScale")),
            "hdrType": video_g.get("hdrType"),
            "dvProfile": as_int(video_g.get("dvProfile")),
            "dvCompatibilityId": as_int(video_g.get("dvCompatibilityId")),
            "elPresent": video_g.get("elPresent"),
            "rpuPresent": video_g.get("rpuPresent"),
            "exportedReady": video_g.get("exportedReady"),
            "lastAcceptedPtsNs": last_video,
            "maxAcceptedEndNs": max_video_end,
            "presentationPtsNs": pres,
            "queuePackets": as_int(video_g.get("queuePackets")),
            "queueBytes": as_int(video_g.get("queueBytes")),
            "fedPackets": num(video_g, "fedPackets", "fedVideoPackets"),
            "fedBytes": as_int(video_g.get("fedBytes")),
            # Aggregate BufferFull is pipeline-level, not a per-stream fact.
            "feedFull": as_int(video_g.get("feedFullCount")),
            "minLeadMs": as_ms(video_g.get("minLeadMs")),
            "maxFeedGapMs": as_int(video_g.get("maxFeedGapMs")),
            "acceptedLeadMs": lead(max_video_end),
        },
        "audio": {
            "streamIndex": as_int(audio_g.get("streamIndex")),
            "sourceCodec": audio_g.get("sourceCodec"),
            "wireCodec": audio_g.get("wireCodec"),
            "profile": audio_g.get("profile"),
            "channels": as_int(audio_g.get("channels")),
            "sampleRateHz": as_int(audio_g.get("sampleRateHz", audio_g.get("sampleRate"))),
            "layout": audio_g.get("layout"),
            "framing": audio_g.get("framing"),
            "route": audio_g.get("route"),
            "lastAcceptedPtsNs": last_audio,
            "maxAcceptedEndNs": max_audio_end,
            "fedPackets": num(audio_g, "fedPackets", "fedAudioPackets"),
            "fedBytes": as_int(audio_g.get("fedBytes")),
            "queuePackets": as_int(audio_g.get("queuePackets")),
            "queueBytes": as_int(audio_g.get("queueBytes")),
            # Aggregate BufferFull is pipeline-level, not a per-stream fact.
            "feedFull": as_int(audio_g.get("feedFullCount")),
            "minLeadMs": as_ms(audio_g.get("minLeadMs")),
            "maxFeedGapMs": as_int(audio_g.get("maxFeedGapMs")),
            "acceptedLeadMs": lead(max_audio_end),
            # Independent audio presentation stays null: the shared pipeline
            # clock is not proof of audio output and the video PTS is never
            # copied into it (audit 4.4).
            "presentedPtsNs": as_int(audio_g.get("presentedPtsNs")),
            "bufferUsedBytes": as_int(audio_g.get("bufferUsedBytes")),
            "bufferTotalBytes": as_int(audio_g.get("bufferTotalBytes")),
            "trackSelected": num(audio_g, "trackSelected", "activeAudioStream"),
        },
        "output": {
            "windowExported": str(state.get("route", "")).endswith(":exported"),
            "overlayClearAlpha": None,
            "videoVisibleVerified": None,
            "audioAudibleVerified": None,
        },
        "pipeline": {
            "bufferLowCount": as_int(pipeline_g.get("bufferLowCount")),
            "bufferFullCount": num(pipeline_g, "bufferFullCount", "bufferFullEvents"),
            "feedErrors": num(pipeline_g, "feedErrors", "feedErrors"),
            "errors": num(pipeline_g, "errors", "errors"),
            "firstError": pipeline_g.get("firstError"),
            "lastError": pipeline_g.get("lastError") if typed else p.get("lastError"),
            "recentEvents": pipeline_g.get("recentEvents") if typed else p.get("recentEvents"),
        },
        "timing": {name: timing(name) for name in
                   ("loopMs", "renderMs", "swapMs", "demuxMs", "feedMs")},
        # Compatibility counters, filled from the typed group that owns the
        # same fact when the app publishes one. Unavailable stays null.
        "counters": {
            "loads": flat("loads"),
            "loadCompleted": flat("loadCompleted"),
            "unloads": flat("unloads"),
            "unloadCompleted": num(session_g, "unloadCompleted", "unloadCompleted"),
            "frameReady": num(clock_g, "frameReadyCount", "frameReady"),
            "errors": num(pipeline_g, "errors", "errors"),
            "feedOk": flat("feedOk"),
            "feedErrors": num(pipeline_g, "feedErrors", "feedErrors"),
            "fedVideoPackets": num(video_g, "fedPackets", "fedVideoPackets"),
            "fedAudioPackets": num(audio_g, "fedPackets", "fedAudioPackets"),
            "endOfStream": flat("endOfStream"),
            "eosSettled": flat_bool("eosSettled"),
            "droppedFrames": num(clock_g, "droppedFrames", "droppedFrames"),
            "lastEvent": p.get("lastEvent"),
            "lastError": (pipeline_g.get("lastError", p.get("lastError"))
                            if typed else p.get("lastError")),
        },
    }


def artifact_identity(snap, run_meta, require_all=False):
    """Mismatch detail when device artifact identity is not fully verified.

    Schema v1 promises both hashes, so ``require_all`` (the ok decision)
    requires BOTH the staged hash and the device hash for each artifact: one
    matching hash is not evidence for the other, and a missing host artifact
    must fail rather than bypass verification. Before ``require_all`` an
    unpublished hash may still be pending publication, but a device hash with
    no staged counterpart can never verify and fails immediately. An actual
    mismatch always fails.

    The staged hash is what the app read from spike.identity.json (or the
    launch environment). It must be the runner's FINAL identity: a stale
    descriptor is a mismatch even when the device hash of the opened file is
    correct, because the run would otherwise be reported under an identity the
    app never received.
    """
    keys = ("binarySha256", "fixtureSha256")
    published = [(k, snap["run"].get(k)) for k in keys]
    if snap.get("schemaVersion") != 1 and not any(v is not None for _, v in published):
        return "device published no artifact identity" if require_all else None
    for key, pub in published:
        want = run_meta.get(key)
        if pub is not None:
            if not is_sha256(pub):
                return "%s: device hash is not a sha256: %r" % (key, pub)
            if want is None:
                return "%s: device published %s but no host artifact was staged" % (key, pub)
            if pub != want:
                return "%s: device %s != staged %s" % (key, pub, want)
        elif require_all:
            return "%s: device did not publish a hash" % key
        staged = snap["run"].get(key + "Staged")
        if staged is not None:
            if not is_sha256(staged):
                return "%s: app staged identity is not a sha256: %r" % (key, staged)
            if want is None:
                return "%s: app staged %s but no host artifact was staged" % (key, staged)
            if staged != want:
                return ("%s: app staged %s != runner final %s (stale descriptor)"
                        % (key, staged, want))
        elif require_all and want is not None:
            return "%s: app published no staged identity (descriptor not installed)" % key
    return None


# ------------------------------------------------------------- event history


class EventHistory:
    """Reconstruct chronology from the bounded /state.log ring.

    Each poll returns the last N lines. The longest overlap with what we
    already have is appended. When the ring wrapped (no overlap) the merge is
    discontinuous: the whole batch is appended and one discontinuity counted,
    because the exact number of lost lines cannot be known from a ring.
    """

    def __init__(self):
        self.lines = []
        self.discontinuities = 0

    def update(self, batch):
        if not batch:
            return
        best = 0
        for n in range(min(len(batch), len(self.lines)), 0, -1):
            if self.lines[-n:] == batch[:n]:
                best = n
                break
        if best == 0 and self.lines:
            self.discontinuities += 1
            self.lines.extend(batch)
        else:
            self.lines.extend(batch[best:])

    def as_dict(self):
        return {"lines": self.lines, "discontinuities": self.discontinuities}


# --------------------------------------------------------------- classifiers


def classify(snap, raw, args, first_seen_ms, now_ms, ever_reachable,
             consecutive_http_failures, fixture_present, binary_present, run_id_changed,
             expected_run_id=None, artifact_mismatch=None, eos_settled_generations=None,
             first_feed_ms=None):
    """Return (outcome, detail) or (None, None).

    Rule order is deliberate: identity and input evidence come before playback
    criteria, and "ok" is only returned for a terminal state with positive
    frame progression, an authoritative successful terminal stage and no
    pending unload. ``eos_settled_generations`` carries settled EOS evidence
    observed earlier keyed by session generation: unload clears the live flag,
    and a completion from an older generation must not satisfy the current
    one. ``first_feed_ms`` is when video feeding first started; the zero-frame
    grace must not include startup.
    """
    c = snap["counters"]
    session = snap["session"]
    pipeline = snap["pipeline"]
    p = player_of(raw)
    log = " ".join(str(x) for x in raw.get("log") or []) if isinstance(raw.get("log"), list) else ""
    elapsed = now_ms - first_seen_ms
    if not fixture_present:
        return "missing-file", "fixture not found: " + str(args.fixture)
    if not binary_present:
        return "missing-file", "binary not found: " + str(args.binary)
    if ever_reachable and consecutive_http_failures >= 3:
        return "crash", "state endpoint stopped answering after being reachable"
    if not ever_reachable and elapsed > args.deadline_ms:
        return "http-error", "state endpoint never answered"
    if run_id_changed:
        return "run-id-changed", run_id_changed
    if artifact_mismatch:
        return "artifact-mismatch", artifact_mismatch
    if args.expect_codec:
        codec = snap["video"]["codec"]
        if codec is None:
            return "codec-unverified", "app exposes no stream codec in /state"
        if str(codec).lower() != args.expect_codec.lower():
            return "codec-mismatch", "expected %s got %s" % (args.expect_codec, codec)
    if c["feedErrors"] and not args.allow_feed_errors:
        return "rejected-feed", "feedErrors=%d" % c["feedErrors"]
    if p.get("startupFailed"):
        return "rejected-feed", "startup failed: " + str(p.get("lastError") or "")
    fed_video = c["fedVideoPackets"] or 0
    frames = c["frameReady"] or 0
    # The zero-frame grace starts at the first Feed, not at process start: the
    # player's escape/EOS windows are measured from feeding, and it must outlast
    # the full escape + EOS window even if --zero-frame-after-ms is set lower.
    grace_start = first_feed_ms if first_feed_ms is not None else first_seen_ms
    grace_ms = max(args.zero_frame_after_ms, MIN_ZERO_FRAME_GRACE_MS)
    if (frames == 0 and fed_video >= args.zero_frame_packets
            and now_ms - grace_start > grace_ms):
        return "zero-frame-timeout", "fedVideoPackets=%d frameReady=0 after %dms since first Feed" % (
            fed_video, grace_ms)

    # A canonical typed failure text is an error even when the flat counter is
    # absent: a v1 app may publish only the pipeline group.
    errors = c["errors"] or 0
    if pipeline.get("firstError"):
        errors = max(errors, 1)

    unloads = c["unloads"] or 0
    unload_done = c["unloadCompleted"] or 0
    unload_pending = unloads > unload_done
    failed_stage, successful_stage = terminal_flags(session, log)
    # EOS evidence is kept per generation *and* request id: unload keeps a
    # settled fact alive, but the completion of request 1 must not satisfy a
    # later pending request 2 in the same generation. An explicit unsettled
    # report is respected over saved evidence.
    eos_state, _, _ = eos_completion(session, c)
    eos_settled = eos_state is True
    # Saved evidence is keyed by an exact generation and matched to an exact
    # request id: a fractional or boolean identity must not alias one.
    generation = exact_int(session.get("generation"))
    if eos_state is not False and eos_settled_generations and generation is not _INVALID:
        stored = eos_settled_generations.get(generation)
        requested = exact_int(session.get("eosRequested"))
        # A legacy boolean has no request id, so it counts only when the app
        # publishes none either; a numbered completion must match the current
        # request exactly.
        if (stored is not None and requested is not _INVALID
                and (requested is None or (stored is not True and stored == requested))):
            eos_settled = True
    terminal = (failed_stage or successful_stage or eos_settled
                or unloads > 0 or unload_done > 0
                or any(m in log for m in TERMINAL_LOG_MARKERS))
    identity_ok = (snap["run"]["idSource"] == "app"
                   and (expected_run_id is None or snap["run"]["id"] == expected_run_id)
                   and not run_id_changed)
    if terminal:
        if failed_stage:
            return "rejected-criteria", "app reported spike-failed"
        # EOS can settle before unload is dispatched, and unload clears the
        # live EOS flag. Wait for the terminal stage, but never past the
        # deadline: a pending unload is not an indefinite extension. Two
        # unload requests with one completion is still pending -- a completed
        # count of one does not prove the last request finished -- and the
        # terminal stage must be authoritative, not inferred from the unload.
        complete = successful_stage and unload_done > 0 and not unload_pending
        if frames <= 0 and (complete or unload_done > 0):
            return "rejected-criteria", "terminal with frameReady=0 (no frame progression)"
        if not complete:
            if elapsed > args.deadline_ms:
                if unload_pending:
                    return "timeout", "unload pending past deadline (unloads=%d completed=%d)" % (
                        unloads, unload_done)
                return "timeout", "terminal evidence without successful stage and unload in %dms" % (
                    args.deadline_ms)
            return None, None
        if args.expect_eos and not eos_settled:
            return "rejected-criteria", (
                "terminal without a matching-generation eos completion "
                "(generation=%r requested=%r completed=%r)" % (
                    session.get("generation"), session.get("eosRequested"),
                    session.get("eosCompleted")))
        if args.expect_min_frames and frames < args.expect_min_frames:
            return "rejected-criteria", "frameReady=%d < %d" % (frames, args.expect_min_frames)
        if args.expect_video_packets and fed_video < args.expect_video_packets:
            return "rejected-criteria", "fedVideoPackets=%d < %d" % (fed_video,
                                                                     args.expect_video_packets)
        if errors > args.max_errors:
            detail = "errors=%d > %d" % (errors, args.max_errors)
            if pipeline.get("firstError"):
                detail += " firstError=" + str(pipeline.get("firstError"))
            return "rejected-criteria", detail
        if not identity_ok:
            return "run-id-unavailable", "app /state has no matching run.id"
        return "ok", "terminal reached"
    if elapsed > args.deadline_ms:
        if fed_video and frames == 0:
            return "zero-frame-timeout", "no frame in %dms" % args.deadline_ms
        if not identity_ok:
            return "run-id-unavailable", "app /state has no matching run.id"
        return "timeout", "no terminal state in %dms" % args.deadline_ms
    return None, None


def post_terminal_downgrade(frozen, later, raw_present, run_meta, run_id_changed=None,
                            artifact_identity_mismatch=None, log=()):
    """Why an ok terminal state must be downgraded after further observation.

    Frozen statistics are never updated. Endpoint loss, identity change or
    disappearance, artifact identity loss and a typed stage/outcome failure
    are failures, not a preserved ok.
    """
    if not raw_present or later is None:
        return "state endpoint stopped answering during settling"
    if run_id_changed:
        return "run identity changed during settling: " + run_id_changed
    fresh_run_id = later["run"]["id"]
    if fresh_run_id != run_meta["id"]:
        return "run identity unavailable during settling: %r" % (fresh_run_id,)
    if artifact_identity_mismatch:
        return artifact_identity_mismatch
    later_stage = str(later["session"].get("stage") or "").strip().lower()
    later_outcome = str(later["session"].get("outcome") or "").strip().lower()
    if (later_stage in FAILED_STAGES or later_outcome in FAILED_OUTCOMES
            or any("spike-failed" in str(line) for line in log)):
        return ("typed stage/outcome failed after terminal state: stage=%r outcome=%r"
                % (later_stage, later_outcome))
    frozen_c, later_c = frozen["counters"], later["counters"]
    frozen_p, later_p = frozen["pipeline"], later["pipeline"]
    if ((later_c["feedErrors"] or 0) > (frozen_c["feedErrors"] or 0)
            or (later_c["errors"] or 0) > (frozen_c["errors"] or 0)
            or (later_p["feedErrors"] or 0) > (frozen_p["feedErrors"] or 0)
            or (later_p["errors"] or 0) > (frozen_p["errors"] or 0)
            or (later_p["firstError"]
                and later_p["firstError"] != frozen_p["firstError"])
            or (later_c["unloads"] or 0) != (frozen_c["unloads"] or 0)):
        return "failure observed after terminal state"
    return None


# --------------------------------------------------------------------- HTTP


def fetch_state(url, token, timeout=6.0):
    req = urllib.request.Request(url, headers={"Authorization": "Bearer " + token} if token else {})
    with urllib.request.urlopen(req, timeout=timeout) as r:
        return json.loads(r.read().decode("utf-8", "replace"))


# --------------------------------------------------------------------- lease


class Lease:
    """Exclusive device-run lease: one runner at a time per lease file."""

    def __init__(self, path):
        self.path = path
        self.fd = None

    def acquire(self):
        os.makedirs(os.path.dirname(self.path) or ".", exist_ok=True)
        self.fd = os.open(self.path, os.O_RDWR | os.O_CREAT, 0o644)
        try:
            fcntl.flock(self.fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError:
            os.close(self.fd)
            self.fd = None
            return False
        os.ftruncate(self.fd, 0)
        os.write(self.fd, ("pid=%d started=%s\n" % (os.getpid(), time.ctime())).encode())
        return True

    def release(self):
        if self.fd is not None:
            fcntl.flock(self.fd, fcntl.LOCK_UN)
            os.close(self.fd)
            self.fd = None


# ---------------------------------------------------------------- self-test


def _selftest_args(**over):
    base = dict(fixture="f.mkv", binary="b.ipk", expect_codec="",
                allow_feed_errors=False, zero_frame_packets=30,
                zero_frame_after_ms=2000, deadline_ms=5000, expect_unload=True,
                expect_eos=True, expect_min_frames=10, expect_video_packets=0,
                max_errors=0)
    base.update(over)
    return argparse.Namespace(**base)


def self_test():
    """Host-only proof that outcomes are distinct and normalization is honest."""
    a = _selftest_args()

    def raw(**player):
        return {"route": "spike", "player": player, "log": []}

    def typed(**groups):
        player = {"schemaVersion": 1}
        player.update(groups)
        return {"route": "spike", "player": player, "log": []}

    def snap(r):
        return normalize_state(r, {"id": "run-1"}, 1, 100.0)

    t = 10000.0

    def call(state, case_args=a, now=6000.0, fixture=True, binary=True,
             http_fails=0, rid_changed=None, artifact=None, eos_seen=False,
             eos_generations=None, first_feed=None, expected="run-1"):
        if eos_generations is None:
            eos_generations = {None: True} if eos_seen else {}
        return classify(snap(state), state, case_args, t, t + now, True,
                        http_fails, fixture, binary, rid_changed,
                        expected_run_id=expected, artifact_mismatch=artifact,
                        eos_settled_generations=eos_generations,
                        first_feed_ms=first_feed)

    # A complete terminal run: frames progressed, explicit successful stage,
    # unload completed and the app's own run.id matches the generated id.
    good = typed(run={"id": "run-1"}, session={"stage": "done", "playAccepted": True},
                 clock={"presentationPtsNs": 0},
                 video={"lastFedPtsNs": 9, "maxFedEndNs": 10},
                 audio={"lastFedPtsNs": 9, "maxFedEndNs": 10})
    good["player"].update(frameReady=12, unloads=1, unloadCompleted=1, eosSettled=True,
                         fedVideoPackets=20, errors=0)
    cases = [
        ("ok", good, {}),
        ("codec-mismatch", {"route": "spike", "player": {"schemaVersion": 1, "frameReady": 1,
                                                   "video": {"sourceCodec": "AV1"}},
                             "log": []}, {"case_args": _selftest_args(expect_codec="H265")}),
        ("missing-file", good, {"fixture": False}),
        ("zero-frame-timeout", raw(frameReady=0, fedVideoPackets=40), {}),
        ("rejected-feed", raw(frameReady=0, feedErrors=2), {}),
        ("timeout", typed(run={"id": "run-1"}, frameReady=0, fedVideoPackets=0), {}),
        ("crash", raw(frameReady=1), {"http_fails": 3}),
        ("run-id-changed", good, {"rid_changed": "expected run-1 got run-9"}),
        # A terminal state with no frame progression is never ok.
        ("rejected-criteria", raw(frameReady=0, unloads=1, unloadCompleted=1, eosSettled=True), {}),
        # EOS settles before unload is dispatched: wait for the terminal stage
        # instead of rejecting early; at the deadline it is a timeout.
        ("timeout", raw(frameReady=12, unloads=0, unloadCompleted=0, eosSettled=True), {}),
    ]
    seen = {}
    failures = []
    for want, state, over in cases:
        got, detail = call(state, **over)
        seen[want] = got
        if got != want:
            failures.append("%s -> %s (%s)" % (want, got, detail))

    # No app run.id: distinct identity outcome; the host id is never identity.
    host = raw(frameReady=12, unloads=1, unloadCompleted=1, eosSettled=True,
               fedVideoPackets=20, errors=0)
    host["log"] = ["spike: done"]
    if call(host, now=1000.0)[0] != "run-id-unavailable":
        failures.append("host-only run id must not satisfy identity")
    if call(good, now=1000.0, expected="run-2")[0] != "run-id-unavailable":
        failures.append("run.id mismatch must not satisfy identity")
    hardcoded = typed(run={"id": "silo-spike"}, session={"stage": "done", "unloadCompleted": 1})
    hardcoded["player"].update(frameReady=12, unloads=1, unloadCompleted=1,
                               fedVideoPackets=20, eosSettled=True)
    if call(hardcoded, now=1000.0)[0] != "run-id-unavailable":
        failures.append("a hardcoded run id must not satisfy identity")

    # NEW-2: a pending unload is waited for, but still hits its deadline.
    pending = raw(frameReady=12, unloads=1, unloadCompleted=0, eosSettled=True)
    if call(pending, now=1000.0)[0] is not None:
        failures.append("pending unload must wait before the deadline")
    if call(pending, now=6000.0)[0] != "timeout":
        failures.append("pending unload past deadline must time out")

    # #5: two unload requests with one completion is still pending; the count
    # of completed unloads alone must not earn ok.
    two_unloads = typed(run={"id": "run-1"}, session={"stage": "done", "unloadCompleted": 1},
                        clock={"presentationPtsNs": 0})
    two_unloads["player"].update(frameReady=12, unloads=2, unloadCompleted=1,
                                 fedVideoPackets=20, eosSettled=True)
    if call(two_unloads, now=1000.0)[0] is not None:
        failures.append("a pending second unload must wait")
    if call(two_unloads, now=6000.0)[0] != "timeout":
        failures.append("two unloads/one completion must not be ok")
    two_done = typed(run={"id": "run-1"}, session={"stage": "done", "unloadCompleted": 2},
                     clock={"presentationPtsNs": 0})
    two_done["player"].update(frameReady=12, unloads=2, unloadCompleted=2,
                              fedVideoPackets=20, eosSettled=True)
    if call(two_done, now=1000.0)[0] != "ok":
        failures.append("both unloads completed must be ok")
    # The typed stage is authoritative: a log marker cannot promote it.
    stale_log = typed(run={"id": "run-1"}, session={"stage": "feeding", "unloadCompleted": 1})
    stale_log["log"] = ["spike: done"]
    stale_log["player"].update(frameReady=12, unloads=1, unloadCompleted=1,
                               fedVideoPackets=20, eosSettled=True)
    if call(stale_log, now=1000.0)[0] is not None:
        failures.append("a non-terminal typed stage must keep waiting")
    if call(stale_log, now=6000.0)[0] != "timeout":
        failures.append("a log marker must not overrule a non-terminal typed stage")

    # #5: a typed stage is authoritative over the outcome beside it: a
    # "done" outcome cannot promote stage "feeding" to success.
    feeding_done = typed(run={"id": "run-1"},
                         session={"stage": "feeding", "outcome": "done",
                                  "unloadCompleted": 1},
                         clock={"presentationPtsNs": 0})
    feeding_done["player"].update(frameReady=12, unloads=1, unloadCompleted=1,
                                  fedVideoPackets=20, eosSettled=True)
    if call(feeding_done, now=1000.0)[0] is not None:
        failures.append("stage feeding with outcome done must keep waiting")
    if call(feeding_done, now=6000.0)[0] != "timeout":
        failures.append("stage feeding with outcome done must not be ok")

    # NEW-1: settled EOS evidence survives the unload that clears the live
    # flag, and the terminal stage is waited for.
    late = typed(run={"id": "run-1"}, session={"stage": "done", "unloadCompleted": 1},
                 clock={"presentationPtsNs": 0})
    late["player"].update(frameReady=12, unloads=1, unloadCompleted=1,
                          fedVideoPackets=20, errors=0)
    if call(late, now=1000.0, eos_seen=True)[0] != "ok":
        failures.append("settled EOS before unload must satisfy --expect-eos")
    if call(late, now=1000.0, eos_seen=False)[0] != "rejected-criteria":
        failures.append("missing EOS evidence must still reject --expect-eos")
    no_stage = typed(run={"id": "run-1"}, session={"unloadCompleted": 1})
    no_stage["player"].update(frameReady=12, unloads=1, unloadCompleted=1,
                              fedVideoPackets=20, errors=0, eosSettled=True)
    if call(no_stage)[0] != "timeout":
        failures.append("unload without terminal stage must not be ok")
    no_unload = typed(run={"id": "run-1"}, session={"stage": "done"})
    no_unload["player"].update(frameReady=12, unloads=1, unloadCompleted=0,
                               fedVideoPackets=20, errors=0, eosSettled=True)
    if call(no_unload)[0] != "timeout":
        failures.append("terminal stage without unload must not be ok")

    # NEW-IMP-1: the zero-frame grace starts at the first Feed (not startup)
    # and covers the player's full escape + EOS window.
    window_args = _selftest_args(zero_frame_after_ms=20000.0, deadline_ms=60000)
    no_frames = raw(frameReady=0, fedVideoPackets=40)
    if call(no_frames, case_args=window_args, now=15000.0, first_feed=t)[0] is not None:
        failures.append("zero-frame must wait through the escape window")
    if call(no_frames, case_args=window_args, now=21000.0, first_feed=t)[0] != "zero-frame-timeout":
        failures.append("zero-frame after the escape window must reject")
    if call(no_frames, case_args=window_args, now=25000.0, first_feed=t + 10000)[0] is not None:
        failures.append("zero-frame grace must start at the first Feed, not startup")
    if call(no_frames, case_args=window_args, now=31000.0, first_feed=t + 10000)[0] != "zero-frame-timeout":
        failures.append("zero-frame grace from the first Feed must still reject")
    short_args = _selftest_args(zero_frame_after_ms=1000.0, deadline_ms=60000)
    if call(no_frames, case_args=short_args, now=10000.0, first_feed=t)[0] is not None:
        failures.append("a short override must still cover the escape + EOS window")

    # NEW-IMP-2 / #8: typed pipeline failures count even with no flat counter.
    typed_err = typed(run={"id": "run-1"}, session={"stage": "done", "unloadCompleted": 1},
                      pipeline={"firstError": "feed failed"})
    typed_err["player"].update(frameReady=12, unloads=1, unloadCompleted=1,
                               fedVideoPackets=20, eosSettled=True)
    got, detail = call(typed_err, now=1000.0)
    if got != "rejected-criteria" or "firstError" not in str(detail):
        failures.append("typed pipeline firstError -> %s (%s)" % (got, detail))
    typed_count = typed(run={"id": "run-1"}, session={"stage": "done", "unloadCompleted": 1},
                        pipeline={"errors": 2})
    typed_count["player"].update(frameReady=12, unloads=1, unloadCompleted=1,
                                 fedVideoPackets=20, eosSettled=True)
    if call(typed_count, now=1000.0)[0] != "rejected-criteria":
        failures.append("typed pipeline errors must reject")

    # NEW-IMP-2: a typed stage/outcome failure after ok downgrades it during
    # settling, not only during classification.
    frozen = snap(good)

    def settling(stage=None, outcome=None, run_id="run-1"):
        state = typed(run={"id": run_id}, session={"stage": stage, "outcome": outcome})
        state["player"].update(frameReady=12, unloads=1, unloadCompleted=1,
                               fedVideoPackets=20)
        return snap(state)

    if post_terminal_downgrade(frozen, settling("failed", "failed"), True, {"id": "run-1"}) is None:
        failures.append("typed stage/outcome failure during settling must downgrade ok")
    if post_terminal_downgrade(frozen, settling("done", "done"), True, {"id": "run-1"}) is not None:
        failures.append("a healthy terminal state during settling must preserve ok")
    if post_terminal_downgrade(frozen, settling("done", run_id=None), True, {"id": "run-1"}) is None:
        failures.append("run identity disappearing during settling must downgrade ok")

    # #4: lead is only the accepted end minus presentation; an unavailable end
    # stays null instead of substituting the last accepted PTS.
    n = snap(typed(clock={"presentationPtsNs": 5000000000},
                   audio={"lastFedPtsNs": 4000000000},
                   video={"lastFedPtsNs": 4500000000}))
    if n["audio"]["presentedPtsNs"] is not None:
        failures.append("audio.presentedPtsNs must stay null")
    if n["audio"]["acceptedLeadMs"] is not None or n["video"]["acceptedLeadMs"] is not None:
        failures.append("lead without maxFedEndNs must stay null")
    if n["audio"]["maxAcceptedEndNs"] is not None:
        failures.append("maxAcceptedEndNs must be null when unavailable")
    n_end = snap(typed(clock={"presentationPtsNs": 5000000000},
                       audio={"lastFedPtsNs": 4000000000, "maxFedEndNs": 4100000000},
                       video={"maxFedEndNs": 4800000000}))
    if n_end["audio"]["acceptedLeadMs"] != -900.0 or n_end["video"]["acceptedLeadMs"] != -200.0:
        failures.append("maxFedEndNs must be the only lead anchor: %r %r" %
                        (n_end["audio"]["acceptedLeadMs"], n_end["video"]["acceptedLeadMs"]))
    # B units: a fractional minimum lead is preserved; -0.8 ms is starvation,
    # not zero.
    frac = snap(typed(video={"minLeadMs": -0.8}, audio={"minLeadMs": -0.2}))
    if frac["video"]["minLeadMs"] != -0.8 or frac["audio"]["minLeadMs"] != -0.2:
        failures.append("fractional minLeadMs must be preserved: %r %r" %
                        (frac["video"]["minLeadMs"], frac["audio"]["minLeadMs"]))

    # #6: collision-resistant ids and both device hashes required.
    ids = [generate_run_id("20261212-120000") for _ in range(200)]
    if len(set(ids)) != len(ids) or not all(i.startswith("run-20261212-120000-") for i in ids):
        failures.append("run ids must be unique within one second")
    meta = {"binarySha256": "b" * 64, "fixtureSha256": "f" * 64}
    both = snap(typed(run={"binarySha256": "b" * 64, "fixtureSha256": "f" * 64}))
    one = snap(typed(run={"binarySha256": "b" * 64}))
    wrong = snap(typed(run={"binarySha256": "b" * 64, "fixtureSha256": "x" * 64}))
    legacy = snap(raw())
    if artifact_identity(both, meta) is not None:
        failures.append("both matching hashes must verify")
    if artifact_identity(one, meta) is not None:
        failures.append("an unpublished hash must not fail an early snapshot")
    if artifact_identity(one, meta, require_all=True) is None:
        failures.append("one matching hash is not both")
    if artifact_identity(wrong, meta) is None:
        failures.append("a wrong device hash must fail")
    if artifact_identity(legacy, meta) is not None:
        failures.append("legacy app with no published identity must not invent one")
    if artifact_identity(both, {}) is None:
        failures.append("a device hash with no staged artifact must fail")
    if artifact_identity(both, {"binarySha256": "b" * 64}) is None:
        failures.append("a missing staged fixture hash must fail")
    if artifact_identity(snap(typed(run={"binarySha256": "b" * 64})), meta, require_all=True) is None:
        failures.append("a null device hash must fail the ok decision")
    if artifact_identity(both, {}, require_all=True) is None:
        failures.append("missing host artifacts must fail the ok decision")
    bad_hash = snap(typed(run={"binarySha256": "not-a-hash", "fixtureSha256": "f" * 64}))
    if artifact_identity(bad_hash, meta) is None:
        failures.append("a non-sha256 device identity must fail")
    # The staged identity the app publishes is the descriptor it actually
    # read: a stale or invented one fails even when the opened file's hash is
    # right, and the ok decision requires it at all.
    fresh = snap(typed(run={"binarySha256": "b" * 64, "fixtureSha256": "f" * 64,
                            "binarySha256Staged": "b" * 64,
                            "fixtureSha256Staged": "f" * 64}))
    if artifact_identity(fresh, meta, require_all=True) is not None:
        failures.append("a matching staged identity must verify")
    stale = snap(typed(run={"binarySha256": "b" * 64, "fixtureSha256": "f" * 64,
                            "binarySha256Staged": "c" * 64,
                            "fixtureSha256Staged": "f" * 64}))
    if artifact_identity(stale, meta) is None:
        failures.append("a stale staged descriptor must fail despite a matching device hash")
    if artifact_identity(both, meta, require_all=True) is None:
        failures.append("the ok decision must require the app's staged identity")
    invented = snap(typed(run={"binarySha256Staged": "b" * 64}))
    if artifact_identity(invented, {}) is None:
        failures.append("a staged identity with no host artifact must fail")

    # #8: binary identity is the ELF the TV runs, never the IPK container, and
    # the staged fixture hash is what the stage command declares it staged.
    def ar_bytes(members):
        out = [AR_MAGIC]
        for name, blob in members:
            out.append(("%-16s%-12s%-6s%-6s%-8s%-10s`\n" %
                        (name, 0, 0, 0, "100644", len(blob))).encode("ascii"))
            out.append(blob)
            if len(blob) % 2:
                out.append(b"\n")
        return b"".join(out)

    elf = ELF_MAGIC + b"silo-payload" * 8
    payload = io.BytesIO()
    with tarfile.open(fileobj=payload, mode="w:gz") as tar:
        for name, blob in (("usr/palm/applications/dev.test/appinfo.json",
                            json.dumps({"id": "dev.test", "main": "silo"}).encode()),
                           ("usr/palm/applications/dev.test/silo", elf)):
            info = tarfile.TarInfo(name)
            info.size = len(blob)
            tar.addfile(info, io.BytesIO(blob))
    ipk = ar_bytes((("debian-binary", b"2.0\n"), ("data.tar.gz", payload.getvalue())))
    want_elf = hashlib.sha256(elf).hexdigest()
    with tempfile.TemporaryDirectory() as tmp:
        ipk_path = os.path.join(tmp, "app.ipk")
        elf_path = os.path.join(tmp, "silo")
        with open(ipk_path, "wb") as f:
            f.write(ipk)
        with open(elf_path, "wb") as f:
            f.write(elf)
        if binary_artifact_sha256(ipk_path) != want_elf:
            failures.append("an IPK must hash to its packaged ELF")
        if binary_artifact_sha256(ipk_path, elf_path) != want_elf:
            failures.append("--binary-elf must hash the staged ELF")
        if binary_artifact_sha256(elf_path) != want_elf:
            failures.append("a bare ELF must hash as-is")
        if binary_artifact_sha256(ipk_path) == sha256_file(ipk_path):
            failures.append("the IPK container hash must never be used")
        not_elf = os.path.join(tmp, "text")
        with open(not_elf, "w") as f:
            f.write("not an artifact")
        try:
            binary_artifact_sha256(not_elf)
            failures.append("a non-ELF, non-IPK binary must be rejected")
        except ValueError:
            pass
        staged_path = os.path.join(tmp, "staged.json")
        if read_staged_identity(staged_path) != {}:
            failures.append("an absent stage manifest is no declaration")
        write_json(staged_path, {"fixtureSha256": "F" * 64, "binarySha256": None})
        if read_staged_identity(staged_path) != {"fixtureSha256": "f" * 64}:
            failures.append("a declared staged hash must normalize to lowercase")
        write_json(staged_path, {"fixtureSha256": "nope"})
        try:
            read_staged_identity(staged_path)
            failures.append("a malformed staged hash must be rejected")
        except ValueError:
            pass
        # NEW BLOCKER: a stage manifest declaration never replaces an
        # explicitly pinned artifact; it may only fill an unpinned hash.
        pinned = {"binarySha256": "b" * 64, "fixtureSha256": "f" * 64}
        if merge_staged_identity(pinned, {}) != pinned:
            failures.append("no stage declaration must preserve the pinned identity")
        if merge_staged_identity(pinned, {"binarySha256": "b" * 64}) != pinned:
            failures.append("a matching stage declaration must preserve the pinned identity")
        for conflicting in ({"binarySha256": "c" * 64},
                            {"fixtureSha256": "e" * 64},
                            {"binarySha256": "c" * 64, "fixtureSha256": "e" * 64}):
            try:
                merge_staged_identity(pinned, conflicting)
                failures.append("a conflicting stage declaration must be rejected: %r" % conflicting)
            except ValueError:
                pass
        filled = merge_staged_identity({"binarySha256": None, "fixtureSha256": None},
                                       {"fixtureSha256": "a" * 64})
        if filled != {"binarySha256": None, "fixtureSha256": "a" * 64}:
            failures.append("an unpinned hash may be filled by the stage manifest: %r" % filled)
        # The app-facing identity document carries the exact run identity
        # under the ONE canonical field name. player::parseRunIdentity
        # (src/player/load_payload.cpp) reads "runId"; the runner once wrote
        # "id", so the app saw a null run id. The C++ regression belongs to
        # the helper owner; this pins the exact document it must parse.
        doc = identity_document({"id": "run-1", "binarySha256": "b" * 64,
                                 "fixtureSha256": None, "idSource": "app"})
        if doc != {"runId": "run-1", "binarySha256": "b" * 64, "fixtureSha256": None}:
            failures.append("identity document must carry exactly the run identity: %r" % doc)
        if "id" in doc:
            failures.append("identity document must not publish a second run id field: %r" % doc)
        if set(json.loads(json.dumps(doc))) != {"runId", "binarySha256", "fixtureSha256"}:
            failures.append("identity document keys must be exactly the app's contract: %r" % doc)
        # The launch env file is the transportable form of the run identity.
        env_path = os.path.join(tmp, "launch-env.sh")
        write_launch_env(env_path, {"SILO_RUN_ID": "run-1", "SILO_FIXTURE_SHA256": "a b"})
        with open(env_path) as f:
            content = f.read()
        if ("export SILO_RUN_ID=run-1\n" not in content
                or "export SILO_FIXTURE_SHA256='a b'\n" not in content):
            failures.append("launch env must export a quoted identity: %r" % content)

    # NEW BLOCKER at the run_locked seam: a stage manifest that contradicts
    # both explicitly pinned artifacts must not produce a run, and the pinned
    # identity must survive in the evidence. A matching declaration keeps it
    # in the app-facing spike.identity.json and launch environment.
    with tempfile.TemporaryDirectory() as tmp:
        elf_path = os.path.join(tmp, "silo")
        fixture_path = os.path.join(tmp, "fixture.mkv")
        with open(elf_path, "wb") as f:
            f.write(ELF_MAGIC + b"runner-identity")
        with open(fixture_path, "wb") as f:
            f.write(b"fixture-identity")
        pinned_bin = sha256_file(elf_path)
        pinned_fix = sha256_file(fixture_path)
        declared_path = os.path.join(tmp, "declared.json")
        final_identity = {"runId": "run-1", "binarySha256": pinned_bin,
                          "fixtureSha256": pinned_fix}
        matching_path = os.path.join(tmp, "matching.identity.json")
        stale_path = os.path.join(tmp, "stale.identity.json")
        with open(matching_path, "w") as f:
            json.dump(final_identity, f)
        with open(stale_path, "w") as f:
            json.dump(dict(final_identity, binarySha256="0" * 64), f)
        install_match = "cp %s \"$SILO_IDENTITY_READBACK\"" % shlex.quote(matching_path)
        install_stale = "cp %s \"$SILO_IDENTITY_READBACK\"" % shlex.quote(stale_path)

        def mocked_run(declared, launch="", install=install_match):
            with open(declared_path, "w") as f:
                json.dump(declared, f)
            out = tempfile.mkdtemp(dir=tmp)
            args = argparse.Namespace(
                out=out, run_id="run-1", allow_host_run_id=False,
                binary=elf_path, binary_elf="", fixture=fixture_path,
                staged_fixture="", pre_cmd="", cleanup_cmd="", flag=[],
                stage_cmd="cp %s \"$SILO_STAGE_MANIFEST\"" % shlex.quote(declared_path),
                install_cmd=install, launch_cmd=launch,
                state_url="http://127.0.0.1:1/state")
            return run_locked(args, "tok", {}), out

        code, out = mocked_run({"binarySha256": "c" * 64, "fixtureSha256": "e" * 64})
        with open(os.path.join(out, "final.json")) as f:
            final = json.load(f)
        with open(os.path.join(out, "manifest.json")) as f:
            manifest = json.load(f)
        with open(os.path.join(out, "spike.identity.json")) as f:
            staged_identity = json.load(f)
        if code == 0 or final["outcome"] != "artifact-error":
            failures.append("a conflicting stage manifest must not run: %r %r"
                            % (code, final.get("outcome")))
        if manifest["binarySha256"] != pinned_bin or manifest["fixtureSha256"] != pinned_fix:
            failures.append("a conflicting stage manifest must preserve the pinned identity")
        if staged_identity != {"runId": "run-1", "binarySha256": pinned_bin,
                               "fixtureSha256": pinned_fix}:
            failures.append("the app identity must stay pinned on conflict: %r" % staged_identity)

        code, out = mocked_run({"binarySha256": pinned_bin, "fixtureSha256": pinned_fix},
                               launch="exit 7")
        with open(os.path.join(out, "final.json")) as f:
            final = json.load(f)
        with open(os.path.join(out, "spike.identity.json")) as f:
            staged_identity = json.load(f)
        with open(os.path.join(out, "manifest.json")) as f:
            manifest = json.load(f)
        with open(os.path.join(out, "launch-env.sh")) as f:
            launch_env = f.read()
        if code == 0 or final["outcome"] != "launch-failed":
            failures.append("a matching stage manifest must reach launch: %r %r"
                            % (code, final.get("outcome")))
        if staged_identity != {"runId": "run-1", "binarySha256": pinned_bin,
                               "fixtureSha256": pinned_fix}:
            failures.append("the app identity must carry the exact staged identity: %r"
                            % staged_identity)
        if manifest.get("identityChangedAfterStage") is not False:
            failures.append("a matching stage manifest must not mark the identity stale: %r"
                            % manifest)
        if ("export SILO_STAGE_IDENTITY=" not in launch_env
                or "export SILO_BINARY_SHA256=" + pinned_bin not in launch_env
                or "export SILO_FIXTURE_SHA256=" + pinned_fix not in launch_env):
            failures.append("launch env must transport the identity file and hashes: %r"
                            % launch_env)
        # The final document travels inline too: a TV-side install command
        # cannot read the host path.
        inline = [line for line in launch_env.splitlines()
                  if line.startswith("export SILO_STAGE_IDENTITY_JSON=")]
        if len(inline) != 1:
            failures.append("launch env must transport the final identity inline: %r"
                            % launch_env)
        else:
            parts = shlex.split(inline[0])
            if (len(parts) != 2 or not parts[1].startswith("SILO_STAGE_IDENTITY_JSON=")
                    or json.loads(parts[1].split("=", 1)[1]) != final_identity):
                failures.append("launch env identity JSON must be the final identity: %r"
                                % inline[0])

        # Final descriptor: the prelaunch proof is the DEVICE-side readback the
        # install command writes, not a reread of the host file. A stale
        # readback must abort before Luna dispatch.
        marker = os.path.join(tmp, "launched")
        dispatch = "touch %s" % shlex.quote(marker)
        code, out = mocked_run({"binarySha256": pinned_bin, "fixtureSha256": pinned_fix},
                               launch=dispatch, install=install_stale)
        with open(os.path.join(out, "final.json")) as f:
            final = json.load(f)
        if code == 0 or final["outcome"] != "identity-error":
            failures.append("a stale device descriptor must abort before launch: %r %r"
                            % (code, final.get("outcome")))
        if os.path.exists(marker):
            failures.append("a stale device descriptor must not dispatch Luna")

        # A launch with no device-side install cannot verify what the app reads.
        code, out = mocked_run({"binarySha256": pinned_bin, "fixtureSha256": pinned_fix},
                               launch=dispatch, install="")
        with open(os.path.join(out, "final.json")) as f:
            final = json.load(f)
        if code == 0 or final["outcome"] != "identity-error":
            failures.append("launch without a device install must not run: %r %r"
                            % (code, final.get("outcome")))
        if os.path.exists(marker):
            failures.append("launch without a device install must not dispatch Luna")

        # No readback at all is not verification either.
        code, out = mocked_run({"binarySha256": pinned_bin, "fixtureSha256": pinned_fix},
                               launch=dispatch, install="true")
        with open(os.path.join(out, "final.json")) as f:
            final = json.load(f)
        if code == 0 or final["outcome"] != "identity-error":
            failures.append("a missing device readback must abort before launch: %r %r"
                            % (code, final.get("outcome")))
        if os.path.exists(marker):
            failures.append("a missing device readback must not dispatch Luna")

    # NEW-BLOCKER: --expect-eos requires a completion matching the current
    # generation; completed=1/requested=2 across generations must fail.
    eos_args = _selftest_args(expect_eos=True)

    def eos_case(generation, requested, completed, generations=None,
                 flat_settled=True, pending=None, settled_generation=None,
                 settled_request=None, pending_generation=None,
                 explicit_null=()):
        session = {"generation": generation, "stage": "done"}
        if requested is not None:
            session["eosRequested"] = requested
        if completed is not None:
            session["eosCompleted"] = completed
        if pending is not None:
            session.update(eosPending=pending, eosPendingGeneration=generation)
        if pending_generation is not None:
            session["eosPendingGeneration"] = pending_generation
        if settled_generation is not None:
            session["eosSettledGeneration"] = settled_generation
        if settled_request is not None:
            session["eosSettledRequest"] = settled_request
        for key in explicit_null:
            session[key] = None
        state = typed(run={"id": "run-1"}, session=session,
                      clock={"presentationPtsNs": 0})
        # An explicit flat flag is authoritative: True does not overrule the
        # typed request/completion counters, False vetoes even saved evidence.
        state["player"].update(frameReady=12, unloads=1, unloadCompleted=1,
                               fedVideoPackets=20, eosSettled=flat_settled)
        return call(state, case_args=eos_args, now=1000.0,
                    eos_generations=generations or {})

    if eos_case(2, 2, 1, {1: True})[0] != "rejected-criteria":
        failures.append("completed=1/requested=2 across generations must not satisfy --expect-eos")
    if eos_case(2, 2, 2)[0] != "ok":
        failures.append("a matching current-generation completion must satisfy --expect-eos")
    if eos_case(1, 1, 1)[0] != "ok":
        failures.append("a settled request must satisfy --expect-eos")
    # Previous EOS blocker: request 1 settling in the same generation must not
    # satisfy the still-pending request 2 (evidence is keyed by request id).
    if eos_case(1, 2, 1, {1: 1})[0] != "rejected-criteria":
        failures.append("settled request 1 must not satisfy pending request 2")
    if eos_case(1, 2, 2, {1: 1})[0] != "ok":
        failures.append("saved request 1 evidence must not block a real request 2 completion")
    if eos_case(1, 2, 2, {1: 2}, flat_settled=False)[0] != "rejected-criteria":
        failures.append("explicit unsettled must not be overridden by saved evidence")
    # Previous EOS blocker: cumulative counters from generation 1 must not look
    # settled in generation 2 -- the exact settled generation decides.
    if eos_case(2, 1, 1, {1: 1}, settled_generation=1, settled_request=1)[0] != "rejected-criteria":
        failures.append("generation 2 must not inherit generation 1's settled counters")
    if eos_case(2, 2, 2, settled_generation=2, settled_request=2)[0] != "ok":
        failures.append("a request settled in the current generation must satisfy --expect-eos")
    if eos_case(2, 2, 2, settled_generation=2, settled_request=1)[0] != "rejected-criteria":
        failures.append("a settled request must match the current request")
    # Previous EOS blocker: exact ids, generation and consistent counters.
    # A settled id beyond what was requested or completed is inconsistent.
    if eos_case(2, 2, 2, settled_generation=2, settled_request=3)[0] != "rejected-criteria":
        failures.append("requested=2/settled=3 must not satisfy --expect-eos")
    if eos_case(2, 2, 1, settled_generation=2, settled_request=2)[0] != "rejected-criteria":
        failures.append("completed=1/settled=2 must not satisfy --expect-eos")
    if eos_case(2, 2, 2, settled_request=2)[0] != "rejected-criteria":
        failures.append("a settled request without a settled generation must not satisfy --expect-eos")
    if eos_case(2, 2, 2, settled_generation=1, settled_request=2)[0] != "rejected-criteria":
        failures.append("a settled generation mismatch must not satisfy --expect-eos")
    if eos_case(2, 2, 3)[0] != "rejected-criteria":
        failures.append("completed>requested must not satisfy --expect-eos")
    # An explicitly pending request is never settled, even beside a stale flag
    # or a matching completion count.
    if eos_case(2, 2, 1, {2: 1}, pending=2)[0] != "rejected-criteria":
        failures.append("an explicitly pending request must not satisfy --expect-eos")
    if eos_case(2, 2, 2, pending=2, settled_generation=2, settled_request=2)[0] != "rejected-criteria":
        failures.append("pending must veto even matching settled counters")
    # Previous EOS blocker: a typed identity is whole and never truncated. A
    # fractional id must not become a valid one, and a settled generation
    # without its settled request is incomplete -- never a flat fallback.
    if eos_case(2, 2.8, 2)[0] != "rejected-criteria":
        failures.append("a fractional request id must not satisfy --expect-eos")
    if eos_case(2, 2, 2.8)[0] != "rejected-criteria":
        failures.append("a fractional completed id must not satisfy --expect-eos")
    if eos_case(2.8, 2, 2)[0] != "rejected-criteria":
        failures.append("a fractional generation must not satisfy --expect-eos")
    if eos_case(2, 2, 2, settled_generation=2, settled_request=2.8)[0] != "rejected-criteria":
        failures.append("a fractional settled request must not satisfy --expect-eos")
    if eos_case(2, 2, 2, settled_generation=2.8, settled_request=2)[0] != "rejected-criteria":
        failures.append("a fractional settled generation must not satisfy --expect-eos")
    if eos_case(2, 2, 2, settled_generation=2)[0] != "rejected-criteria":
        failures.append("a settled generation without a settled request must not satisfy --expect-eos")
    if eos_case(2, 2, None)[0] != "rejected-criteria":
        failures.append("a typed request without a completion must not fall back to the flat flag")
    if eos_case(2, None, 2)[0] != "rejected-criteria":
        failures.append("a typed completion without a request must not fall back to the flat flag")
    if eos_case(2, True, 2)[0] != "rejected-criteria":
        failures.append("a boolean is not a request id")
    if eos_case(2, 2, 2, pending=2.8)[0] != "rejected-criteria":
        failures.append("a fractional pending request must not satisfy --expect-eos")
    # Previous EOS blocker: eosPendingGeneration is a typed identity too. The
    # app leaves it at the last pending generation after settling, so a whole
    # number there is not a veto -- but a fraction or boolean is corrupt.
    if eos_case(2, 2, 2, pending_generation=2.8)[0] != "rejected-criteria":
        failures.append("a fractional pending generation must not satisfy --expect-eos")
    if eos_case(2, 2, 2, pending_generation=True)[0] != "rejected-criteria":
        failures.append("a boolean pending generation must not satisfy --expect-eos")
    if eos_case(2, 2, 2, pending_generation=2)[0] != "ok":
        failures.append("a leftover exact pending generation must not veto --expect-eos")
    # Every EOS identity is unsigned: a negative value is corrupt evidence,
    # never a real request id or generation (reproduced ok with -1).
    negative_cases = (
        ("generation", eos_case(-1, 2, 2)),
        ("eosRequested", eos_case(2, -1, 2)),
        ("eosCompleted", eos_case(2, 2, -1)),
        ("eosPending", eos_case(2, 2, 2, pending=-1)),
        ("eosPendingGeneration", eos_case(2, 2, 2, pending_generation=-1)),
        ("eosSettledRequest", eos_case(2, 2, 2, settled_generation=2,
                                       settled_request=-1)),
        ("eosSettledGeneration", eos_case(2, 2, 2, settled_generation=-1,
                                          settled_request=2)),
    )
    for name, result in negative_cases:
        if result[0] != "rejected-criteria":
            failures.append("a negative %s must not satisfy --expect-eos" % name)
    # Previous EOS blocker: an explicit null is a claim of unknown identity,
    # not an absent legacy field -- it must never fall back to counters.
    if eos_case(2, 2, 2, explicit_null=("eosSettledGeneration",
                                       "eosSettledRequest"))[0] != "rejected-criteria":
        failures.append("explicit null settled identity must not fall back to counters")
    if eos_case(2, 2, 2, explicit_null=("generation",))[0] != "rejected-criteria":
        failures.append("explicit null generation must not satisfy --expect-eos")
    if eos_case(2, 2, 2, explicit_null=("eosRequested",))[0] != "rejected-criteria":
        failures.append("explicit null request id must not satisfy --expect-eos")
    if eos_case(2, 2, 2, explicit_null=("eosPendingGeneration",))[0] != "rejected-criteria":
        failures.append("explicit null pending generation must not satisfy --expect-eos")
    # An integral JSON number denotes exactly that integer identity.
    if eos_case(2.0, 2.0, 2.0)[0] != "ok":
        failures.append("an integral JSON number must keep its exact identity")

    # NEW-IMP-3 / #8: flat "playing" is Play()'s return and aggregate
    # BufferFull is pipeline-level, not per-stream facts. Capability caps and
    # segment dispatch are not stream dimensions or Play acceptance either.
    flat = snap(raw(maxResWidth=3840, maxResHeight=2160, startSegmentAccepted=3,
                    playing=True, bufferFullEvents=5))
    if flat["session"]["playingObserved"] is not None:
        failures.append("flat playing must not become playingObserved")
    if flat["video"]["feedFull"] is not None or flat["audio"]["feedFull"] is not None:
        failures.append("aggregate BufferFull must not be attributed to a stream")
    if flat["pipeline"]["bufferFullCount"] != 5:
        failures.append("aggregate BufferFull must stay pipeline-level")
    if flat["video"]["width"] is not None or flat["video"]["height"] is not None:
        failures.append("resolution caps must not become stream dimensions")
    if flat["session"]["playAccepted"] is not None:
        failures.append("segment acceptance must not become playAccepted")
    if flat["audio"]["bufferUsedBytes"] is not None or flat["run"]["firmware"] is not None:
        failures.append("unknown fields must be null")
    if flat["output"]["videoVisibleVerified"] is not None:
        failures.append("output verification must not be claimed")

    # Event chronology: overlap appended once, wrap counted as a discontinuity.
    h = EventHistory()
    h.update(["a", "b", "c"])
    h.update(["b", "c", "d"])
    h.update(["x", "y"])
    if h.lines != ["a", "b", "c", "d", "x", "y"] or h.discontinuities != 1:
        failures.append("event history: %r disc=%d" % (h.lines, h.discontinuities))
    for f in failures:
        print("SELFTEST FAIL:", f)
    if failures:
        return 1
    print("SELFTEST PASS:", len(seen), "distinct outcomes, normalization honest")
    return 0


# ----------------------------------------------------------------------- main


def run_cmd(cmd, env=None, label=""):
    if not cmd:
        return 0
    print("== %s: %s" % (label, cmd), flush=True)
    return subprocess.call(cmd, shell=True, env={**os.environ, **(env or {})})


def write_json(path, value):
    with open(path, "w") as f:
        json.dump(value, f, indent=2)


def early_failure(final_path, outcome, detail, run_meta):
    """Record a pre-launch command failure as its own machine-readable outcome."""
    final = {"outcome": outcome, "detail": detail, "firstFailure": detail,
             "runId": run_meta["id"], "runIdSource": run_meta["idSource"],
             "runIdChanged": None, "terminalSnapshotSeq": 0, "elapsedMs": 0.0,
             "finalSnapshot": None, "events": {"lines": [], "discontinuities": 0}}
    write_json(final_path, final)
    print("OUTCOME %s: %s" % (outcome, detail), flush=True)
    return 1


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--state-url", default="http://127.0.0.1:1997/state")
    ap.add_argument("--token-file", default="")
    ap.add_argument("--out", default="tv-run")
    ap.add_argument("--lease", default=os.path.join(os.environ.get("TMPDIR", "/tmp"),
                                                    "silo-tv-run.lease"))
    ap.add_argument("--fixture", default="")
    ap.add_argument("--binary", default="",
                    help="IPK (or bare ELF) whose packaged ELF the TV runs")
    ap.add_argument("--binary-elf", default="",
                    help="the staged ELF to hash instead of reading it from --binary")
    ap.add_argument("--staged-fixture", default="",
                    help="the fixture artifact actually staged (default: --fixture)")
    ap.add_argument("--stage-cmd", default="",
                    help="staging command; gets SILO_BINARY/SILO_FIXTURE/SILO_RUN_ID, "
                         "the staged SILO_BINARY_SHA256/SILO_FIXTURE_SHA256, "
                         "SILO_STAGE_IDENTITY (install as spike.identity.json) and "
                         "SILO_STAGE_MANIFEST (declare what it staged there)")
    ap.add_argument("--install-cmd", default="",
                    help="device-side install command run after the final identity is "
                         "known and before Luna; gets SILO_STAGE_IDENTITY_JSON (install "
                         "as spike.identity.json on the DEVICE), SILO_STAGE_IDENTITY "
                         "(host copy) and SILO_IDENTITY_READBACK (write the descriptor "
                         "read back from the device there). A readback that is not the "
                         "final identity aborts the run. Required with --launch-cmd")
    ap.add_argument("--launch-cmd", default="",
                    help="Luna dispatch command; gets the run identity and "
                         "SILO_LAUNCH_ENV_FILE. The descriptor is installed and "
                         "verified by --install-cmd, not here")
    ap.add_argument("--pre-cmd", default="", help="close/cleanup the previous app instance")
    ap.add_argument("--cleanup-cmd", default="")
    ap.add_argument("--flag", action="append", default=[], metavar="K=V",
                    help="independent app flag staged for the run (recorded)")
    ap.add_argument("--run-id", default="", help="required app run id (strict identity)")
    ap.add_argument("--allow-host-run-id", action="store_true",
                    help="record the host run id when /state publishes none; never sufficient for ok")
    ap.add_argument("--timeout", type=float, default=180.0)
    ap.add_argument("--poll-interval", type=float, default=0.25)
    ap.add_argument("--settle-seconds", type=float, default=2.0,
                    help="keep observing after a successful terminal state")
    ap.add_argument("--expect-codec", default="")
    ap.add_argument("--expect-min-frames", type=int, default=0)
    ap.add_argument("--expect-video-packets", type=int, default=0)
    ap.add_argument("--max-errors", type=int, default=0)
    ap.add_argument("--expect-unload", action="store_true",
                    help="accepted for compatibility; ok always requires a completed unload")
    ap.add_argument("--expect-eos", action="store_true")
    ap.add_argument("--allow-feed-errors", action="store_true")
    ap.add_argument("--zero-frame-packets", type=int, default=30)
    ap.add_argument("--zero-frame-after-ms", type=float, default=20000.0,
                    help="grace from the first Feed before zero-frame rejection; "
                         "never shorter than the player's 5s first-frame deadline "
                         "+ 5s preroll escape + 10s EOS completion")
    ap.add_argument("--self-test", action="store_true")
    args = ap.parse_args()
    args.deadline_ms = args.timeout * 1000.0
    if args.self_test:
        return self_test()

    token = os.environ.get("SILO_DEBUG_TOKEN", "")
    if args.token_file:
        with open(args.token_file) as f:
            token = f.read().strip()
    if not token:
        print("tv_run: no token (SILO_DEBUG_TOKEN or --token-file)", file=sys.stderr)
        return 2

    # Only an explicitly supplied artifact is required to exist.
    artifacts = {"fixture": args.fixture, "binary": args.binary,
                 "binaryElf": args.binary_elf, "stagedFixture": args.staged_fixture}
    missing_paths = {name: path for name, path in artifacts.items()
                     if path and not os.path.isfile(path)}

    lease = Lease(args.lease)
    if not lease.acquire():
        print("tv_run: lease held: " + args.lease, file=sys.stderr)
        return 3
    try:
        return run_locked(args, token, missing_paths)
    finally:
        lease.release()


def run_locked(args, token, missing_paths):
    stamp = time.strftime("%Y%m%d-%H%M%S")
    run_id = args.run_id or generate_run_id(stamp)
    if os.path.isdir(args.out) and os.listdir(args.out):
        archive = args.out + ".prev-" + stamp + "-" + os.urandom(3).hex()
        os.rename(args.out, archive)
        print("tv_run: archived previous evidence -> " + archive, flush=True)
    os.makedirs(args.out, exist_ok=True)
    snaps_path = os.path.join(args.out, "snapshots.jsonl")
    final_path = os.path.join(args.out, "final.json")
    stage_manifest = os.path.join(args.out, "staged.json")
    identity_file = os.path.join(args.out, "spike.identity.json")
    launch_env_file = os.path.join(args.out, "launch-env.sh")
    host_start = time.strftime("%Y-%m-%dT%H:%M:%S%z")

    run_meta = {
        # Always generated: an existing process can only pass by echoing this
        # exact id in /state.run.id.
        "id": run_id,
        # Only an app-published run.id can verify identity. --allow-host-run-id
        # just labels the artifact source; classify() never accepts it for ok.
        "idSource": "host" if args.allow_host_run_id else "unavailable",
        "binarySha256": None,
        "fixtureSha256": None,
    }
    # True when the stage manifest changed the identity after the stage command
    # installed its copy: the launch wrapper must then install the final one.
    identity_changed = False

    def write_manifest():
        write_json(os.path.join(args.out, "manifest.json"), {
            "argv": sys.argv,
            "stateUrl": args.state_url,
            "flags": args.flag,
            "runId": run_meta["id"],
            "binary": args.binary or None,
            "binaryElf": args.binary_elf or None,
            "fixture": args.fixture or None,
            "stagedFixture": args.staged_fixture or None,
            "stageManifest": stage_manifest,
            "stageIdentity": identity_file,
            "launchEnvFile": launch_env_file,
            "identityChangedAfterStage": identity_changed,
            "binarySha256": run_meta["binarySha256"],
            "fixtureSha256": run_meta["fixtureSha256"],
            "hostStart": host_start,
            "tokenPresent": bool(token),  # never the token itself
        })

    def identity_env():
        env = {"SILO_RUN_ID": run_meta["id"]}
        if run_meta["binarySha256"]:
            env["SILO_BINARY_SHA256"] = run_meta["binarySha256"]
        if run_meta["fixtureSha256"]:
            env["SILO_FIXTURE_SHA256"] = run_meta["fixtureSha256"]
        return env

    # A supplied artifact that does not exist is an input failure: do not
    # launch, and record it as its own machine-readable outcome.
    if missing_paths:
        _, path = next(iter(missing_paths.items()))
        write_manifest()
        return early_failure(final_path, "missing-file", "not found: " + path, run_meta)

    # Identity is of what the TV runs/opens, not of the host inputs: the IPK's
    # packaged ELF, and the fixture artifact as staged.
    try:
        if args.binary or args.binary_elf:
            run_meta["binarySha256"] = binary_artifact_sha256(args.binary, args.binary_elf)
        fixture_path = args.staged_fixture or args.fixture
        if fixture_path:
            run_meta["fixtureSha256"] = sha256_file(fixture_path)
    except (ValueError, OSError, tarfile.TarError) as e:
        write_manifest()
        return early_failure(final_path, "artifact-error", str(e), run_meta)
    write_manifest()
    fixture_present = "fixture" not in missing_paths
    binary_present = "binary" not in missing_paths

    # Previous instance closed, then stage exact artifacts + flags, then launch.
    # A nonzero exit is a named failure: staging or launch errors must never be
    # papered over by a still-running (or just-running) app's /state.
    # The app publishes this staged identity back in /state.run, so both the
    # staging and launch commands receive it; hashes let it echo the artifacts
    # instead of hardcoding null. The stage command declares the artifacts it
    # actually staged in SILO_STAGE_MANIFEST: that may fill an unpinned hash,
    # but a declaration that contradicts an explicitly supplied artifact is
    # rejected. The launch command also gets SILO_LAUNCH_ENV_FILE and
    # SILO_STAGE_IDENTITY so a TV-side wrapper can carry the same identity into
    # the app process.
    # The app reads spike.identity.json once at startup. The stage command may
    # install this first copy; the final identity is rewritten below once the
    # stage manifest is merged. The install command gets the final document
    # inline as SILO_STAGE_IDENTITY_JSON (a TV-side wrapper cannot read this
    # host path), installs it on the device and reads it back for verification
    # before Luna is dispatched.
    write_identity_file(identity_file, run_meta)
    staged_descriptor = identity_document(run_meta)
    stage_env = {"SILO_BINARY": args.binary, "SILO_FIXTURE": args.fixture,
                 "SILO_STAGE_MANIFEST": stage_manifest,
                 "SILO_STAGE_IDENTITY": identity_file, **identity_env()}
    for flag in args.flag:
        k, _, v = flag.partition("=")
        stage_env["SILO_FLAG_" + k.replace("-", "_").upper()] = v
    for label, cmd, env, outcome in (("pre", args.pre_cmd, None, "preflight-failed"),
                                    ("stage", args.stage_cmd, stage_env, "stage-failed")):
        code = run_cmd(cmd, env=env, label=label)
        if code != 0:
            return early_failure(final_path, outcome, "%s command exited %d" % (label, code),
                                 run_meta)

    try:
        declared = read_staged_identity(stage_manifest)
        # A stage declaration may fill an unpinned hash but never override an
        # explicitly supplied artifact: reject the conflict, keep the pinned
        # identity, and do not launch.
        run_meta.update(merge_staged_identity(run_meta, declared))
    except (ValueError, OSError) as e:
        return early_failure(final_path, "artifact-error", str(e), run_meta)
    write_identity_file(identity_file, run_meta)
    # The host copy is only a sanity check that the file handed to the device
    # is the final identity. The proof is the DEVICE-side readback below.
    final_identity = identity_document(run_meta)
    try:
        with open(identity_file) as f:
            host_identity = json.load(f)
    except (OSError, ValueError) as e:
        return early_failure(final_path, "identity-error",
                             "identity descriptor unreadable: %s" % e, run_meta)
    if host_identity != final_identity:
        return early_failure(final_path, "identity-error",
                             "identity descriptor is not the final identity", run_meta)
    identity_changed = final_identity != staged_descriptor
    if identity_changed:
        print("tv_run: final identity differs from the staged copy; the install "
              "command must install SILO_STAGE_IDENTITY_JSON on the device",
              flush=True)
    # Require device-side installation and readback before Luna dispatch: a
    # reread of the host file proves nothing about what the app will read.
    if args.launch_cmd and not args.install_cmd:
        return early_failure(final_path, "identity-error",
                             "launch without --install-cmd: the device-side identity "
                             "cannot be verified before Luna", run_meta)
    readback_path = os.path.join(args.out, "installed.identity.json")
    if args.install_cmd:
        if os.path.exists(readback_path):
            os.unlink(readback_path)
        install_env = {**identity_env(),
                       "SILO_STAGE_IDENTITY": identity_file,
                       "SILO_STAGE_IDENTITY_JSON": identity_json(run_meta),
                       "SILO_IDENTITY_READBACK": readback_path}
        code = run_cmd(args.install_cmd, env=install_env, label="install")
        if code != 0:
            return early_failure(final_path, "install-failed",
                                 "install command exited %d" % code, run_meta)
        # Written by the command that ran against the device, so this is the
        # installed document, not a host reread.
        try:
            with open(readback_path) as f:
                device_identity = json.load(f)
        except (OSError, ValueError) as e:
            return early_failure(final_path, "identity-error",
                                 "device identity readback unreadable: %s" % e, run_meta)
        if device_identity != final_identity:
            return early_failure(final_path, "identity-error",
                                 "device identity is not the final identity: %r"
                                 % (device_identity,), run_meta)
    launch_env = identity_env()
    launch_env["SILO_STAGE_IDENTITY"] = identity_file
    launch_env["SILO_STAGE_IDENTITY_JSON"] = identity_json(run_meta)
    write_launch_env(launch_env_file, launch_env)
    write_manifest()
    code = run_cmd(args.launch_cmd, label="launch",
                   env={**launch_env, "SILO_LAUNCH_ENV_FILE": launch_env_file})
    if code != 0:
        return early_failure(final_path, "launch-failed", "launch command exited %d" % code,
                             run_meta)

    history = EventHistory()
    start = mono_ms()
    first_seen = None
    ever_reachable = False
    consecutive_failures = 0
    first_failure = None
    observed_run_id = None
    run_id_changed = None
    artifact_mismatch = None
    final = None
    settle_until = None
    last_snap = None
    last_raw = None
    seq = 0
    first_feed = None
    # Settled EOS evidence per session generation: unload clears the live flag,
    # and a completion from an older generation must not satisfy a newer one.
    eos_settled_generations = {}
    with open(snaps_path, "w") as snap_file:
        while True:
            now = mono_ms()
            seq += 1
            raw = None
            try:
                raw = fetch_state(args.state_url, token)
                consecutive_failures = 0
                ever_reachable = True
                if first_seen is None:
                    first_seen = now
            except Exception as e:  # refused, timeout, malformed JSON
                consecutive_failures += 1
                if first_seen is None:
                    first_seen = now
                first_failure = first_failure or "%s: %s" % (type(e).__name__, e)

            if raw is not None:
                log = raw.get("log") if isinstance(raw.get("log"), list) else []
                history.update([str(x) for x in log])
                snap = normalize_state(raw, run_meta, seq, now - start)
                rid = snap["run"]["id"]
                if rid is not None:
                    run_meta["idSource"] = "app" if rid == run_meta["id"] else "mismatch"
                    if observed_run_id is None:
                        if rid != run_meta["id"]:
                            run_id_changed = "expected %s got %s" % (run_meta["id"], rid)
                    elif rid != observed_run_id:
                        run_id_changed = "run.id changed %s -> %s" % (observed_run_id, rid)
                    observed_run_id = rid
                # Device-published artifact identity, when available, must
                # match exactly what this run staged. Both hashes are required
                # once the app publishes identity (see artifact_identity).
                mismatch = artifact_identity(snap, run_meta)
                if artifact_mismatch is None and mismatch:
                    artifact_mismatch = mismatch
                # An unload clears the live EOS flag; keep the settled fact per
                # generation and request id so --expect-eos is not lost across
                # the terminal stage and request 1's completion cannot satisfy
                # a newer request 2.
                eos_state, eos_gen, eos_request_id = eos_completion(
                    snap["session"], snap["counters"])
                if eos_state is True:
                    # Key by the generation the completion belongs to, which
                    # eos_completion has already matched to the current one.
                    gen = eos_gen if eos_gen is not None else snap["session"].get("generation")
                    prior = eos_settled_generations.get(gen)
                    if eos_request_id is None:
                        if prior is None:
                            eos_settled_generations[gen] = True
                    elif prior is not True:
                        eos_settled_generations[gen] = max(prior or 0, eos_request_id)
                # The zero-frame grace starts at the first Feed, not at startup.
                if first_feed is None and snap["counters"]["fedVideoPackets"]:
                    first_feed = now
                if snap["session"]["firstFailure"]:
                    first_failure = first_failure or snap["session"]["firstFailure"]
                last_snap, last_raw = snap, raw
                snap_file.write(json.dumps({"hostRecvMonoMs": round(now - start, 1),
                                            "snapshot": snap, "raw": raw}) + "\n")
                snap_file.flush()

            # Classify even without a fresh state: crash (endpoint gone) and
            # deadline outcomes must not wait forever for another reply.
            if final is None and last_snap is not None:
                outcome, detail = classify(
                    last_snap, last_raw, args, first_seen, now, ever_reachable,
                    consecutive_failures, fixture_present, binary_present,
                    run_id_changed, expected_run_id=run_meta["id"],
                    artifact_mismatch=artifact_mismatch,
                    eos_settled_generations=eos_settled_generations,
                    first_feed_ms=first_feed)
                if outcome == "ok":
                    # ok is the only outcome that must prove BOTH device
                    # artifact hashes; early snapshots may precede publication.
                    missing = artifact_identity(last_snap, run_meta, require_all=True)
                    if missing:
                        outcome, detail = "artifact-mismatch", missing
                if outcome:
                    final = {"outcome": outcome, "detail": detail,
                             "firstFailure": first_failure,
                             "runId": run_meta["id"], "runIdSource": run_meta["idSource"],
                             "runIdChanged": run_id_changed,
                             "terminalSnapshotSeq": seq,
                             "elapsedMs": round(now - start, 1),
                             "finalSnapshot": last_snap,
                             "events": history.as_dict()}
                    write_json(final_path, final)
                    if outcome == "ok":
                        settle_until = now + args.settle_seconds * 1000.0
            elif final is not None and settle_until is not None:
                # Frozen statistics: the terminal snapshot is never updated; a
                # later failure only downgrades the outcome. Endpoint loss,
                # identity loss and a typed stage/outcome failure are failures,
                # not a preserved ok.
                log = raw.get("log") if raw is not None and isinstance(raw.get("log"), list) else []
                settling_identity = (artifact_identity(last_snap, run_meta, require_all=True)
                                     if raw is not None else None)
                downgrade = post_terminal_downgrade(
                    final["finalSnapshot"], last_snap, raw is not None, run_meta,
                    run_id_changed, settling_identity, log)
                if downgrade:
                    final["outcome"] = "post-terminal-failure"
                    final["detail"] = downgrade
                    if raw is not None:
                        final["postTerminalSnapshot"] = last_snap
                    write_json(final_path, final)

            if final is not None and (settle_until is None or now >= settle_until):
                break
            if final is None and not ever_reachable and now - start > args.deadline_ms:
                final = {"outcome": "http-error", "detail": "state endpoint never answered",
                         "firstFailure": first_failure, "runId": run_meta["id"],
                         "runIdSource": run_meta["idSource"], "runIdChanged": run_id_changed,
                         "terminalSnapshotSeq": seq, "elapsedMs": round(now - start, 1),
                         "finalSnapshot": None, "events": history.as_dict()}
                write_json(final_path, final)
                break
            time.sleep(args.poll_interval)

    # Cleanup only after artifacts are on disk.
    final["cleanupExit"] = run_cmd(args.cleanup_cmd, label="cleanup")
    write_json(final_path, final)
    print("OUTCOME %s: %s" % (final["outcome"], final.get("detail")), flush=True)
    return 0 if final["outcome"] == "ok" else 1


if __name__ == "__main__":
    sys.exit(main())
