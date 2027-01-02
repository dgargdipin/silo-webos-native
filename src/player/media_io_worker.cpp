#include "player/media_io_worker.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "player/audio_transcode.hpp"
#include "player/bitstream.hpp"
#include "player/demuxer.hpp"
#include "player/io_handoff.hpp"
#include "platform/crash_handler.hpp"

namespace player {
namespace {

// Same rule as the playback route (playback_core.cpp needsAnnexB): only
// AVCC/MP4-framed H.264/HEVC packets must be Annex-B before Starfish.
bool needsAnnexB(const std::string& ffmpegCodec) {
    return ffmpegCodec == "h264" || ffmpegCodec == "hevc";
}

// URI schemes are case-insensitive (RFC 3986 3.1). A pasted "HTTP://host/x" was
// classified as a local path here, handed to FFmpeg as one, and failed with
// "Protocol not found" while the identical lower-case link played.
bool isHttpResource(const std::string& resource) {
    if (resource.size() < 7) return false;
    std::string scheme = resource.substr(0, resource.find("://") == std::string::npos
                                               ? resource.size()
                                               : resource.find("://"));
    for (char& c : scheme) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return scheme == "http" || scheme == "https";
}

// Attempts stay reachable while their close acknowledgement can still be
// pending; older ones are already reclaimed by the attempt that replaced them.
constexpr size_t kMaxAttempts = 4;

} // namespace

struct MediaIoWorker::Impl {
    // One attempt: the identity, which seek/select advance (so it is read and
    // written under the mutex), and the cancellation every phase shares. The
    // stop_source is copied into the demuxer, so cancel() reaches curl and
    // FFmpeg without going through the worker thread.
    struct Attempt {
        AttemptKey key;
        // The key close() was called with: reclamation is acknowledged for the
        // attempt that owns the resources, not for whatever key is current now.
        AttemptKey closeKey;
        std::stop_source stop;
        // A seek interrupts the read in flight instead of waiting for its next
        // packet boundary: the interrupt reaches the transfer through the same
        // predicate cancel() uses, and is spent by the command it woke.
        std::atomic<bool> interruptRead{false};
        std::atomic<bool> cancelled{false};
        std::atomic<bool> closing{false};
        std::atomic<bool> failed{false};
        std::atomic<bool> cancelSettled{false};
        std::atomic<bool> closeSettled{false};
    };

    struct Command {
        enum class Kind { Open, Prepare, Seek, Select, SelectSubtitle };
        Kind kind = Kind::Open;
        std::shared_ptr<Attempt> attempt;
        // The identity the command was admitted with. A queued seek/select for
        // an identity the attempt already left would publish evidence for the
        // wrong segment/revision, so it is dropped instead of executed.
        AttemptKey key;
        std::string resource;
        MediaOpenOptions openOptions;
        IoSelection selection;
        int64_t targetNs = 0;
    };

    explicit Impl(Config config) : cfg(std::move(config)), handoff(cfg.limits, cfg.controlCapacity) {
        thread = std::jthread([this](std::stop_token stop) { run(std::move(stop)); });
    }

    ~Impl() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            stopping = true;
            commands.clear();
            // Nothing of any attempt may outlive the worker: abort the transfer
            // and wake a producer blocked on a full lane or a full control
            // queue.
            for (const std::shared_ptr<Attempt>& attempt : attempts) {
                attempt->cancelled = true;
                attempt->stop.request_stop();
            }
        }
        // Nothing will consume the handoff again, so a parked producer stops.
        handoff.cancel(currentKey());
        thread.request_stop();
        commandCv.notify_all();
        // ~jthread joins here; the worker released the demuxer on its way out.
    }

    // ---- caller side ----

    bool isCurrent(AttemptKey key) const {
        std::lock_guard<std::mutex> lock(mutex);
        return current && current->key == key;
    }

    AttemptKey currentKey() const {
        std::lock_guard<std::mutex> lock(mutex);
        return current ? current->key : AttemptKey{};
    }

    // The attempt a command names: the session is the ownership identity, so a
    // close or cancel still reaches its attempt after a seek moved the segment
    // or a selection moved the revision.
    std::shared_ptr<Attempt> findLocked(AttemptKey key) const {
        for (auto it = attempts.rbegin(); it != attempts.rend(); ++it)
            if ((*it)->key.session == key.session) return *it;
        return nullptr;
    }

    void pruneAttemptsLocked() {
        for (auto it = attempts.begin(); it != attempts.end() && attempts.size() > kMaxAttempts;) {
            const std::shared_ptr<Attempt>& attempt = *it;
            // Never drop one that still owes a close acknowledgement: its
            // reclamation is what the controller is waiting for.
            if (attempt == current || (attempt->closing && !attempt->closeSettled)) {
                ++it;
                continue;
            }
            it = attempts.erase(it);
        }
    }

    bool admit(Command::Kind kind, AttemptKey key, IoSelection selection, int64_t targetNs) {
        std::lock_guard<std::mutex> lock(mutex);
        if (stopping || !current) return false;
        Attempt& attempt = *current;
        if (attempt.cancelled || attempt.closing || attempt.failed) return false;
        if (key.session != attempt.key.session) return false;
        const bool advances = kind == Command::Kind::Seek || kind == Command::Kind::Select;
        if (advances) {
            // The identity step belongs to the command: a seek carries the new
            // segment, a selection the new track revision. A repeated or older
            // key would retarget the command at work it does not describe, so it
            // is refused. The handoff decides first, so a refusal leaves both
            // sides unchanged.
            const bool forward =
                kind == Command::Kind::Seek
                    ? key.segment > attempt.key.segment && key.trackRevision >= attempt.key.trackRevision
                    : key.segment == attempt.key.segment && key.trackRevision > attempt.key.trackRevision;
            if (!forward || !handoff.advanceAttempt(key)) return false;
            attempt.key = key;
            // A replacement seek must not wait for a stalled read: the read loop
            // is woken through the interrupt it observes, which the command it
            // woke spends before it runs.
            if (kind == Command::Kind::Seek) attempt.interruptRead = true;
        } else if (key != attempt.key) {
            // Preparation works with the attempt's current identity.
            return false;
        }
        Command command;
        command.kind = kind;
        command.attempt = current;
        command.key = key;
        command.selection = selection;
        command.targetNs = targetNs;
        commands.push_back(std::move(command));
        commandCv.notify_all();
        return true;
    }

    // A subtitle-only selection names the attempt exactly as it is: it never
    // advances the A/V identity, so the video/audio already handed off stays
    // valid and no lane is flushed.
    bool admitSubtitle(AttemptKey key, int streamIndex) {
        std::lock_guard<std::mutex> lock(mutex);
        if (stopping || !current) return false;
        Attempt& attempt = *current;
        if (attempt.cancelled || attempt.closing || attempt.failed) return false;
        if (key != attempt.key) return false;
        if (streamIndex >= 0) {
            // Validated against the probed inventory here: the demuxer belongs
            // to the worker thread, so the caller never reads it.
            bool found = false;
            for (const StreamInfo& info : streams)
                if (info.index == streamIndex && info.kind == StreamKind::Subtitle) found = true;
            if (!found) return false;
        }
        // The identity advances at admission, not when the worker gets to the
        // command: from the instant a selection is admitted, a cue of the
        // previous one is stale and can never be composited. The cues the read
        // loop already retained for this track are replayed, so a selection
        // enabled mid-playback still receives the next due cue.
        advanceSubtitle(key, streamIndex, /*replay=*/true);
        Command command;
        command.kind = Command::Kind::SelectSubtitle;
        command.attempt = current;
        command.key = key;
        command.selection.subtitle = streamIndex;
        commands.push_back(std::move(command));
        commandCv.notify_all();
        return true;
    }

    // ---- worker thread ----

    void run(std::stop_token stop) {
        try {
            runLoop(std::move(stop));
        } catch (const std::exception& e) {
            platform::crash::logError("exception_media_io", e.what() ? e.what() : "std::exception");
            platform::crash::writeDiagnostic("exception_media_io", e.what() ? e.what() : "std::exception");
            throw;
        } catch (...) {
            platform::crash::logError("exception_media_io", "unknown exception");
            platform::crash::writeDiagnostic("exception_media_io", "unknown exception");
            throw;
        }
    }

    void runLoop(std::stop_token stop) {
        for (;;) {
            Command command;
            bool haveCommand = false;
            {
                std::unique_lock<std::mutex> lock(mutex);
                commandCv.wait(lock, [&] {
                    return stop.stop_requested() || !commands.empty() || needsSettleLocked();
                });
                if (stop.stop_requested()) break;
                if (!commands.empty()) {
                    command = std::move(commands.front());
                    commands.pop_front();
                    haveCommand = true;
                }
            }
            if (haveCommand) {
                std::shared_ptr<Attempt> live;
                AttemptKey key;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    live = current;
                    if (live) key = live->key;
                }
                // Producer boundary: a command for an attempt the caller already
                // replaced is stale and does nothing, and a queued seek/select
                // for an identity the attempt already left would publish
                // evidence that belongs to the wrong one.
                if (live && command.attempt == live) {
                    const bool advancesIdentity = command.kind == Command::Kind::Seek ||
                                                  command.kind == Command::Kind::Select;
                    // The read this command interrupted is over: the interrupt is
                    // spent here so the command (and the read after it) runs.
                    if (advancesIdentity) command.attempt->interruptRead = false;
                    if (!advancesIdentity || command.key == key) execute(command, key, stop);
                }
            }
            settle();
        }
        demuxer.close();
        converter.reset();
        audioTranscoder.reset();
        owner.reset();
        exited.store(true);
    }

    void execute(const Command& command, AttemptKey key, std::stop_token stop) {
        Attempt& attempt = *command.attempt;
        // A dead attempt does no more work; settle()/the failure owns the evidence.
        if (attempt.cancelled || attempt.closing || attempt.failed) return;
        switch (command.kind) {
        case Command::Kind::Open:
            platform::crash::breadcrumb("io:open");
            openAttempt(key, command.resource, command.openOptions, command.attempt);
            break;
        case Command::Kind::Prepare:
            platform::crash::breadcrumb("io:prepare");
            prepareAttempt(key, command.selection, attempt, stop);
            break;
        case Command::Kind::Seek:
            platform::crash::breadcrumb("io:seek");
            seekAttempt(key, command.targetNs, attempt, stop);
            break;
        case Command::Kind::Select:
            platform::crash::breadcrumb("io:select");
            selectAttempt(key, command.selection, attempt, stop);
            break;
        case Command::Kind::SelectSubtitle:
            platform::crash::breadcrumb("io:sub-select");
            subtitleAttempt(key, command.selection.subtitle, attempt, stop);
            break;
        }
    }

    void openAttempt(AttemptKey key, const std::string& resource,
                     const MediaOpenOptions& openOptions,
                     const std::shared_ptr<Attempt>& attempt) {
        // Whatever attempt opened the demuxer, its resources are released here
        // by the next producer: one attempt at a time owns the source.
        {
            std::lock_guard<std::mutex> lifeLock(liveIoMutex);
            demuxer.close();
        }
        converter.reset();
        audioTranscoder.reset();
        owner = attempt;
        reading = false;
        sequence = 0;
        lastPushed = 0;
        {
            std::lock_guard<std::mutex> lock(mutex);
            streams.clear();
        }
        beginSubtitle(key);
        // Both cancellation paths observe the same attempt: the predicate for
        // FFmpeg's interrupt callback, the stop_source for curl's transfers.
        const CancelCheck cancelled = [live = attempt] {
            return live->cancelled.load() || live->closing.load() || live->interruptRead.load();
        };
        std::string error;
        RangeAvio::TransportConfig transport = openOptions.transport;
        if (cfg.transport.mode == TransportMode::Single) transport.mode = TransportMode::Single;
        if (!transport.control && cfg.transport.control)
            transport.control = cfg.transport.control;
        if (transport.sharedCacheCeilingBytes <= 0)
            transport.sharedCacheCeilingBytes = cfg.transport.sharedCacheCeilingBytes;
        if (transport.lowWaterBytes < 0) transport.lowWaterBytes = cfg.transport.lowWaterBytes;
        if (cfg.transport.lookaheadWindows > transport.lookaheadWindows)
            transport.lookaheadWindows = cfg.transport.lookaheadWindows;
        if (!transport.clockNs && cfg.transport.clockNs) transport.clockNs = cfg.transport.clockNs;
        if (transport.estimatedForwardDemandBytesPerSecond <= 0.0)
            transport.estimatedForwardDemandBytesPerSecond =
                cfg.transport.estimatedForwardDemandBytesPerSecond;
        const bool opened = [&] {
            std::lock_guard<std::mutex> lifeLock(liveIoMutex);
            return isHttpResource(resource)
                       ? demuxer.openUrl(resource, error, cancelled, attempt->stop,
                                         openOptions.grant
                                             ? RangeAvio::RangePolicy::Strict
                                             : openOptions.rangePolicy,
                                         openOptions.grant ? &*openOptions.grant : nullptr,
                                         &transport)
                       : demuxer.open(resource, error, cancelled, attempt->stop);
        }();
        refreshIoStats();
        if (!opened) {
            if (attempt->cancelled || attempt->closing) return;
            // The demuxer names the failure and never the resource: URLs can
            // carry signatures, so nothing here echoes the resource either.
            if (openOptions.grant) {
                const std::string reason = demuxer.grantFailureReason();
                if (!reason.empty()) {
                    publishFailed(key, *attempt, "open failed: " + reason);
                    return;
                }
            }
            publishFailed(key, *attempt, "open failed: " + error);
            return;
        }
        auto inventory = std::make_shared<OpenedMedia>();
        inventory->directPlayBytesVerified =
            openOptions.grant.has_value() && demuxer.grantVerified();
        inventory->resourceIdentity = demuxer.resourceIdentity();
        inventory->uncertainIdentity = demuxer.uncertainIdentity();
        inventory->identityStrength = demuxer.identityStrength();
        inventory->streams = demuxer.streams();
        {
            // The probed inventory the caller-side subtitle admission reads.
            std::lock_guard<std::mutex> lock(mutex);
            streams = inventory->streams;
        }
        inventory->chapters = demuxer.chapters();
        inventory->fontAttachments = demuxer.fontAttachments();
        inventory->durationNs = demuxer.durationNs();
        IoEvent event;
        event.kind = IoEvent::Kind::Opened;
        event.key = key;
        event.inventory = std::move(inventory);
        publishControl(event);
    }

    void prepareAttempt(AttemptKey key, const IoSelection& requested, Attempt& attempt,
                        std::stop_token stop) {
        if (!demuxer.isOpen()) {
            publishFailed(key, attempt, "prepare without an opened source");
            return;
        }
        if (!applySelection(key, requested, attempt)) return;
        // Re-preparing a route replaces a decoder even at position zero.
        if ((requested.startNs > 0 || reading) && !seekTo(key, requested.startNs, attempt)) return;
        IoEvent event;
        event.kind = IoEvent::Kind::Prepared;
        event.key = key;
        event.selection = requested;
        publishControl(event);
        reading = true;
        readLoop(key, attempt, stop);
    }

    void seekAttempt(AttemptKey key, int64_t targetNs, Attempt& attempt, std::stop_token stop) {
        if (!demuxer.isOpen()) {
            publishFailed(key, attempt, "seek without an opened source");
            return;
        }
        if (!seekTo(key, targetNs, attempt)) return;
        IoEvent event;
        event.kind = IoEvent::Kind::SeekCompleted;
        event.key = key;
        event.selection = selection;
        publishControl(event);
        if (reading) readLoop(key, attempt, stop);
    }

    void selectAttempt(AttemptKey key, const IoSelection& requested, Attempt& attempt,
                       std::stop_token stop) {
        if (!demuxer.isOpen()) {
            publishFailed(key, attempt, "select without an opened source");
            return;
        }
        if (!applySelection(key, requested, attempt)) return;
        // The selection is evidence of its own: a subtitle track is selected
        // here but never crosses the handoff as packets, so without this
        // completion a controller could not observe that it took effect.
        IoEvent event;
        event.kind = IoEvent::Kind::SelectCompleted;
        event.key = key;
        event.selection = requested;
        publishControl(event);
        if (reading) readLoop(key, attempt, stop);
    }

    const StreamInfo* streamInfo(int index) const {
        if (index < 0) return nullptr;
        for (const StreamInfo& info : demuxer.streams())
            if (info.index == index) return &info;
        return nullptr;
    }

    // Wraps a raw AAC frame (e.g. from MKV/MP4) in a 7-byte ADTS header so
    // Starfish receives self-describing elementary AAC frames. Leaves packets
    // that already start with an ADTS syncword untouched.
    static void maybePrependAdts(const StreamInfo& audio, Packet& packet) {
        if (!packet.data || packet.data->empty()) return;
        const auto& src = *packet.data;
        if (src.size() >= 7 && static_cast<uint8_t>(src[0]) == 0xFF &&
            (static_cast<uint8_t>(src[1]) & 0xF6) == 0xF0) return;
        const std::size_t frameLen = 7 + src.size();
        if (frameLen >= 8192) return; // 13-bit ADTS frame length limit
        int freqIdx = 3; // default 48000 Hz
        switch (audio.sampleRate) {
            case 96000: freqIdx = 0; break;
            case 88200: freqIdx = 1; break;
            case 64000: freqIdx = 2; break;
            case 48000: freqIdx = 3; break;
            case 44100: freqIdx = 4; break;
            case 32000: freqIdx = 5; break;
            case 24000: freqIdx = 6; break;
            case 22050: freqIdx = 7; break;
            case 16000: freqIdx = 8; break;
            case 12000: freqIdx = 9; break;
            case 11025: freqIdx = 10; break;
            case 8000: freqIdx = 11; break;
            case 7350: freqIdx = 12; break;
            default: break;
        }
        // ADTS stores profile - 1 (0=Main, 1=LC, 2=SSR, 3=LTP). HE-AAC/unknown
        // signal LC (1) in the ADTS header.
        const int profile = (audio.profile >= 0 && audio.profile <= 3) ? audio.profile : 1;
        const int chanCfg = audio.channels >= 8 ? 7 : std::clamp(audio.channels, 1, 7);
        auto wrapped = std::make_shared<std::string>();
        wrapped->reserve(frameLen);
        wrapped->push_back(static_cast<char>(0xFF));
        wrapped->push_back(static_cast<char>(0xF1)); // MPEG-4, layer 0, no CRC
        wrapped->push_back(static_cast<char>(((profile & 0x3) << 6) |
                                             ((freqIdx & 0xF) << 2) |
                                             ((chanCfg >> 2) & 0x1)));
        wrapped->push_back(static_cast<char>(((chanCfg & 0x3) << 6) |
                                             ((frameLen >> 11) & 0x3)));
        wrapped->push_back(static_cast<char>((frameLen >> 3) & 0xFF));
        wrapped->push_back(static_cast<char>(((frameLen & 0x7) << 5) | 0x1F));
        wrapped->push_back(static_cast<char>(0xFC));
        wrapped->append(src);
        packet.data = std::move(wrapped);
    }

    bool applySelection(AttemptKey key, const IoSelection& requested, Attempt& attempt) {
        const struct {
            int index;
            StreamKind kind;
            const char* name;
        } wants[] = {{requested.video, StreamKind::Video, "video"},
                     {requested.audio, StreamKind::Audio, "audio"},
                     {requested.subtitle, StreamKind::Subtitle, "subtitle"}};
        for (const auto& want : wants) {
            if (want.index < 0) continue;
            const StreamInfo* info = streamInfo(want.index);
            if (!info || info->kind != want.kind) {
                publishFailed(key, attempt, "selection: stream " + std::to_string(want.index) +
                                               " is not a " + want.name + " stream");
                return false;
            }
        }
        converter.reset();
        audioTranscoder.reset();
        activeAdtsAudio.reset();
        if (requested.audio >= 0) {
            if (const StreamInfo* audio = streamInfo(requested.audio)) {
                if (requested.transcodeAudioToAc3) {
#if defined(SILO_HAVE_FFMPEG) && defined(SILO_HAVE_SWRESAMPLE)
                    auto tc = std::make_unique<AudioTranscoder>();
                    if (!tc->open(audio->codecName, audio->sampleRate, audio->channels,
                                  audio->extradata)) {
                        publishFailed(key, attempt,
                                      "audio transcode is unavailable for " + audio->codecName);
                        return false;
                    }
                    audioTranscoder = std::move(tc);
#else
                    publishFailed(key, attempt,
                                  "audio transcode not compiled for " + audio->codecName);
                    return false;
#endif
                } else if (audio->codecName == "aac" && audio->channels > 0 &&
                           audio->sampleRate > 0) {
                    activeAdtsAudio = *audio;
                }
            }
        }
        if (requested.video >= 0) {
            const StreamInfo* video = streamInfo(requested.video);
            if (needsAnnexB(video->codecName)) {
                auto made = std::make_unique<AnnexBConverter>();
                // Refused framing is a failure, not a pass-through: the
                // converter cannot prove the bytes are Annex-B.
                if (!made->open(video->codecName, video->extradata)) {
                    publishFailed(key, attempt, "bitstream conversion is unavailable for " +
                                                   video->codecName);
                    return false;
                }
                converter = std::move(made);
            }
        }
        // The subtitle lane is controlled by selectSubtitle() alone: an A/V
        // selection never changes it, so prepare()/select() can neither disable
        // a chosen track nor flush its cues. The reported selection keeps what
        // the lane actually extracts.
        selection = requested;
        selection.subtitle = currentSubtitleStream();
        return true;
    }

    void subtitleAttempt(AttemptKey key, int streamIndex, Attempt& attempt, std::stop_token stop) {
        if (!demuxer.isOpen()) {
            publishFailed(key, attempt, "subtitle selection without an opened source");
            return;
        }
        // A subtitle-only change never touches the A/V selection (so no video
        // or audio is re-read or flushed). The identity already advanced when
        // the command was admitted; this only makes the read loop pick the new
        // track up.
        selection.subtitle = streamIndex;
        if (reading) readLoop(key, attempt, stop);
    }

    bool seekTo(AttemptKey key, int64_t targetNs, Attempt& attempt) {
        if (!demuxer.seekToNs(targetNs)) {
            if (attempt.cancelled || attempt.closing) return false;
            publishFailed(key, attempt, "seek failed: " + demuxer.error());
            return false;
        }
        refreshIoStats();
        if (converter && !converter->reset()) {
            publishFailed(key, attempt, "bitstream reset failed");
            return false;
        }
        if (audioTranscoder) audioTranscoder->reset();
        // A new segment invalidates every cue of the one it left: nothing from
        // before the seek may be composited onto the new picture. The track
        // stays selected, with a new revision.
        advanceSubtitle(key, currentSubtitleStream(), /*replay=*/false);
        return true;
    }

    // ---- subtitle lane ----
    // Never blocks the read loop: a full lane drops its oldest cue (a subtitle
    // backlog is disposable, video/audio is not).

    void beginSubtitle(AttemptKey key) {
        std::lock_guard<std::mutex> lock(subtitleMutex);
        subtitleKey = SubtitleKey{key.session, key.segment, 0};
        subtitleStream = -1;
        subtitleEndOfInput = false;
        subtitleSequence = 0;
        subtitleProduced = 0;
        subtitleLane.clear();
        subtitleBytes = 0;
        subtitleBacklog.clear();
        subtitleBacklogBytes = 0;
        subtitleBacklogCount = 0;
    }

    // A selection advances the identity and replays the window: the read loop is
    // ahead of the picture, so the cues it already passed are the ones due next
    // and a producer that had discarded them would leave the track silent for
    // good. A seek instead clears the window, which describes the segment it
    // left.
    void advanceSubtitle(AttemptKey key, int streamIndex, bool replay) {
        std::lock_guard<std::mutex> lock(subtitleMutex);
        subtitleKey = SubtitleKey{key.session, key.segment, subtitleKey.revision + 1};
        subtitleStream = streamIndex;
        subtitleEndOfInput = false;
        // The identity already left: its queued cues are stale, not pending.
        subtitleStaleDropped += subtitleLane.size();
        subtitleLane.clear();
        subtitleBytes = 0;
        if (!replay) {
            subtitleStaleDropped += subtitleBacklogCount;
            subtitleBacklog.clear();
            subtitleBacklogBytes = 0;
            subtitleBacklogCount = 0;
            return;
        }
        // Read order is presentation order here, so the lane receives only this
        // track's retained window without letting other tracks evict it.
        const auto it = subtitleBacklog.find(streamIndex);
        if (it == subtitleBacklog.end()) return;
        for (const Packet& retained : it->second.packets) {
            enqueueSubtitle(Packet(retained));
        }
    }

    int currentSubtitleStream() const {
        std::lock_guard<std::mutex> lock(subtitleMutex);
        return subtitleStream;
    }

    // The lane itself, without a bound check: the callers bound what they hand
    // it (the live path drops to fit, the replay is bounded by the window).
    void enqueueSubtitle(Packet&& packet) {
        IoSubtitlePacket out;
        out.key = subtitleKey;
        out.packet = std::move(packet);
        out.packet.seq = ++subtitleSequence;
        subtitleBytes += out.packet.size();
        subtitleLane.push_back(std::move(out));
    }

    void pushSubtitle(Packet&& packet) {
        std::lock_guard<std::mutex> lock(subtitleMutex);
        const size_t bytes = packet.size();
        if (bytes > cfg.subtitleMaxBytes) {
            // A cue that cannot fit even an empty lane would park the thread
            // that also reads video and audio.
            ++subtitleDropped;
            return;
        }
        while (!subtitleLane.empty() && (subtitleLane.size() >= cfg.subtitleCapacity ||
                                         subtitleBytes + bytes > cfg.subtitleMaxBytes)) {
            subtitleBytes -= subtitleLane.front().packet.size();
            subtitleLane.pop_front();
            ++subtitleDropped;
        }
        enqueueSubtitle(std::move(packet));
    }

    // Per-track rolling window of cues the read loop has seen, whether or not
    // their track is currently selected. Keeping separate queues prevents a
    // noisy PGS track or 20+ language tracks from evicting the chosen track.
    void retainSubtitle(const Packet& packet) {
        std::lock_guard<std::mutex> lock(subtitleMutex);
        const size_t bytes = packet.size();
        if (bytes > cfg.subtitleBacklogPerTrackMaxBytes || bytes > cfg.subtitleMaxBytes) {
            ++subtitleBacklogDropped;
            return;
        }
        auto& track = subtitleBacklog[packet.streamIndex];
        while (!track.packets.empty() &&
               (track.packets.size() >= cfg.subtitleBacklogCapacity ||
                track.bytes + bytes > cfg.subtitleBacklogPerTrackMaxBytes)) {
            const size_t drop = track.packets.front().size();
            track.bytes -= drop;
            subtitleBacklogBytes -= drop;
            --subtitleBacklogCount;
            track.packets.pop_front();
            ++subtitleBacklogDropped;
        }
        // Enforce a global byte cap by trimming the largest unselected track
        // first so the currently selected track stays intact whenever possible.
        while (subtitleBacklogBytes + bytes > cfg.subtitleBacklogTotalMaxBytes) {
            int victim = -1;
            size_t victimBytes = 0;
            for (const auto& [idx, entry] : subtitleBacklog) {
                if (entry.packets.empty()) continue;
                if (idx == subtitleStream) continue;
                if (entry.bytes > victimBytes) {
                    victim = idx;
                    victimBytes = entry.bytes;
                }
            }
            if (victim < 0 && !track.packets.empty()) {
                victim = packet.streamIndex;
            }
            if (victim < 0) break;
            auto& v = subtitleBacklog[victim];
            if (v.packets.empty()) break;
            const size_t drop = v.packets.front().size();
            v.bytes -= drop;
            subtitleBacklogBytes -= drop;
            --subtitleBacklogCount;
            v.packets.pop_front();
            ++subtitleBacklogDropped;
        }
        track.bytes += bytes;
        subtitleBacklogBytes += bytes;
        ++subtitleBacklogCount;
        track.packets.push_back(packet);
    }

    bool isSelected(const Packet& packet) const {
        if (packet.kind == StreamKind::Video) return packet.streamIndex == selection.video;
        if (packet.kind == StreamKind::Audio) return packet.streamIndex == selection.audio;
        // Subtitles are decoded where they are used, never pushed as packets;
        // an unknown kind is not media either. Their selection is published by
        // SelectCompleted, so a selected track is not silently unobservable.
        return false;
    }

    bool hasPendingCommand() const {
        std::lock_guard<std::mutex> lock(mutex);
        return !commands.empty();
    }

    void readLoop(AttemptKey key, Attempt& attempt, std::stop_token stop) {
        // Every read loop starts un-interrupted: the seek that interrupted the
        // previous one already spent its request.
        attempt.interruptRead = false;
        for (;;) {
            if (stop.stop_requested() || attempt.cancelled || attempt.closing || attempt.failed) return;
            // A queued seek/select/close is applied at this packet boundary
            // instead of waiting for the whole source to be read.
            if (hasPendingCommand()) return;
            Packet packet;
            const bool readOk = demuxer.readNext(packet);
        refreshIoStats();
            if (!readOk) {
                if (demuxer.errorClass() == DemuxError::Cancelled || attempt.cancelled) return;
                if (attempt.closing) return;
                if (demuxer.eof()) {
                    publishEndOfInput(key, attempt);
                } else {
                    const std::string grantReason = demuxer.grantFailureReason();
                    publishFailed(key, attempt,
                                  grantReason.empty()
                                      ? "read failed: " + demuxer.error()
                                      : "read failed: " + grantReason);
                }
                return;
            }
            // A packet is counted as read only once its outcome is known, so the
            // ledger balances at every instant, not just at quiescence: a
            // snapshot taken while one packet is in flight must not show it as
            // read-but-unaccounted.
            if (packet.kind == StreamKind::Subtitle) {
                // Cues are decoded where they are rendered, so they never cross
                // the A/V handoff: the selected track goes to the subtitle lane
                // and an unselected one is filtered like any other stream.
                if (packet.streamIndex == currentSubtitleStream()) {
                    retainSubtitle(packet);
                    pushSubtitle(std::move(packet));
                    ++subtitlePacketsPushed;
                } else {
                    // Not extracted (yet): kept for the selection that may come,
                    // because the read loop runs ahead of the picture. It still
                    // never crossed the A/V handoff, so the ledger counts it as
                    // filtered.
                    retainSubtitle(packet);
                    ++packetsFiltered;
                }
                ++subtitleProduced;
                ++packetsRead;
                continue;
            }
            if (!isSelected(packet)) {
                ++packetsFiltered;
                ++packetsRead;
                continue;
            }
            if (packet.kind == StreamKind::Video && converter && converter->active()) {
                Packet converted;
                if (cfg.failConversion || !converter->convert(packet, converted)) {
                    // Never hand AVCC bytes to a consumer that expects Annex-B.
                    ++packetsFailed;
                    ++packetsRead;
                    publishFailed(key, attempt, "bitstream conversion failed for stream " +
                                                    std::to_string(packet.streamIndex));
                    return;
                }
                packet = std::move(converted);
                ++packetsConverted;
            }
            if (packet.kind == StreamKind::Audio && audioTranscoder && audioTranscoder->active()) {
                std::vector<Packet> transcoded;
                if (!audioTranscoder->transcode(packet, transcoded)) {
                    ++packetsFailed;
                    ++packetsRead;
                    publishFailed(key, attempt,
                                  "audio transcode failed for stream " +
                                      std::to_string(packet.streamIndex));
                    return;
                }
                if (transcoded.empty()) {
                    ++packetsFiltered;
                    ++packetsRead;
                    continue;
                }
                bool pushedAny = false;
                for (Packet& tcPkt : transcoded) {
                    const size_t tcBytes = tcPkt.size();
                    if (tcBytes > cfg.limits.maxBytes) {
                        ++packetsFailed;
                        ++packetsRead;
                        publishFailed(key, attempt,
                                      "packet of " + std::to_string(tcBytes) +
                                          " bytes exceeds the handoff byte budget");
                        return;
                    }
                    IoPacket out;
                    out.key = key;
                    out.packet = std::move(tcPkt);
                    out.packet.seq = ++sequence;
                    if (!handoff.pushPacket(std::move(out))) {
                        ++packetsRefused;
                        ++packetsRead;
                        return;
                    }
                    bytesPushed += tcBytes;
                    lastPushed = sequence;
                    pushedAny = true;
                }
                if (pushedAny) ++packetsPushed;
                ++packetsRead;
                continue;
            }
            if (packet.kind == StreamKind::Audio && activeAdtsAudio) {
                maybePrependAdts(*activeAdtsAudio, packet);
            }
            const size_t bytes = packet.size();
            // A packet above the handoff byte budget would wait forever inside
            // pushPacket, so it is a failure instead of a stall.
            if (bytes > cfg.limits.maxBytes) {
                ++packetsFailed;
                ++packetsRead;
                publishFailed(key, attempt, "packet of " + std::to_string(bytes) +
                                               " bytes exceeds the handoff byte budget");
                return;
            }
            IoPacket out;
            out.key = key;
            out.packet = std::move(packet);
            out.packet.seq = ++sequence;
            if (!handoff.pushPacket(std::move(out))) {
                // Refused because the attempt was superseded, cancelled,
                // closing, or its identity advanced; the evidence belongs to
                // settle()/the new segment.
                ++packetsRefused;
                ++packetsRead;
                return;
            }
            ++packetsPushed;
            ++packetsRead;
            bytesPushed += bytes;
            lastPushed = sequence;
        }
    }

    void publishEndOfInput(AttemptKey key, const Attempt& attempt) {
        // Every read packet was pushed or counted above, so the watermark is
        // the honest last sequence and the demuxer is drained.
        {
            // The subtitle lane has its own end: it is reported next to the
            // lane, never as part of the A/V watermark below.
            std::lock_guard<std::mutex> lock(subtitleMutex);
            subtitleEndOfInput = true;
        }
        IoEvent event;
        event.kind = IoEvent::Kind::EndOfInput;
        event.key = key;
        event.lastSequence = lastPushed;
        publishControl(event);
    }

    void publishFailed(AttemptKey key, Attempt& attempt, const std::string& reason) {
        platform::crash::logError("media_io_failed", reason);
        attempt.failed = true;
        reading = false;
        IoEvent event;
        event.kind = IoEvent::Kind::Failed;
        event.key = key;
        event.error = reason;
        publishControl(event);
    }

    void publishControl(const IoEvent& event) {
        // Control evidence never expires: the handoff parks this thread until the
        // consumer makes room and refuses only once the attempt is dead.
        if (!handoff.pushControl(event)) ++controlsDropped;
    }

    bool needsSettleLocked() const {
        // A close is owed by every attempt that asked for one, not only the
        // current one: a superseded attempt still proves its own reclamation.
        for (const std::shared_ptr<Attempt>& attempt : attempts)
            if (attempt->closing && !attempt->closeSettled) return true;
        return current && current->cancelled && !current->cancelSettled;
    }

    // Publishes the evidence and reclamation a cancel/close request owes, once
    // per attempt. Both arrive without a command: cancel()/close() wake this
    // thread, the read loop returns and this settles it.
    void settle() {
        std::vector<std::shared_ptr<Attempt>> owed;
        {
            std::lock_guard<std::mutex> lock(mutex);
            for (const std::shared_ptr<Attempt>& attempt : attempts)
                if (attempt->closing && !attempt->closeSettled) owed.push_back(attempt);
        }
        // Reclamation belongs to the attempt that owns the resources, whatever
        // attempt is current now. This runs on the worker thread between
        // commands, so none of the attempt's in-flight work is still running:
        // the acknowledgement cannot precede actual closure.
        for (const std::shared_ptr<Attempt>& attempt : owed) reclaim(*attempt);

        std::shared_ptr<Attempt> live;
        AttemptKey liveKey;
        {
            std::lock_guard<std::mutex> lock(mutex);
            live = current;
            if (live) liveKey = live->key;
        }
        if (!live) return;
        if (!live->cancelled || live->cancelSettled.exchange(true)) return;
        // A failed or already closed attempt has its terminal evidence; settling
        // the cancellation without a second event is what keeps this thread from
        // spinning on a predicate that would otherwise stay true forever.
        if (live->failed || live->closing) return;
        reading = false;
        IoEvent event;
        event.kind = IoEvent::Kind::Cancelled;
        event.key = liveKey;
        event.error = "cancelled by request";
        publishControl(event);
    }

    void reclaim(Attempt& attempt) {
        if (attempt.closeSettled.exchange(true)) return;
        AttemptKey key;
        {
            std::lock_guard<std::mutex> lock(mutex);
            key = attempt.closeKey;
        }
        // Only the attempt that owns the demuxer may stop the read loop and
        // release the producer: reclaiming a superseded attempt must leave the
        // attempt that is reading now untouched.
        if (owner && owner.get() == &attempt) {
            reading = false;
            {
                std::lock_guard<std::mutex> lifeLock(liveIoMutex);
                demuxer.close();
            }
            refreshIoStats();
            converter.reset();
            owner.reset();
        }
        {
            // The retained cues belong to the attempt the subtitle lane was
            // opened for: a superseded attempt's reclamation discards nothing
            // of the current one's delivery.
            std::lock_guard<std::mutex> lock(subtitleMutex);
            if (subtitleKey.session == key.session) {
                subtitleEndOfInput = true;
                subtitleStaleDropped += subtitleLane.size() + subtitleBacklogCount;
                subtitleLane.clear();
                subtitleBytes = 0;
                subtitleBacklog.clear();
                subtitleBacklogBytes = 0;
                subtitleBacklogCount = 0;
            }
        }
        IoEvent event;
        event.kind = IoEvent::Kind::Closed;
        event.key = key;
        event.error = "closed by request";
        publishControl(event);
        handoff.acknowledgeClosed(key);
        // Retired: a later close for this session has nothing left to reclaim.
        std::lock_guard<std::mutex> lock(mutex);
        std::erase_if(attempts, [&](const std::shared_ptr<Attempt>& held) {
            return held.get() == &attempt;
        });
    }

    Config cfg;
    IoHandoff handoff;
    mutable std::mutex mutex;
    std::condition_variable commandCv;
    std::deque<Command> commands;
    // Every attempt that is still reachable for a close acknowledgement, oldest
    // first, bounded by kMaxAttempts.
    std::deque<std::shared_ptr<Attempt>> attempts;
    std::shared_ptr<Attempt> current;
    bool stopping = false;

    // Worker-thread state: the demuxer and its AVIO for the attempt's whole
    // lifetime, the attempt's conversion and its packet cursor.
    Demuxer demuxer;
    // Snapshot of the current attempt's transport counters. The worker refreshes
    // it after open/read/seek, so a frame-thread poll never touches the demuxer
    // the worker may be closing.
    mutable std::mutex liveIoMutex;
    std::mutex ioStatsMutex;
    std::optional<RangeAvio::Stats> ioStatsSnapshot;

    void refreshIoStats() {
        std::optional<RangeAvio::Stats> snapshot = demuxer.ioStats();
        std::lock_guard<std::mutex> lock(ioStatsMutex);
        ioStatsSnapshot = std::move(snapshot);
    }
    std::unique_ptr<AnnexBConverter> converter;
    std::unique_ptr<AudioTranscoder> audioTranscoder;
    std::optional<StreamInfo> activeAdtsAudio;
    // The attempt whose resources the demuxer currently holds. Only this thread
    // opens and closes it.
    std::shared_ptr<Attempt> owner;
    IoSelection selection;
    bool reading = false;
    uint64_t sequence = 0;
    uint64_t lastPushed = 0;

    // Subtitle lane: written by the worker thread, read by the subtitle
    // consumer, always under its own mutex so neither waits for the other.
    // `streams` is the probed inventory the caller-side admission reads.
    std::vector<StreamInfo> streams;
    struct TrackBacklog {
        std::deque<Packet> packets;
        size_t bytes = 0;
    };
    mutable std::mutex subtitleMutex;
    SubtitleKey subtitleKey;
    int subtitleStream = -1;
    bool subtitleEndOfInput = false;
    uint64_t subtitleSequence = 0;
    size_t subtitleBytes = 0;
    uint64_t subtitleProduced = 0;
    uint64_t subtitleDropped = 0;
    uint64_t subtitleStaleDropped = 0;
    uint64_t subtitleBacklogDropped = 0;
    size_t subtitleBacklogBytes = 0;
    size_t subtitleBacklogCount = 0;
    std::deque<IoSubtitlePacket> subtitleLane;
    std::unordered_map<int, TrackBacklog> subtitleBacklog;
    std::atomic<uint64_t> packetsRead{0};
    std::atomic<uint64_t> packetsPushed{0};
    std::atomic<uint64_t> packetsFiltered{0};
    std::atomic<uint64_t> packetsRefused{0};
    std::atomic<uint64_t> packetsFailed{0};
    std::atomic<uint64_t> packetsConverted{0};
    std::atomic<uint64_t> bytesPushed{0};
    std::atomic<uint64_t> staleDropped{0};
    std::atomic<uint64_t> controlsDropped{0};
    std::atomic<uint64_t> subtitlePacketsPushed{0};

    std::atomic<bool> exited{false};
    // Declared last so it is destroyed first: the thread must be joined before
    // the handoff and the demuxer it touches are gone.
    std::jthread thread;
};

MediaIoWorker::MediaIoWorker() : MediaIoWorker(Config{}) {}

MediaIoWorker::MediaIoWorker(Config config) : impl_(std::make_unique<Impl>(std::move(config))) {}

MediaIoWorker::~MediaIoWorker() = default;

bool MediaIoWorker::open(AttemptKey key, std::string resource) {
    return openWithOptions(key, std::move(resource), MediaOpenOptions{});
}

bool MediaIoWorker::openWithOptions(AttemptKey key, std::string resource,
                                    const MediaOpenOptions& options) {
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->stopping) return false;
        // One session is one opened attempt: a reopen is a new session and a
        // session that was already opened (or already acknowledged closed) is
        // never adopted twice, so a stale command cannot revive it. A session
        // closed before it was opened is consumed the same way.
        for (const std::shared_ptr<Impl::Attempt>& attempt : impl_->attempts)
            if (attempt->key.session == key.session) return false;
        if (impl_->handoff.closed(key)) return false;
        if (impl_->current) {
            // A superseded attempt keeps its identity: it is cancelled here, but
            // a close request for it still has to settle.
            impl_->current->cancelled = true;
            impl_->current->stop.request_stop();
        }
        auto attempt = std::make_shared<Impl::Attempt>();
        attempt->key = key;
        impl_->attempts.push_back(attempt);
        impl_->current = attempt;
        impl_->pruneAttemptsLocked();
        // A new attempt invalidates the previous one's queued work. The handoff
        // adopts the new session before the producer can publish for it.
        impl_->commands.clear();
        Impl::Command command;
        command.kind = Impl::Command::Kind::Open;
        command.attempt = attempt;
        command.key = key;
        command.resource = std::move(resource);
        command.openOptions = options;
        impl_->commands.push_back(std::move(command));
        impl_->handoff.beginAttempt(key);
    }
    impl_->commandCv.notify_all();
    return true;
}

bool MediaIoWorker::prepare(AttemptKey key, IoSelection selection) {
    return impl_->admit(Impl::Command::Kind::Prepare, key, selection, 0);
}

bool MediaIoWorker::seek(AttemptKey key, int64_t targetNs) {
    return impl_->admit(Impl::Command::Kind::Seek, key, IoSelection{}, targetNs);
}

bool MediaIoWorker::select(AttemptKey key, IoSelection selection) {
    return impl_->admit(Impl::Command::Kind::Select, key, selection, 0);
}

bool MediaIoWorker::selectSubtitle(AttemptKey key, int streamIndex) {
    return impl_->admitSubtitle(key, streamIndex);
}

std::optional<IoSubtitlePacket> MediaIoWorker::pollSubtitlePacket() {
    std::lock_guard<std::mutex> lock(impl_->subtitleMutex);
    if (impl_->subtitleLane.empty()) return std::nullopt;
    IoSubtitlePacket out = std::move(impl_->subtitleLane.front());
    impl_->subtitleLane.pop_front();
    impl_->subtitleBytes -= out.packet.size();
    return out;
}

SubtitleIoState MediaIoWorker::subtitleState() const {
    std::lock_guard<std::mutex> lock(impl_->subtitleMutex);
    SubtitleIoState out;
    out.key = impl_->subtitleKey;
    out.streamIndex = impl_->subtitleStream;
    out.endOfInput = impl_->subtitleEndOfInput;
    out.lastSequence = impl_->subtitleSequence;
    out.dropped = impl_->subtitleDropped + impl_->subtitleStaleDropped +
                  impl_->subtitleBacklogDropped;
    out.produced = impl_->subtitleProduced;
    out.stale = impl_->subtitleStaleDropped;
    return out;
}

std::optional<RangeAvio::Stats> MediaIoWorker::ioStats() const {
    if (impl_->liveIoMutex.try_lock()) {
        std::lock_guard<std::mutex> lifeLock(impl_->liveIoMutex, std::adopt_lock);
        if (auto live = impl_->demuxer.ioStats()) return live;
    }
    std::lock_guard<std::mutex> lock(impl_->ioStatsMutex);
    return impl_->ioStatsSnapshot;
}

std::optional<IoEvent> MediaIoWorker::pollControl() {
    for (;;) {
        std::optional<IoEvent> event = impl_->handoff.pollControl();
        if (!event) return std::nullopt;
        // Consumer boundary: evidence that belongs to another segment or
        // revision is dropped rather than delivered as the current one's.
        if (impl_->isCurrent(event->key)) return event;
        impl_->staleDropped.fetch_add(1);
    }
}

std::optional<IoPacket> MediaIoWorker::pollPacket(StreamKind kind) {
    for (;;) {
        std::optional<IoPacket> packet = impl_->handoff.pollPacket(kind);
        if (!packet) return std::nullopt;
        if (impl_->isCurrent(packet->key)) return packet;
        impl_->staleDropped.fetch_add(1);
    }
}

void MediaIoWorker::cancel(AttemptKey key) noexcept {
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (std::shared_ptr<Impl::Attempt> attempt = impl_->findLocked(key)) {
            attempt->cancelled = true;
            attempt->stop.request_stop();
        }
    }
    {
        // The cues belong to the attempt that owns the subtitle lane: cancelling
        // an obsolete key must leave the current attempt's delivery intact.
        std::lock_guard<std::mutex> lock(impl_->subtitleMutex);
        if (impl_->subtitleKey.session == key.session) {
            impl_->subtitleStaleDropped +=
                impl_->subtitleLane.size() + impl_->subtitleBacklogCount;
            impl_->subtitleLane.clear();
            impl_->subtitleBytes = 0;
            impl_->subtitleBacklog.clear();
            impl_->subtitleBacklogBytes = 0;
            impl_->subtitleBacklogCount = 0;
        }
    }
    impl_->handoff.cancel(key);
    impl_->commandCv.notify_all();
}

void MediaIoWorker::close(AttemptKey key) noexcept {
    bool known = false;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (std::shared_ptr<Impl::Attempt> attempt = impl_->findLocked(key)) {
            known = true;
            if (!attempt->closing) {
                attempt->closing = true;
                attempt->closeKey = key;
            }
            attempt->stop.request_stop();
        }
    }
    if (!known) {
        // No resources were ever opened for this session, so reclamation is
        // already true and saying so is not a fabricated success.
        impl_->handoff.acknowledgeClosed(key);
        return;
    }
    impl_->handoff.requestClose(key);
    impl_->commandCv.notify_all();
}

bool MediaIoWorker::waitClosed(AttemptKey key, std::chrono::milliseconds timeout) {
    return impl_->handoff.waitClosed(key, timeout);
}

bool MediaIoWorker::closed(AttemptKey key) const { return impl_->handoff.closed(key); }

void MediaIoWorker::requestStop() noexcept {
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->stopping && !impl_->thread.joinable()) return;
        impl_->stopping = true;
        impl_->commands.clear();
        for (const std::shared_ptr<Impl::Attempt>& attempt : impl_->attempts) {
            attempt->cancelled = true;
            attempt->stop.request_stop();
        }
    }
    impl_->handoff.cancel(impl_->currentKey());
    impl_->thread.request_stop();
    impl_->commandCv.notify_all();
}

bool MediaIoWorker::stopped() const { return impl_->exited.load(); }

bool MediaIoWorker::joinIfStopped() {
    if (!impl_->exited.load()) return false;
    if (impl_->thread.joinable()) impl_->thread.join();
    return true;
}

MediaIoWorker::Stats MediaIoWorker::stats() const {
    Stats out;
    out.packetsRead = impl_->packetsRead.load();
    out.packetsPushed = impl_->packetsPushed.load();
    out.packetsFiltered = impl_->packetsFiltered.load();
    out.packetsRefused = impl_->packetsRefused.load();
    out.packetsFailed = impl_->packetsFailed.load();
    out.packetsConverted = impl_->packetsConverted.load();
    out.bytesPushed = impl_->bytesPushed.load();
    out.staleDropped = impl_->staleDropped.load();
    out.controlsDropped = impl_->controlsDropped.load();
    out.subtitlePacketsPushed = impl_->subtitlePacketsPushed.load();
    {
        std::lock_guard<std::mutex> lock(impl_->subtitleMutex);
        out.subtitleDropped = impl_->subtitleDropped;
        out.subtitleStaleDropped = impl_->subtitleStaleDropped;
        out.subtitleBacklogDropped = impl_->subtitleBacklogDropped;
    }
    return out;
}

} // namespace player
