#include "player/subtitle_compositor.hpp"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <utility>

#ifdef SILO_HAVE_LIBASS
#include <ass/ass.h>
#endif

namespace player {
namespace {

// A cue above this cannot be a subtitle line; refusing it keeps libass from
// growing an unbounded event from malformed input.
constexpr size_t kMaxTextChunkBytes = 64u * 1024u;

// Source-over of one straight-alpha pixel onto the composed canvas.
void blendPixel(uint8_t* dst, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (a == 0) return;
    const int sa = a;
    const int da = dst[3];
    const int outA = sa + da * (255 - sa) / 255;
    if (outA <= 0) {
        dst[0] = dst[1] = dst[2] = dst[3] = 0;
        return;
    }
    const int dstWeight = da * (255 - sa) / 255;
    dst[0] = (uint8_t)((r * sa + dst[0] * dstWeight) / outA);
    dst[1] = (uint8_t)((g * sa + dst[1] * dstWeight) / outA);
    dst[2] = (uint8_t)((b * sa + dst[2] * dstWeight) / outA);
    dst[3] = (uint8_t)outA;
}

struct Layer {
    int x = 0, y = 0, w = 0, h = 0;
    const uint8_t* rgba = nullptr; // srcW*srcH*4, straight alpha
    int srcW = 0, srcH = 0;        // pixels the layer carries
};

#ifdef SILO_HAVE_LIBASS
// libass says a family could not be resolved through its logger, not through a
// return code: that message is the only place the reason exists, so it is kept.
struct FontFailures {
    bool missing = false;
};
void onAssMessage(int, const char* fmt, va_list args, void* data) {
    auto* failures = static_cast<FontFailures*>(data);
    if (!fmt || failures->missing) return;
    char text[192];
    if (std::vsnprintf(text, sizeof text, fmt, args) <= 0) return;
    if (std::strncmp(text, "fontselect: failed", 18) == 0) failures->missing = true;
}
#endif

} // namespace

const char* subtitleErrorName(SubtitleError error) {
    switch (error) {
    case SubtitleError::None: return "none";
    case SubtitleError::NoStream: return "no_stream";
    case SubtitleError::NoDecoder: return "no_decoder";
    case SubtitleError::NoFont: return "no_font";
    case SubtitleError::Oversized: return "oversized";
    case SubtitleError::Malformed: return "malformed";
    case SubtitleError::DecoderFailed: return "decoder_failed";
    case SubtitleError::RenderFailed: return "render_failed";
    }
    return "unknown";
}

struct SubtitleCompositor::Impl {
#ifdef SILO_HAVE_LIBASS
    ASS_Library* library = nullptr;
    ASS_Renderer* renderer = nullptr;
    ASS_Track* track = nullptr;
    FontFailures fontFailures;
    bool fontsConfigured = false;
    bool headerSeen = false;
#endif
};

SubtitleCompositor::SubtitleCompositor() : impl_(std::make_unique<Impl>()) {}

SubtitleCompositor::~SubtitleCompositor() { close(); }

SubtitleCompositor::SubtitleCompositor(SubtitleCompositor&& other) noexcept
    : impl_(std::move(other.impl_)), cfg_(std::move(other.cfg_)),
      bitmapCues_(std::move(other.bitmapCues_)), textSpans_(std::move(other.textSpans_)),
      owned_(std::move(other.owned_)), renderSerial_(other.renderSerial_), open_(other.open_),
      controls_(other.controls_), authoredStyle_(other.authoredStyle_),
      builtInStyle_(other.builtInStyle_), textChunks_(std::move(other.textChunks_)) {
    other.impl_ = std::make_unique<Impl>();
    other.open_ = false;
    other.renderSerial_ = 0;
    other.authoredStyle_ = false;
    other.builtInStyle_ = false;
    other.textChunks_.clear();
}

SubtitleCompositor& SubtitleCompositor::operator=(SubtitleCompositor&& other) noexcept {
    if (this == &other) return *this;
    close();
    impl_ = std::move(other.impl_);
    cfg_ = std::move(other.cfg_);
    bitmapCues_ = std::move(other.bitmapCues_);
    textSpans_ = std::move(other.textSpans_);
    owned_ = std::move(other.owned_);
    renderSerial_ = other.renderSerial_;
    open_ = other.open_;
    controls_ = other.controls_;
    authoredStyle_ = other.authoredStyle_;
    builtInStyle_ = other.builtInStyle_;
    textChunks_ = std::move(other.textChunks_);
    other.impl_ = std::make_unique<Impl>();
    other.open_ = false;
    other.renderSerial_ = 0;
    other.authoredStyle_ = false;
    other.builtInStyle_ = false;
    other.textChunks_.clear();
    return *this;
}

void SubtitleCompositor::close() {
#ifdef SILO_HAVE_LIBASS
    if (impl_->track) ass_free_track(impl_->track);
    if (impl_->renderer) ass_renderer_done(impl_->renderer);
    if (impl_->library) ass_library_done(impl_->library);
    impl_->track = nullptr;
    impl_->renderer = nullptr;
    impl_->library = nullptr;
    impl_->fontsConfigured = false;
    impl_->headerSeen = false;
    impl_->fontFailures.missing = false;
#endif
    bitmapCues_.clear();
    textSpans_.clear();
    textChunks_.clear();
    owned_.clear();
    renderSerial_ = 0;
    open_ = false;
    authoredStyle_ = false;
    builtInStyle_ = false;
}

bool SubtitleCompositor::isOpen() const { return open_; }

bool SubtitleCompositor::fontFailed() const {
#ifdef SILO_HAVE_LIBASS
    return impl_->fontFailures.missing;
#else
    return false;
#endif
}

size_t SubtitleCompositor::activeCues(int64_t presentationNs) const {
    const int64_t nowMs = presentationNs / 1000000 - controls_.delayMs;
    size_t active = 0;
    for (const auto& span : textSpans_)
        if (nowMs >= span.first && nowMs < span.second) ++active;
    for (const SubtitleBitmapRect& cue : bitmapCues_)
        if (nowMs >= cue.startMs && nowMs < cue.startMs + cue.durationMs) ++active;
    return active;
}

bool SubtitleCompositor::open(const Config& cfg, SubtitleError& error, std::string& detail) {
    close();
    cfg_ = cfg;
    if (cfg_.canvasWidth <= 0 || cfg_.canvasHeight <= 0 || cfg_.sourceWidth <= 0 ||
        cfg_.sourceHeight <= 0) {
        error = SubtitleError::Malformed;
        detail = "subtitle canvas has no usable size";
        return false;
    }
#ifdef SILO_HAVE_LIBASS
    impl_->library = ass_library_init();
    if (!impl_->library) {
        error = SubtitleError::NoDecoder;
        detail = "libass library could not be initialized";
        return false;
    }
    // Fonts embedded in the script itself are part of its styling.
    ass_set_extract_fonts(impl_->library, 1);
    ass_set_message_cb(impl_->library, onAssMessage, &impl_->fontFailures);
    impl_->renderer = ass_renderer_init(impl_->library);
    if (!impl_->renderer) {
        error = SubtitleError::NoDecoder;
        detail = "libass renderer could not be initialized";
        return false;
    }
    ass_set_frame_size(impl_->renderer, cfg_.canvasWidth, cfg_.canvasHeight);
    ass_set_storage_size(impl_->renderer, cfg_.canvasWidth, cfg_.canvasHeight);
    ass_set_pixel_aspect(impl_->renderer, 1.0);
    ass_set_margins(impl_->renderer, 0, 0, 0, 0);
    ass_set_use_margins(impl_->renderer, 0);
    impl_->track = ass_new_track(impl_->library);
    if (!impl_->track) {
        error = SubtitleError::NoDecoder;
        detail = "libass track could not be created";
        return false;
    }
#endif
    open_ = true;
    error = SubtitleError::None;
    detail.clear();
    return true;
}

void SubtitleCompositor::addFont(const std::string& name, const std::string& data) {
#ifdef SILO_HAVE_LIBASS
    if (!impl_->library || data.empty()) return;
    if (impl_->fontsConfigured) return; // lookup is already configured
    ass_add_font(impl_->library, name.c_str(), data.data(), (int)data.size());
#else
    (void)name;
    (void)data;
#endif
}

#ifdef SILO_HAVE_LIBASS
namespace {
// Font lookup is configured once, after the attachments are known: the device
// runs with HOME unwritable, so the fontconfig provider is disabled and the
// renderer uses the attachments plus the bundled face only.
void configureFonts(ASS_Renderer* renderer, const std::string& family) {
    ass_set_fonts(renderer, nullptr, family.c_str(), ASS_FONTPROVIDER_NONE, nullptr, 0);
}
} // namespace
#endif

bool SubtitleCompositor::useDefaultStyle(SubtitleError& error, std::string& detail) {
#ifdef SILO_HAVE_LIBASS
    if (!open_ || !impl_->track) {
        error = SubtitleError::NoDecoder;
        detail = "no libass track for a text cue";
        return false;
    }
    if (impl_->headerSeen) return true;
    const int size = std::max(16, cfg_.canvasHeight * controls_.sizePx() / 1080);
    int alignment = 2;
    // Broadcast/Apple TV safe bottom margin (56 px at 1080p) instead of 20 px
    // which pinned captions ~5 px above the bottom edge of the panel.
    int marginV = std::max(24, cfg_.canvasHeight * 56 / 1080);
    switch (controls_.offset) {
        case SubtitleOffset::Bottom: alignment = 2; break;
        case SubtitleOffset::LowerThird:
            alignment = 2;
            marginV = std::max(20, cfg_.canvasHeight * 220 / 1080);
            break;
        case SubtitleOffset::Top:
            alignment = 8;
            marginV = std::max(20, cfg_.canvasHeight * 60 / 1080);
            break;
    }
    int borderStyle = 1;
    int outline = 2;
    int shadow = 2;
    std::string backColour = "&H80000000";
    switch (controls_.background) {
        case SubtitleBackground::Box:
            borderStyle = 3;
            outline = 6;
            shadow = 0;
            backColour = "&H80000000";
            break;
        case SubtitleBackground::Shadow:
            borderStyle = 1;
            outline = 2;
            shadow = 2;
            backColour = "&H80000000";
            break;
        case SubtitleBackground::None:
            borderStyle = 1;
            outline = 0;
            shadow = 0;
            backColour = "&HFF000000";
            break;
    }
    std::string header =
        "[Script Info]\nScriptType: v4.00+\nPlayResX: " + std::to_string(cfg_.canvasWidth) +
        "\nPlayResY: " + std::to_string(cfg_.canvasHeight) +
        "\n\n[V4+ Styles]\nFormat: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, "
        "OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, ScaleY, "
        "Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, MarginL, MarginR, MarginV, "
        "Encoding\nStyle: Default," + cfg_.defaultFontFamily + "," + std::to_string(size) +
        ",&H00FFFFFF,&H000000FF,&H00000000," + backColour +
        ",0,0,0,0,100,100,0,0," + std::to_string(borderStyle) + "," + std::to_string(outline) +
        "," + std::to_string(shadow) + "," + std::to_string(alignment) + ",10,10," +
        std::to_string(marginV) +
        ",1\n\n[Events]\nFormat: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, "
        "Effect, Text\n";
    ass_process_codec_private(impl_->track, header.data(), (int)header.size());
    impl_->headerSeen = true;
    builtInStyle_ = true;
    authoredStyle_ = false;
    error = SubtitleError::None;
    detail.clear();
    return true;
#else
    error = SubtitleError::NoDecoder;
    detail = "built without libass: styled text cues cannot be rendered";
    return false;
#endif
}

bool SubtitleCompositor::processCodecPrivate(const std::vector<uint8_t>& data, SubtitleError& error,
                                            std::string& detail) {
    if (data.empty()) {
        error = SubtitleError::Malformed;
        detail = "empty subtitle header";
        return false;
    }
    if (data.size() > kMaxTextChunkBytes) {
        error = SubtitleError::Oversized;
        detail = "subtitle header is " + std::to_string(data.size()) + " bytes";
        return false;
    }
    const std::string header(reinterpret_cast<const char*>(data.data()), data.size());
    // libass ignores a header it cannot parse without saying so, which would
    // leave every cue unstyled and silent. A subtitle header must declare its
    // script section, and that is what is checked here.
    if (header.find("[Script Info]") == std::string::npos) {
        error = SubtitleError::Malformed;
        detail = "subtitle header has no [Script Info] section";
        return false;
    }
#ifdef SILO_HAVE_LIBASS
    if (!open_ || !impl_->track) {
        error = SubtitleError::NoDecoder;
        detail = "no libass track for a text stream";
        return false;
    }
    ass_process_codec_private(impl_->track, const_cast<char*>(header.data()), (int)header.size());
    impl_->headerSeen = true;
    authoredStyle_ = true;
    builtInStyle_ = false;
#endif
    error = SubtitleError::None;
    detail.clear();
    return true;
}

bool SubtitleCompositor::addTextChunk(const SubtitleTextChunk& chunk, SubtitleError& error,
                                     std::string& detail) {
    if (chunk.ass.empty() || chunk.ass.size() > kMaxTextChunkBytes || chunk.startMs < 0 ||
        chunk.durationMs < 0) {
        error = chunk.ass.size() > kMaxTextChunkBytes ? SubtitleError::Oversized
                                                      : SubtitleError::Malformed;
        detail = "text cue of " + std::to_string(chunk.ass.size()) + " bytes at " +
                 std::to_string(chunk.startMs) + " ms for " + std::to_string(chunk.durationMs) +
                 " ms";
        return false;
    }
    if (!open_) {
        error = SubtitleError::NoDecoder;
        detail = "compositor is not open";
        return false;
    }
#ifdef SILO_HAVE_LIBASS
    if (!useDefaultStyle(error, detail)) return false;
    ass_process_chunk(impl_->track, chunk.ass.data(), (int)chunk.ass.size(), chunk.startMs,
                      chunk.durationMs);
    textChunks_.push_back(chunk);
    textSpans_.emplace_back(chunk.startMs, chunk.startMs + chunk.durationMs);
#endif
    error = SubtitleError::None;
    detail.clear();
    return true;
}

bool SubtitleCompositor::addBitmapCue(const SubtitleBitmapRect& cue, SubtitleError& error,
                                     std::string& detail) {
    error = SubtitleError::None;
    detail.clear();
    if (cue.w <= 0 || cue.h <= 0) {
        error = SubtitleError::Malformed;
        detail = "bitmap cue without a size";
        return false;
    }
    const int srcW = cue.sourceWidth > 0 ? cue.sourceWidth : cfg_.sourceWidth;
    const int srcH = cue.sourceHeight > 0 ? cue.sourceHeight : cfg_.sourceHeight;
    if (cue.w > srcW * 4 || cue.h > srcH * 4) {
        error = SubtitleError::Oversized;
        detail = "bitmap cue " + std::to_string(cue.w) + "x" + std::to_string(cue.h) +
                 " is larger than the subtitle canvas";
        return false;
    }
    const size_t expected = (size_t)cue.w * (size_t)cue.h * 4u;
    if (cue.rgba.size() != expected) {
        error = SubtitleError::Malformed;
        detail = "bitmap cue " + std::to_string(cue.w) + "x" + std::to_string(cue.h) + " with " +
                 std::to_string(cue.rgba.size()) + " bytes";
        return false;
    }
    if (bitmapCues_.size() >= cfg_.maxBitmapCues) bitmapCues_.erase(bitmapCues_.begin());
    bitmapCues_.push_back(cue);
    return true;
}

void SubtitleCompositor::endBitmapCuesAt(int64_t endMs) {
    for (SubtitleBitmapRect& cue : bitmapCues_) {
        if (cue.startMs < endMs && cue.startMs + cue.durationMs > endMs) {
            cue.durationMs = endMs - cue.startMs;
        }
    }
}

void SubtitleCompositor::flush() {
#ifdef SILO_HAVE_LIBASS
    if (impl_->track) ass_flush_events(impl_->track);
#endif
    bitmapCues_.clear();
    textSpans_.clear();
    textChunks_.clear();
}

void SubtitleCompositor::setControls(const SubtitleControls& controls) {
    SubtitleControls next = controls;
    next.normalize();
    if (next == controls_) return;
    const bool styleChanged = next.sizeIndex != controls_.sizeIndex ||
                              next.offset != controls_.offset ||
                              next.background != controls_.background;
    controls_ = next;
    if (!open_ || !builtInStyle_ || authoredStyle_ || !styleChanged) return;
#ifdef SILO_HAVE_LIBASS
    if (!impl_->track || !impl_->library) return;
    ass_free_track(impl_->track);
    impl_->track = ass_new_track(impl_->library);
    impl_->headerSeen = false;
    if (!impl_->track) return;
    textSpans_.clear();
    SubtitleError error = SubtitleError::None;
    std::string detail;
    if (!useDefaultStyle(error, detail)) return;
    for (const SubtitleTextChunk& chunk : textChunks_) {
        ass_process_chunk(impl_->track, chunk.ass.data(), (int)chunk.ass.size(), chunk.startMs,
                          chunk.durationMs);
        textSpans_.emplace_back(chunk.startMs, chunk.startMs + chunk.durationMs);
    }
#endif
}

SubtitleFrame SubtitleCompositor::render(int64_t presentationNs) {
    SubtitleFrame frame;
    // Only a picture composed for a cue in progress is a render: the serial is
    // evidence of glyphs on screen, so asking between cues must not move it.
    frame.renderSerial = renderSerial_;
    owned_.clear();
    if (!open_) return frame;
    const int64_t nowMs = presentationNs / 1000000 - controls_.delayMs;

    std::vector<Layer> layers;
    int64_t cueStartMs = 0, cueEndMs = 0;
    bool visible = false;
    const auto noteSpan = [&](int64_t start, int64_t end) {
        cueStartMs = visible ? std::min(cueStartMs, start) : start;
        cueEndMs = visible ? std::max(cueEndMs, end) : end;
        visible = true;
    };
    // libass first (its own list is in composition order), then the bitmap
    // cues of an image stream, which never shares a track with text cues.
#ifdef SILO_HAVE_LIBASS
    if (impl_->renderer && impl_->track && !textSpans_.empty()) {
        if (!impl_->fontsConfigured) {
            configureFonts(impl_->renderer, cfg_.defaultFontFamily);
            impl_->fontsConfigured = true;
        }
        int changed = 0;
        ASS_Image* images = ass_render_frame(impl_->renderer, impl_->track, nowMs, &changed);
        bool anyImage = false;
        for (ASS_Image* image = images; image != nullptr; image = image->next) {
            if (!image->bitmap || image->w <= 0 || image->h <= 0) continue;
            Layer layer;
            layer.x = image->dst_x;
            layer.y = image->dst_y;
            layer.w = image->w;
            layer.h = image->h;
            layer.srcW = image->w;
            layer.srcH = image->h;
            // libass packs the colour as R,G,B in the high bytes and the
            // *inverted* alpha in the low byte (0 = opaque).
            const uint8_t r = (uint8_t)(image->color >> 24);
            const uint8_t g = (uint8_t)(image->color >> 16);
            const uint8_t b = (uint8_t)(image->color >> 8);
            const int colourAlpha = 255 - (int)(image->color & 0xFF);
            auto rgba = std::make_shared<std::vector<uint8_t>>((size_t)image->w * image->h * 4u);
            for (int y = 0; y < image->h; ++y)
                for (int x = 0; x < image->w; ++x) {
                    const uint8_t mask = image->bitmap[(size_t)y * image->stride + x];
                    uint8_t* px = rgba->data() + ((size_t)y * image->w + x) * 4u;
                    px[0] = r;
                    px[1] = g;
                    px[2] = b;
                    px[3] = (uint8_t)((int)mask * colourAlpha / 255);
                }
            // The renderer's bitmaps are only valid until the next frame, so the
            // composed copy is taken here.
            owned_.push_back(std::move(rgba));
            layer.rgba = owned_.back()->data();
            layers.push_back(layer);
            anyImage = true;
        }
        // A cue with no visible glyph at this time contributes no span: the
        // span reported is the one the picture actually shows.
        if (anyImage)
            for (const auto& span : textSpans_)
                if (nowMs >= span.first && nowMs < span.second)
                    noteSpan(span.first + controls_.delayMs, span.second + controls_.delayMs);
    }
#endif
    for (const SubtitleBitmapRect& cue : bitmapCues_) {
        if (nowMs < cue.startMs || nowMs >= cue.startMs + cue.durationMs) continue;
        const int srcW = cue.sourceWidth > 0 ? cue.sourceWidth : cfg_.sourceWidth;
        const int srcH = cue.sourceHeight > 0 ? cue.sourceHeight : cfg_.sourceHeight;
        Layer layer;
        // Position, extent and pixels are scaled together from the canvas the
        // cue is authored on to the layout canvas: a bitmap authored on a
        // smaller canvas would otherwise draw unscaled pixels in a scaled rect,
        // losing its last word off the canvas edge.
        layer.x = (int)((int64_t)cue.x * cfg_.canvasWidth / srcW);
        layer.y = (int)((int64_t)cue.y * cfg_.canvasHeight / srcH);
        layer.w = std::max(1, (int)((int64_t)cue.w * cfg_.canvasWidth / srcW));
        layer.h = std::max(1, (int)((int64_t)cue.h * cfg_.canvasHeight / srcH));
        layer.srcW = cue.w;
        layer.srcH = cue.h;
        layer.rgba = cue.rgba.data();
        layers.push_back(layer);
        noteSpan(cue.startMs + controls_.delayMs,
                 cue.startMs + cue.durationMs + controls_.delayMs);
    }
    if (!visible || layers.empty()) return frame;
    frame.visible = true;
    frame.cueStartMs = cueStartMs;
    frame.cueEndMs = cueEndMs;
    // Clip every layer to the canvas and compose their union bounding box: the
    // overlay submission is one quad, not one per glyph, and its cost follows
    // the cue rather than the frame.
    int x0 = cfg_.canvasWidth, y0 = cfg_.canvasHeight, x1 = 0, y1 = 0;
    for (const Layer& layer : layers) {
        x0 = std::min(x0, std::max(0, layer.x));
        y0 = std::min(y0, std::max(0, layer.y));
        x1 = std::max(x1, std::min(cfg_.canvasWidth, layer.x + layer.w));
        y1 = std::max(y1, std::min(cfg_.canvasHeight, layer.y + layer.h));
    }
    if (x1 <= x0 || y1 <= y0) {
        frame.visible = false;
        return frame;
    }
    frame.x = x0;
    frame.y = y0;
    frame.width = x1 - x0;
    frame.height = y1 - y0;
    bool hasInk = false;
    frame.rgba.assign((size_t)frame.width * frame.height * 4u, 0);
    for (const Layer& layer : layers) {
        for (int y = 0; y < layer.h; ++y) {
            const int dy = layer.y + y - y0;
            if (dy < 0 || dy >= frame.height) continue;
            const int sy = (int)((int64_t)y * layer.srcH / layer.h);
            for (int x = 0; x < layer.w; ++x) {
                const int dx = layer.x + x - x0;
                if (dx < 0 || dx >= frame.width) continue;
                const int sx = (int)((int64_t)x * layer.srcW / layer.w);
                const uint8_t* src = layer.rgba + ((size_t)sy * layer.srcW + sx) * 4u;
                hasInk |= src[3] != 0;
                blendPixel(frame.rgba.data() + ((size_t)dy * frame.width + dx) * 4u, src[0],
                           src[1], src[2], src[3]);
            }
        }
    }
    frame.visible = hasInk;
    if (hasInk) frame.renderSerial = ++renderSerial_;
    else frame.rgba.clear();
    return frame;
}

} // namespace player
