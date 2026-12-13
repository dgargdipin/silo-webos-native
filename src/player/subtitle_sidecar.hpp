#pragma once

#include <optional>
#include <string>
#include <vector>

#include "player/subtitle_compositor.hpp" // SubtitleError
#include "player/subtitle_decoder.hpp"    // SubtitleTextChunk

namespace player {

// Bounds on what an external subtitle file may ask for. A file that exceeds
// them is classified, never truncated into cues that would play wrongly.
struct SidecarLimits {
    size_t maxFileBytes = 4u * 1024u * 1024u;
    size_t maxCues = 8192;
};

// The cue history parsed from an external subtitle file, in the format the
// compositor feeds libass (`ass_process_chunk`, milliseconds).
struct SubtitleSidecar {
    std::string path;
    std::vector<SubtitleTextChunk> cues;
};

// Same name as the media file, subtitle extension: the one convention this
// player supports instead of guessing subtitle providers.
std::optional<std::string> findSubtitleSidecar(const std::string& mediaPath);

// Parses an SRT document. The cue text is converted to ASS dialogue text
// (newlines to \N, the three common inline tags to override tags), so the
// presentation is libass's, not a plain-text imitation of it.
bool loadSrtSidecar(const std::string& path, SubtitleSidecar& out, SubtitleError& error,
                    std::string& detail, const SidecarLimits& limits = {});

// Parses SRT text already in memory (`path` is recorded for evidence).
bool parseSrt(const std::string& text, const std::string& path, SubtitleSidecar& out,
              SubtitleError& error, std::string& detail, const SidecarLimits& limits = {});

} // namespace player
