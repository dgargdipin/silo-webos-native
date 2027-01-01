// Wayland/EGL hello surface (M0 Task 5). Mirrors Kodi's webOS pattern
// (docs/kodi-reference.md §5/§8): wl_display from runtime env, webOS
// shell surface (appId/displayAffinity properties, fullscreen state),
// EGL via the Wayland platform display, GLES2 clear + textured quad.
// Sysroot EGL/GLES are link-only stubs; the TV provides real libs at
// runtime (R10) — this file is the on-device ABI smoke test.
#define WL_EGL_PLATFORM 1

#include "surface.hpp"

#include "platform/crash_handler.hpp"
#include "platform/gles_shell.hpp"
#include "platform/gles_text.hpp"
#include "ui/bitmap_font.hpp"

#include <unistd.h>

#include "platform/remote_input.hpp"

#include <chrono>

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <fstream>
#include <poll.h>
#include <unordered_map>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <wayland-client.h>
#include <wayland-client-protocol.h>
#include <wayland-egl.h>
#include <wayland-webos-shell-client-protocol.h>
#include <wayland-webos-foreign-client-protocol.h>
#include <wayland-text-client-protocol.h>

namespace platform {
namespace {

void logEgl(const char* where) {
    std::fprintf(stderr, "silo-surface: %s EGL error 0x%x\n", where, (unsigned)eglGetError());
}

// Minimal 5x7 bitmap font for the characters the version label can
// contain (hex gitdescribe + "silo"/"ffmpeg" + dotted version).
// Rows are 5-bit MSB-first; unknown characters render blank.


std::vector<uint8_t> renderTextRGBA(const std::string& text, int& w, int& h) {
    constexpr int kScale = 4;
    constexpr int kGlyphW = 5 * kScale, kGlyphH = 7 * kScale, kAdvance = 6 * kScale;
    w = (int)text.size() * kAdvance;
    h = kGlyphH;
    std::vector<uint8_t> px((size_t)w * h * 4, 0);
    for (size_t ci = 0; ci < text.size(); ++ci) {
        const uint8_t* rows = ui::bitmapGlyph(text[ci]);
        if (!rows) continue;
        for (int row = 0; row < 7; ++row)
            for (int col = 0; col < 5; ++col)
                if (rows[row] & (1u << (4 - col)))
                    for (int sy = 0; sy < kScale; ++sy)
                        for (int sx = 0; sx < kScale; ++sx) {
                            int x = (int)ci * kAdvance + col * kScale + sx;
                            int y = row * kScale + sy;
                            size_t i = ((size_t)y * w + x) * 4;
                            px[i] = px[i + 1] = px[i + 2] = 255;
                            px[i + 3] = 255;
                        }
    }
    (void)kGlyphW;
    return px;
}

const char* kVert =
    "attribute vec2 pos; attribute vec2 uv; varying vec2 vUv;\n"
    "void main(){ vUv = uv; gl_Position = vec4(pos, 0.0, 1.0); }\n";
const char* kFrag =
    "precision mediump float; varying vec2 vUv; uniform sampler2D tex;\n"
    "void main(){ gl_FragColor = texture2D(tex, vUv); }\n";

unsigned buildShader(GLenum type, const char* src) {
    unsigned s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0; glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) { char buf[512]; glGetShaderInfoLog(s, sizeof(buf), nullptr, buf); std::fprintf(stderr, "silo-surface: shader log: %s\n", buf); }
    return s;
}

struct Globals;
// One per advertised wl_seat: webOS exposes several seats and the remote is
// not necessarily on the first one.
struct SeatState {
    Globals* globals = nullptr;
    uint32_t globalId = 0;
    wl_seat* seat = nullptr;
    wl_keyboard* keyboard = nullptr;
    uint32_t caps = 0;
    bool removed = false;
};

struct Globals {
    wl_compositor* compositor = nullptr;
    wl_shell* shell = nullptr;
    wl_webos_shell* webosShell = nullptr;
    wl_webos_foreign* webosForeign = nullptr;
    text_model_factory* textModelFactory = nullptr;
    uint32_t lastInputSerial = 0;
    bool imeNeedsRecreate = false;
    std::vector<SeatState*> seats;
    Surface* owner = nullptr;
};

void keyboardKeymap(void*, wl_keyboard*, uint32_t, int fd, uint32_t) {
    if (fd >= 0) close(fd); // we never read the keymap
}
void keyboardEnter(void* data, wl_keyboard*, uint32_t serial, wl_surface* surface, wl_array*) {
    auto* st = static_cast<SeatState*>(data);
    if (serial != 0) st->globals->lastInputSerial = serial;
    if (st->globals->owner) {
        st->globals->owner->onKeyboardEnter(surface);
        st->globals->owner->resetRemoteInput();
    }
}
void keyboardLeave(void* data, wl_keyboard*, uint32_t serial, wl_surface* surface) {
    // A held OK must not turn into an action after focus loss.
    auto* st = static_cast<SeatState*>(data);
    if (serial != 0) st->globals->lastInputSerial = serial;
    if (st->globals->owner) {
        st->globals->owner->onKeyboardLeave(surface);
        st->globals->owner->resetRemoteInput();
    }
}
void keyboardKey(void* data, wl_keyboard*, uint32_t serial, uint32_t, uint32_t key, uint32_t state) {
    auto* st = static_cast<SeatState*>(data);
    if (serial != 0) st->globals->lastInputSerial = serial;
    if (!st->globals->owner) return;
    st->globals->owner->onEvdevKey(key, state == WL_KEYBOARD_KEY_STATE_PRESSED,
                                   std::chrono::steady_clock::now(), st->globalId);
}
void keyboardModifiers(void*, wl_keyboard*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) {}
void keyboardRepeatInfo(void*, wl_keyboard*, int32_t, int32_t) {}

void seatCapabilities(void* data, wl_seat* seat, uint32_t caps) {
    auto* st = static_cast<SeatState*>(data);
    st->caps = caps;
    const bool hasKeyboard = (caps & WL_SEAT_CAPABILITY_KEYBOARD) != 0;
    static const wl_keyboard_listener kbListener{keyboardKeymap, keyboardEnter, keyboardLeave,
                                                 keyboardKey, keyboardModifiers, keyboardRepeatInfo};
    if (hasKeyboard && !st->keyboard) {
        st->keyboard = wl_seat_get_keyboard(seat);
        if (st->keyboard) {
            wl_keyboard_add_listener(st->keyboard, &kbListener, st);
            if (st->globals->owner) st->globals->owner->onSeatKeyboard(true);
        }
    } else if (!hasKeyboard && st->keyboard) {
        if (wl_keyboard_get_version(st->keyboard) >= WL_KEYBOARD_RELEASE_SINCE_VERSION)
            wl_keyboard_release(st->keyboard);
        else
            wl_keyboard_destroy(st->keyboard);
        st->keyboard = nullptr;
        if (st->globals->owner) st->globals->owner->onSeatKeyboard(false);
    }
}
void seatName(void*, wl_seat*, const char*) {}

// One process-lifetime instance: Wayland callbacks outlive init()'s stack.
Globals* sharedGlobals() {
    static Globals* g = new Globals(); // intentionally process lifetime
    return g;
}

void registryHandler(void* data, wl_registry* reg, uint32_t name, const char* iface, uint32_t version) {
    auto* g = static_cast<Globals*>(data);
    std::fprintf(stderr, "silo-surface: global %s v%u\n", iface, version);
    if (std::strcmp(iface, wl_compositor_interface.name) == 0)
        g->compositor = (wl_compositor*)wl_registry_bind(reg, name, &wl_compositor_interface, version < 4 ? version : 4);
    else if (std::strcmp(iface, wl_shell_interface.name) == 0)
        g->shell = (wl_shell*)wl_registry_bind(reg, name, &wl_shell_interface, 1);
    else if (std::strcmp(iface, "wl_webos_shell") == 0)
        g->webosShell = (wl_webos_shell*)wl_registry_bind(reg, name, &wl_webos_shell_interface, version < 2 ? version : 2);
    else if (std::strcmp(iface, "wl_webos_foreign") == 0)
        g->webosForeign = (wl_webos_foreign*)wl_registry_bind(reg, name, &wl_webos_foreign_interface, version < 1 ? version : (version > 2 ? 2 : version));
    else if (std::strcmp(iface, "text_model_factory") == 0)
        g->textModelFactory = (text_model_factory*)wl_registry_bind(reg, name, &text_model_factory_interface, 1);
    else if (std::strcmp(iface, wl_seat_interface.name) == 0) {
        static const wl_seat_listener seatListener{seatCapabilities, seatName};
        auto* st = new SeatState(); // process lifetime, like Globals
        st->globals = g;
        st->globalId = name;
        st->seat = (wl_seat*)wl_registry_bind(reg, name, &wl_seat_interface, version < 5 ? version : 5);
        wl_seat_add_listener(st->seat, &seatListener, st);
        g->seats.push_back(st);
        if (g->owner) g->owner->onSeatBound();
    }
}
void registryRemover(void* data, wl_registry*, uint32_t name) {
    auto* g = static_cast<Globals*>(data);
    for (SeatState* st : g->seats) {
        if (st->globalId != name || st->removed) continue;
        if (st->keyboard) {
            if (wl_keyboard_get_version(st->keyboard) >= WL_KEYBOARD_RELEASE_SINCE_VERSION)
                wl_keyboard_release(st->keyboard);
            else
                wl_keyboard_destroy(st->keyboard);
            st->keyboard = nullptr;
            if (g->owner) g->owner->onSeatKeyboard(false);
        }
        if (st->seat) {
            if (wl_seat_get_version(st->seat) >= WL_SEAT_RELEASE_SINCE_VERSION)
                wl_seat_release(st->seat);
            else
                wl_seat_destroy(st->seat);
            st->seat = nullptr;
        }
        st->removed = true;
    }
}

void onStateChanged(void*, wl_webos_shell_surface*, uint32_t state) {
    std::fprintf(stderr, "silo-surface: webos shell state %u\n", state);
}
void onPositionChanged(void*, wl_webos_shell_surface*, int32_t x, int32_t y) {
    std::fprintf(stderr, "silo-surface: exposed at %d,%d\n", x, y);
}
void onClose(void* data, wl_webos_shell_surface*) {
    std::fprintf(stderr, "silo-surface: close requested\n");
    if (data) static_cast<Surface*>(data)->onNativeClose();
}
void onExposed(void*, wl_webos_shell_surface*, wl_array* rects) {
    std::fprintf(stderr, "silo-surface: exposed (%zu bytes)\n", (size_t)rects->size);
}
void onStateAbout(void*, wl_webos_shell_surface*, uint32_t) {}
void onAddonStatus(void*, wl_webos_shell_surface*, uint32_t) {}

void onWindowIdAssigned(void* data, wl_webos_exported*, const char* window_id, uint32_t exported_type) {
    if (data) static_cast<Surface*>(data)->onExportedWindowId(window_id, exported_type);
}

void onFrameCallbackDone(void* data, wl_callback* cb, uint32_t) {
    if (data) static_cast<Surface*>(data)->onFrameDone(cb);
    else if (cb) wl_callback_destroy(cb);
}
const wl_callback_listener kFrameCallbackListener{onFrameCallbackDone};

// Runtime ABI-safe lookup for text_model requests: LG webOS versions shift
// opcodes in libwayland-webos-client.so relative to the buildroot SDK header,
// so we look up each method by exact name + signature in the TV's own
// text_model_interface table before marshalling.
const char* stripVersionPrefix(const char* sig) {
    if (!sig) return "";
    while (*sig >= '0' && *sig <= '9') ++sig;
    return sig;
}

int findMethodOpcode(const wl_interface* iface, const char* name, const char* expectedSig) {
    if (!iface || !iface->methods || iface->method_count <= 0) return -1;
    for (int i = 0; i < iface->method_count; ++i) {
        const wl_message& m = iface->methods[i];
        if (m.name && std::strcmp(m.name, name) == 0 &&
            std::strcmp(stripVersionPrefix(m.signature), expectedSig) == 0) {
            return i;
        }
    }
    return -1;
}

struct TextModelOps {
    int activate = -1;            // uoo
    int deactivate = -1;          // o
    int setSurroundingText = -1;  // suu
    int setContentType = -1;      // uu
    int setEnterKeyType = -1;     // u
    int setMaxTextLength = -1;    // u
    int commit = -1;              // ""
    int showInputPanel = -1;      // ""
    int hideInputPanel = -1;      // ""
    bool loaded = false;

    void init(const wl_interface* iface) {
        if (loaded) return;
        loaded = true;
        activate = findMethodOpcode(iface, "activate", "uoo");
        deactivate = findMethodOpcode(iface, "deactivate", "o");
        setSurroundingText = findMethodOpcode(iface, "set_surrounding_text", "suu");
        setContentType = findMethodOpcode(iface, "set_content_type", "uu");
        setEnterKeyType = findMethodOpcode(iface, "set_enter_key_type", "u");
        setMaxTextLength = findMethodOpcode(iface, "set_max_text_length", "u");
        commit = findMethodOpcode(iface, "commit", "");
        showInputPanel = findMethodOpcode(iface, "show_input_panel", "");
        hideInputPanel = findMethodOpcode(iface, "hide_input_panel", "");
        std::fprintf(stderr,
                     "silo-surface: ime ops act=%d deact=%d surr=%d ctype=%d enter=%d max=%d commit=%d show=%d hide=%d (methods=%d events=%d)\n",
                     activate, deactivate, setSurroundingText, setContentType, setEnterKeyType,
                     setMaxTextLength, commit, showInputPanel, hideInputPanel,
                     iface ? iface->method_count : -1, iface ? iface->event_count : -1);
    }
};

TextModelOps& textModelOps() {
    static TextModelOps ops;
    return ops;
}

int onTextModelEvent(const void*, void* target, uint32_t, const wl_message* msg, wl_argument* args) {
    if (!target || !msg || !msg->name) return 0;
    auto* surf = static_cast<Surface*>(wl_proxy_get_user_data(static_cast<wl_proxy*>(target)));
    if (!surf) return 0;
    const char* sig = stripVersionPrefix(msg->signature);
    if (std::strcmp(msg->name, "commit_string") == 0) {
        if (std::strcmp(sig, "us") == 0 && args[1].s) surf->onImeCommit(args[1].s);
        else if (std::strcmp(sig, "s") == 0 && args[0].s) surf->onImeCommit(args[0].s);
    } else if (std::strcmp(msg->name, "delete_surrounding_text") == 0) {
        if (std::strcmp(sig, "uiu") == 0) surf->onImeDeleteSurrounding(args[1].i, args[2].u);
        else if (std::strcmp(sig, "iu") == 0) surf->onImeDeleteSurrounding(args[0].i, args[1].u);
    } else if (std::strcmp(msg->name, "keysym") == 0) {
        if (std::strcmp(sig, "uuuuu") == 0) surf->onImeKeysym(args[2].u, args[3].u);
        else if (std::strcmp(sig, "uuuu") == 0) surf->onImeKeysym(args[1].u, args[2].u);
    } else if (std::strcmp(msg->name, "input_panel_state") == 0) {
        if (sig[0] == 'u') surf->onImePanelState(args[0].u);
    }
    return 0;
}

wl_seat* selectImeSeat(Globals& globals, uint32_t preferredSeatId) {
    wl_seat* firstSeat = nullptr;
    wl_seat* firstKeyboardSeat = nullptr;
    for (SeatState* st : globals.seats) {
        if (!st || st->removed || !st->seat) continue;
        if (preferredSeatId != 0 && st->globalId == preferredSeatId) return st->seat;
        if (!firstKeyboardSeat && st->keyboard) firstKeyboardSeat = st->seat;
        if (!firstSeat) firstSeat = st->seat;
    }
    return firstKeyboardSeat ? firstKeyboardSeat : firstSeat;
}

bool isLiveSeat(const Globals& globals, const void* seat) {
    if (!seat) return false;
    for (const SeatState* st : globals.seats)
        if (st && !st->removed && st->seat == seat) return true;
    return false;
}

bool fatalEglError(EGLint error) {
    switch (error) {
        case EGL_NOT_INITIALIZED:
        case EGL_BAD_DISPLAY:
        case EGL_BAD_SURFACE:
        case EGL_BAD_CONTEXT:
        case EGL_CONTEXT_LOST:
            return true;
        default:
            return false;
    }
}

} // namespace

Surface::~Surface() { close(); }

void Surface::setCloseHandler(std::function<void()> handler) {
    std::lock_guard<std::mutex> lock(handlerMutex_);
    closeHandler_ = std::move(handler);
}

void Surface::setImeHandlers(std::function<void(std::string)> onCommit,
                             std::function<void()> onBackspace,
                             std::function<void()> onSubmit,
                             std::function<void()> onPanelHidden) {
    std::lock_guard<std::mutex> lock(keyMutex_);
    imeCommitHandler_ = std::move(onCommit);
    imeBackspaceHandler_ = std::move(onBackspace);
    imeSubmitHandler_ = std::move(onSubmit);
    imePanelHiddenHandler_ = std::move(onPanelHidden);
}

void Surface::deactivateIme() {
    if (closed_ || !textModel_ || !display_) return;
    if (!imeActive_ && !imePanelVisible_) return;
    crash::breadcrumb("ime:deactivate");
    auto* tm = static_cast<wl_proxy*>(textModel_);
    auto* disp = (wl_display*)display_;
    const TextModelOps& ops = textModelOps();
    Globals& globals = *sharedGlobals();
    if (imePanelVisible_ && ops.hideInputPanel >= 0)
        wl_proxy_marshal(tm, static_cast<uint32_t>(ops.hideInputPanel));
    if (imeActive_ && imeSeat_ && ops.deactivate >= 0 && isLiveSeat(globals, imeSeat_))
        wl_proxy_marshal(tm, static_cast<uint32_t>(ops.deactivate), (wl_seat*)imeSeat_);
    imeActive_ = false;
    imePanelVisible_ = false;
    imeSeat_ = nullptr;
    globals.imeNeedsRecreate = true;
    wl_display_flush(disp);
}

void Surface::syncImeState(bool active, bool showPanel, const std::string& currentText) {
    if (closed_ || !textModel_ || !display_ || !wlSurface_) return;
    auto* disp = (wl_display*)display_;
    const TextModelOps& ops = textModelOps();
    if (!active) {
        deactivateIme();
        return;
    }
    if (ops.activate < 0) return;
    crash::breadcrumb("ime:sync");
    Globals& globals = *sharedGlobals();
    if (globals.imeNeedsRecreate && globals.textModelFactory) {
        crash::breadcrumb("ime:recreate");
        text_model_destroy(static_cast<text_model*>(textModel_));
        textModel_ = nullptr;
        imeActive_ = false;
        imePanelVisible_ = false;
        imeSeat_ = nullptr;
        globals.imeNeedsRecreate = false;
        text_model* fresh = text_model_factory_create_text_model(globals.textModelFactory);
        if (!fresh) {
            crash::breadcrumb("ime:recreate_fail");
            return;
        }
        wl_proxy_add_dispatcher(reinterpret_cast<wl_proxy*>(fresh), onTextModelEvent, nullptr,
                                this);
        textModel_ = fresh;
    }
    auto* tm = static_cast<wl_proxy*>(textModel_);
    wl_seat* seat = selectImeSeat(globals, lastKeySeat_.load());
    if (!seat) {
        crash::breadcrumb("ime:no_seat");
        return;
    }
    const bool needActivate = !imeActive_ || imeSeat_ != seat || !isLiveSeat(globals, imeSeat_);
    if (needActivate) {
        if (imeActive_ && imeSeat_ && ops.deactivate >= 0 && isLiveSeat(globals, imeSeat_))
            wl_proxy_marshal(tm, static_cast<uint32_t>(ops.deactivate), (wl_seat*)imeSeat_);
        imeSeat_ = seat;
        imeActive_ = true;
        const uint32_t serial =
            globals.lastInputSerial != 0 ? globals.lastInputSerial : ++imeSerial_;
        crash::breadcrumb("ime:activate");
        wl_proxy_marshal(tm, static_cast<uint32_t>(ops.activate), serial, seat,
                         (wl_surface*)wlSurface_);
    }
    if (ops.setContentType >= 0) {
        crash::breadcrumb("ime:content_type");
        wl_proxy_marshal(tm, static_cast<uint32_t>(ops.setContentType),
                         static_cast<uint32_t>(TEXT_MODEL_CONTENT_HINT_NONE),
                         static_cast<uint32_t>(TEXT_MODEL_CONTENT_PURPOSE_NORMAL));
    }
    if (ops.setEnterKeyType >= 0) {
        crash::breadcrumb("ime:enter_key");
        wl_proxy_marshal(tm, static_cast<uint32_t>(ops.setEnterKeyType),
                         static_cast<uint32_t>(TEXT_MODEL_ENTER_KEY_TYPE_SEARCH));
    }
    if (ops.setMaxTextLength >= 0) {
        crash::breadcrumb("ime:max_len");
        wl_proxy_marshal(tm, static_cast<uint32_t>(ops.setMaxTextLength),
                         static_cast<uint32_t>(120));
    }
    if (ops.setSurroundingText >= 0) {
        crash::breadcrumb("ime:surrounding");
        wl_proxy_marshal(tm, static_cast<uint32_t>(ops.setSurroundingText), currentText.c_str(),
                         static_cast<uint32_t>(currentText.size()),
                         static_cast<uint32_t>(currentText.size()));
    }
    if (ops.commit >= 0) {
        crash::breadcrumb("ime:commit");
        wl_proxy_marshal(tm, static_cast<uint32_t>(ops.commit));
    }
    if (showPanel && ops.showInputPanel >= 0) {
        crash::breadcrumb("ime:show_panel");
        wl_proxy_marshal(tm, static_cast<uint32_t>(ops.showInputPanel));
    }
    wl_display_flush(disp);
}

bool Surface::showImePanel(const std::string& currentText) {
    crash::breadcrumb("ime:show");
    if (closed_ || !textModel_ || !display_ || !wlSurface_) return false;
    if (textModelOps().activate < 0 || textModelOps().showInputPanel < 0) return false;
    syncImeState(true, true, currentText);
    return true;
}

void Surface::onImeCommit(const char* text) {
    crash::breadcrumb("ime:ev_commit");
    if (closed_ || !text || !*text) return;
    std::string cleaned;
    cleaned.reserve(std::strlen(text));
    bool sawNewline = false;
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(text); *p; ++p) {
        const unsigned char c = *p;
        if (c == '\r' || c == '\n') {
            sawNewline = true;
            continue;
        }
        if (c == '\t') {
            cleaned.push_back(' ');
            continue;
        }
        if (c < 0x20 || c == 0x7F) continue;
        cleaned.push_back(static_cast<char>(c));
    }
    std::function<void(std::string)> onCommit;
    std::function<void()> onSubmit;
    {
        std::lock_guard<std::mutex> lock(keyMutex_);
        onCommit = imeCommitHandler_;
        onSubmit = imeSubmitHandler_;
    }
    if (!cleaned.empty() && onCommit) onCommit(std::move(cleaned));
    if (sawNewline) {
        if (imePanelVisible_ && textModel_ && display_ && textModelOps().hideInputPanel >= 0) {
            wl_proxy_marshal(static_cast<wl_proxy*>(textModel_),
                             static_cast<uint32_t>(textModelOps().hideInputPanel));
            imePanelVisible_ = false;
            wl_display_flush((wl_display*)display_);
        }
        if (onSubmit) onSubmit();
    }
}

void Surface::onImeDeleteSurrounding(int32_t, uint32_t length) {
    crash::breadcrumb("ime:ev_del");
    if (closed_ || length == 0) return;
    std::function<void()> onBackspace;
    {
        std::lock_guard<std::mutex> lock(keyMutex_);
        onBackspace = imeBackspaceHandler_;
    }
    if (onBackspace) onBackspace();
}

void Surface::onImeKeysym(uint32_t sym, uint32_t state) {
    crash::breadcrumb("ime:ev_keysym");
    if (closed_ || state != WL_KEYBOARD_KEY_STATE_PRESSED) return;
    if (sym == 0xff08u) { // XKB_KEY_BackSpace
        std::function<void()> onBackspace;
        {
            std::lock_guard<std::mutex> lock(keyMutex_);
            onBackspace = imeBackspaceHandler_;
        }
        if (onBackspace) onBackspace();
    } else if (sym == 0xff0du || sym == 0xff8du) { // XKB_KEY_Return / KP_Enter
        if (imePanelVisible_ && textModel_ && display_ && textModelOps().hideInputPanel >= 0) {
            wl_proxy_marshal(static_cast<wl_proxy*>(textModel_),
                             static_cast<uint32_t>(textModelOps().hideInputPanel));
            imePanelVisible_ = false;
            wl_display_flush((wl_display*)display_);
        }
        std::function<void()> onSubmit;
        {
            std::lock_guard<std::mutex> lock(keyMutex_);
            onSubmit = imeSubmitHandler_;
        }
        if (onSubmit) onSubmit();
    }
}

void Surface::onImePanelState(uint32_t state) {
    crash::breadcrumb(state != 0 ? "ime:ev_panel_on" : "ime:ev_panel_off");
    const bool wasVisible = imePanelVisible_;
    std::fprintf(stderr, "silo-surface: ime input_panel_state=%u (was=%d active=%d)\n",
                 state, int(wasVisible), int(imeActive_));
    if (state != 0) {
        imePanelVisible_ = true;
        return;
    }
    // Panel hidden by the compositor (e.g. user closed VKB OR switched from
    // VKB to the Magic Remote Voice Recognition overlay!). Keep text_model
    // active until leaving the IME route so voice dictation can deliver
    // commit_string without being dropped on the floor.
    imePanelVisible_ = false;
    if (wasVisible) {
        std::function<void()> onHidden;
        {
            std::lock_guard<std::mutex> lock(keyMutex_);
            onHidden = imePanelHiddenHandler_;
        }
        if (onHidden) onHidden();
    }
}

void Surface::setFatalDisplayHandler(std::function<void()> handler) {
    std::lock_guard<std::mutex> lock(handlerMutex_);
    fatalDisplayHandler_ = std::move(handler);
}

void Surface::onNativeClose() {
    if (closed_) return;
    std::function<void()> handler;
    {
        std::lock_guard<std::mutex> lock(handlerMutex_);
        handler = closeHandler_;
    }
    if (handler) handler();
}

void Surface::handleFatalDisplay(const char* where) {
    bool expected = false;
    if (!displayLost_.compare_exchange_strong(expected, true)) return;
    crash::breadcrumb("surface:fatal_display");
    char detail[256];
    const int wlErr = display_ ? wl_display_get_error((wl_display*)display_) : -1;
    if (display_ && wlErr == EPROTO) {
        const wl_interface* iface = nullptr;
        uint32_t id = 0;
        const uint32_t code = wl_display_get_protocol_error((wl_display*)display_, &iface, &id);
        std::snprintf(detail, sizeof detail, "%s (wl_err=%d proto=%s#%u code=%u)",
                      where ? where : "unknown", wlErr,
                      (iface && iface->name) ? iface->name : "unknown", id, code);
    } else if (display_ && wlErr == EINVAL) {
        const wl_interface* iface = nullptr;
        uint32_t id = 0;
        const uint32_t code = wl_display_get_protocol_error((wl_display*)display_, &iface, &id);
        std::snprintf(detail, sizeof detail, "%s (wl_err=%d errno=%d proto=%s#%u code=%u)",
                      where ? where : "unknown", wlErr, errno,
                      (iface && iface->name) ? iface->name : "unknown", id, code);
    } else {
        std::snprintf(detail, sizeof detail, "%s (wl_err=%d errno=%d)",
                      where ? where : "unknown", wlErr, errno);
    }
    std::fprintf(stderr, "silo-surface: fatal display loss (%s)\n", detail);
    crash::writeDiagnostic("fatal_display", detail);
    std::function<void()> handler;
    {
        std::lock_guard<std::mutex> lock(handlerMutex_);
        handler = fatalDisplayHandler_;
    }
    if (handler) handler();
}

std::string Surface::exportedWindowId() const {
    std::lock_guard<std::mutex> lock(exportedMutex_);
    return exportedWindowId_;
}

void Surface::onExportedWindowId(const char* windowId, uint32_t exportedType) {
    if (renderingStopped_.load() || closed_) return;
    {
        std::lock_guard<std::mutex> lock(exportedMutex_);
        exportedWindowId_ = windowId ? windowId : "";
    }
    exportedReady_.store(true);
    std::fprintf(stderr, "silo-surface: exported window id assigned type=%u id=%s\n",
                 exportedType, exportedWindowId_.c_str());
    int aspectW = 0, aspectH = 0;
    {
        std::lock_guard<std::mutex> lock(exportedMutex_);
        aspectW = videoAspectW_;
        aspectH = videoAspectH_;
        videoDstW_ = 0;
        videoDstH_ = 0;
    }
    setVideoAspect(aspectW, aspectH);
}

void Surface::setVideoAspect(int videoWidth, int videoHeight) {
    if (renderingStopped_.load() || closed_) return;
    int dw = width_, dh = height_, dx = 0, dy = 0;
    if (videoWidth > 0 && videoHeight > 0 && width_ > 0 && height_ > 0) {
        const double srcAspect = double(videoWidth) / double(videoHeight);
        const double dstAspect = double(width_) / double(height_);
        if (srcAspect > dstAspect + 0.005) {
            dh = std::max(2, int(std::lround(double(width_) / srcAspect)));
            dh &= ~1;
            dy = (height_ - dh) / 2;
        } else if (srcAspect < dstAspect - 0.005) {
            dw = std::max(2, int(std::lround(double(height_) * srcAspect)));
            dw &= ~1;
            dx = (width_ - dw) / 2;
        }
    }
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(exportedMutex_);
        videoAspectW_ = videoWidth;
        videoAspectH_ = videoHeight;
        if (dx != videoDstX_ || dy != videoDstY_ || dw != videoDstW_ || dh != videoDstH_) {
            videoDstX_ = dx;
            videoDstY_ = dy;
            videoDstW_ = dw;
            videoDstH_ = dh;
            changed = true;
        }
    }
    if (!changed || !exported_ || !compositor_) return;
    auto* exp = (wl_webos_exported*)exported_;
    auto* comp = (wl_compositor*)compositor_;
    wl_region* orig = wl_compositor_create_region(comp);
    wl_region* src = wl_compositor_create_region(comp);
    wl_region* dst = wl_compositor_create_region(comp);
    wl_region_add(orig, 0, 0, width_, height_);
    wl_region_add(src, 0, 0, width_, height_);
    wl_region_add(dst, dx, dy, dw, dh);
    wl_webos_exported_set_crop_region(exp, orig, src, dst);
    wl_region_destroy(orig);
    wl_region_destroy(src);
    wl_region_destroy(dst);
    if (display_) wl_display_flush((wl_display*)display_);
    std::fprintf(stderr, "silo-surface: exported crop dst=(%d,%d %dx%d) for video %dx%d\n",
                 dx, dy, dw, dh, videoWidth, videoHeight);
}

bool Surface::init(const std::string& versionText) {
    closed_ = false;
    renderingStopped_.store(false);
    displayLost_.store(false);
    readPrepared_ = false;
    presentErrorRun_ = 0;
    const char* wd = std::getenv("WAYLAND_DISPLAY");
    const char* xrd = std::getenv("XDG_RUNTIME_DIR");
    std::fprintf(stderr, "silo-surface: WAYLAND_DISPLAY=%s XDG_RUNTIME_DIR=%s APPID=%s\n",
                 wd ? wd : "(null)", xrd ? xrd : "(null)", std::getenv("APPID") ? std::getenv("APPID") : "(null)");
    wl_display* disp = wl_display_connect(nullptr);
    if (!disp) disp = wl_display_connect("wayland-0");
    if (!disp) { std::fprintf(stderr, "silo-surface: wl_display_connect failed\n"); return false; }
    display_ = disp;

    Globals& globals = *sharedGlobals();
    globals.owner = this;
    wl_registry* reg = wl_display_get_registry(disp);
    static const wl_registry_listener regListener{registryHandler, registryRemover};
    wl_registry_add_listener(reg, &regListener, &globals);
    const int registryResult = wl_display_roundtrip(disp);
    wl_registry_destroy(reg);
    if (registryResult < 0 || !globals.compositor) {
        std::fprintf(stderr, "silo-surface: %s\n",
                     registryResult < 0 ? "registry roundtrip failed" : "no wl_compositor");
        close();
        return false;
    }
    webosShell_ = globals.webosShell;

    wl_surface* surf = wl_compositor_create_surface(globals.compositor);
    wlSurface_ = surf;
    compositor_ = globals.compositor;

    wl_egl_window* eglWin = wl_egl_window_create(surf, width_, height_);
    eglWindow_ = eglWin;

    if (globals.webosShell) {
        wl_webos_shell_surface* ws = wl_webos_shell_get_shell_surface(globals.webosShell, surf);
        static const wl_webos_shell_surface_listener l{
            onStateChanged, onPositionChanged, onClose, onExposed, onStateAbout, onAddonStatus};
        wl_webos_shell_surface_add_listener(ws, &l, this);
        webosShellSurface_ = ws;
        const char* appId = std::getenv("APPID");
        if (!appId || !*appId) appId = kAppId;
        const char* dispId = std::getenv("DISPLAY_ID");
        if (!dispId || !*dispId) dispId = "0";
        wl_webos_shell_surface_set_property(ws, "appId", appId);
        wl_webos_shell_surface_set_property(ws, "displayAffinity", dispId);
        wl_webos_shell_surface_set_property(ws, "_WEBOS_ACCESS_POLICY_KEYS_GUIDE", "true");
        wl_webos_shell_surface_set_property(ws, "_WEBOS_ACCESS_POLICY_KEYS_BACK", "true");
        // The protocol default key mask (0xFFFFFFF8) omits Back (2) and Exit (4).
        // Explicitly enable Back and Exit while keeping Home (1) system-owned.
        // Runtime-overridable via spike.keymask for A/B without reinstalling.
        constexpr uint32_t kDefaultKeyMask =
            WL_WEBOS_SHELL_SURFACE_WEBOS_KEY_DEFAULT |
            WL_WEBOS_SHELL_SURFACE_WEBOS_KEY_BACK |
            WL_WEBOS_SHELL_SURFACE_WEBOS_KEY_EXIT;
        uint32_t mask = kDefaultKeyMask;
        {
            const char* dir = std::getenv("SILO_DEBUG_DIR");
            const std::string base = (dir && *dir)
                                        ? std::string(dir)
                                        : std::string("/media/developer/apps/usr/palm/applications/") + kAppId;
            std::ifstream in(base + "/spike.keymask");
            if (!in) in.open("/tmp/silo.keymask"); // app dir may be root-owned
            std::string hex;
            if (in && std::getline(in, hex)) {
                try {
                    mask = (uint32_t)std::stoul(hex, nullptr, 0); // accepts 0x...
                } catch (const std::exception&) {
                    mask = kDefaultKeyMask;
                }
            }
        }
        keyMaskUsed_ = mask;
        wl_webos_shell_surface_set_key_mask(ws, mask);
        wl_webos_shell_surface_set_state(ws, WL_WEBOS_SHELL_SURFACE_STATE_FULLSCREEN);
    } else if (globals.shell) {
        wl_shell_surface* sh = wl_shell_get_shell_surface(globals.shell, surf);
        shellSurface_ = sh;
        wl_shell_surface_set_class(sh, kAppId);
        wl_shell_surface_set_title(sh, "Silo");
        wl_shell_surface_set_toplevel(sh);
    }

    // LG webOS Wayland IME (text_model_factory): enables native TV virtual
    // keyboard + Magic Remote voice dictation when Search is active.
    if (globals.textModelFactory) {
        textModelOps().init(&text_model_interface);
        text_model* tm = text_model_factory_create_text_model(globals.textModelFactory);
        if (tm) {
            wl_proxy_add_dispatcher(reinterpret_cast<wl_proxy*>(tm), onTextModelEvent, nullptr,
                                    this);
            textModel_ = tm;
            std::fprintf(stderr, "silo-surface: ime text_model initialized\n");
        }
    } else {
        std::fprintf(stderr, "silo-surface: no text_model_factory global (IME unavailable)\n");
    }

    // Exported video plane (M1): ask the compositor for a video_object
    // window id on this surface; the pipeline Load payload carries it.
    // Keep globals.textModelFactory alive so text_model can be cleanly
    // recreated across IME open/dismiss cycles on webOS 10.3.1.
    if (globals.webosForeign) {
        wl_webos_exported* exp = wl_webos_foreign_export_element(
            globals.webosForeign, surf, WL_WEBOS_FOREIGN_WEBOS_EXPORTED_TYPE_VIDEO_OBJECT);
        exported_ = exp;
        static const wl_webos_exported_listener exportedListener{onWindowIdAssigned};
        wl_webos_exported_add_listener(exp, &exportedListener, this);
        std::fprintf(stderr, "silo-surface: foreign export requested\n");
    } else {
        std::fprintf(stderr, "silo-surface: no wl_webos_foreign global (exported plane unavailable)\n");
    }

    // EGL display: Wayland platform display (Kodi pattern), fallback plain.
    EGLDisplay edisp = EGL_NO_DISPLAY;
    auto getPlatform = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    if (getPlatform) edisp = getPlatform(EGL_PLATFORM_WAYLAND_EXT, disp, nullptr);
    if (edisp == EGL_NO_DISPLAY) edisp = eglGetDisplay((EGLNativeDisplayType)disp);
    if (edisp == EGL_NO_DISPLAY) { logEgl("getDisplay"); close(); return false; }
    if (!eglInitialize(edisp, nullptr, nullptr) || eglGetError() != EGL_SUCCESS) {
        logEgl("initialize");
        close();
        return false;
    }
    eglDisplay_ = edisp;
    const char* exts = eglQueryString(edisp, EGL_EXTENSIONS);
    std::fprintf(stderr, "silo-surface: EGL extensions: %s\n", exts ? exts : "(null)");

    EGLint cfgAttrs[] = {EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                         EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                         EGL_NONE};
    EGLConfig cfg; EGLint ncfg = 0;
    if (!eglChooseConfig(edisp, cfgAttrs, &cfg, 1, &ncfg) || ncfg < 1) {
        logEgl("chooseConfig");
        close();
        return false;
    }
    EGLint ctxAttrs[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    EGLContext ctx = eglCreateContext(edisp, cfg, EGL_NO_CONTEXT, ctxAttrs);
    if (ctx == EGL_NO_CONTEXT) { logEgl("createContext"); close(); return false; }
    EGLSurface esurf = eglCreateWindowSurface(edisp, cfg, (EGLNativeWindowType)eglWin, nullptr);
    if (esurf == EGL_NO_SURFACE) {
        eglDestroyContext(edisp, ctx);
        logEgl("createWindowSurface");
        close();
        return false;
    }
    eglSurface_ = esurf; eglContext_ = ctx;
    if (!eglMakeCurrent(edisp, esurf, esurf, ctx)) {
        logEgl("makeCurrent");
        close();
        return false;
    }
    // Wayland wl_surface_frame() is the sole authoritative 60 Hz vsync pacemaker;
    // swapInterval(0) prevents EGL from double-blocking inside eglSwapBuffers().
    eglSwapInterval(edisp, 0);

    // Text texture + quad program.
    int tw, th;
    textPixels_ = renderTextRGBA(versionText, tw, th);
    textW_ = tw; textH_ = th;
    glGenTextures(1, &textTexture_);
    glBindTexture(GL_TEXTURE_2D, textTexture_);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, tw, th, 0, GL_RGBA, GL_UNSIGNED_BYTE, textPixels_.data());

    program_ = glCreateProgram();
    const unsigned vs = buildShader(GL_VERTEX_SHADER, kVert);
    const unsigned fs = buildShader(GL_FRAGMENT_SHADER, kFrag);
    glAttachShader(program_, vs);
    glAttachShader(program_, fs);
    glBindAttribLocation(program_, 0, "pos");
    glBindAttribLocation(program_, 1, "uv");
    glLinkProgram(program_);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint linked = 0; glGetProgramiv(program_, GL_LINK_STATUS, &linked);
    if (!linked) {
        char buf[512];
        glGetProgramInfoLog(program_, sizeof(buf), nullptr, buf);
        std::fprintf(stderr, "silo-surface: program log: %s\n", buf);
        close();
        return false;
    }

    wl_surface_commit(surf);
    wl_display_roundtrip(disp);
    std::fprintf(stderr, "silo-surface: init ok (%dx%d, text %dx%d)\n", width_, height_, tw, th);
    return true;
}

void Surface::stopRendering() {
    renderingStopped_.store(true);
    {
        std::lock_guard<std::mutex> lock(overlayMutex_);
        overlayPresent_ = false;
        overlayPixels_.clear();
    }
    {
        std::lock_guard<std::mutex> lock(subtitleMutex_);
        subtitlePresent_ = false;
        subtitlePixels_.clear();
    }
    glyphAtlas_ = nullptr;
}

void Surface::releaseMediaBinding() {
    // The exported video plane binding must go before the surface it depends
    // on. The pipeline that loaded into it has already been unloaded/stopped by
    // the owning session before this runs.
    if (exported_) {
        wl_webos_exported_destroy((wl_webos_exported*)exported_);
        exported_ = nullptr;
    }
    {
        std::lock_guard<std::mutex> lock(exportedMutex_);
        exportedWindowId_.clear();
    }
    exportedReady_.store(false);
}

void Surface::releaseGlResources() {
    auto* edisp = (EGLDisplay)eglDisplay_;
    auto* esurf = (EGLSurface)eglSurface_;
    auto* ctx = (EGLContext)eglContext_;
    if (edisp == nullptr || edisp == EGL_NO_DISPLAY || esurf == nullptr ||
        esurf == EGL_NO_SURFACE || ctx == nullptr || ctx == EGL_NO_CONTEXT)
        return;
    if (eglGetCurrentContext() != ctx) {
        if (!eglMakeCurrent(edisp, esurf, esurf, ctx)) {
            logEgl("cleanup makeCurrent");
            return;
        }
    }
    if (eglGetCurrentContext() == ctx) {
        // Destroy the C++ painters first: their destructors delete the owned
        // programs/textures while this context is current.
        if (shellPainter_) {
            delete static_cast<GlesShellPainter*>(shellPainter_);
            shellPainter_ = nullptr;
        }
        if (textPainter_) {
            delete static_cast<GlesTextPainter*>(textPainter_);
            textPainter_ = nullptr;
        }
        if (textTexture_) {
            glDeleteTextures(1, &textTexture_);
            textTexture_ = 0;
        }
        if (overlayTexture_) {
            glDeleteTextures(1, &overlayTexture_);
            overlayTexture_ = 0;
        }
        if (subtitleTexture_) {
            glDeleteTextures(1, &subtitleTexture_);
            subtitleTexture_ = 0;
        }
        if (program_) {
            glDeleteProgram(program_);
            program_ = 0;
        }
        glUseProgram(0);
        glBindTexture(GL_TEXTURE_2D, 0);
        glActiveTexture(GL_TEXTURE0);
        eglMakeCurrent(edisp, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    }
}

void Surface::destroyEglResources() {
    auto* edisp = (EGLDisplay)eglDisplay_;
    auto* esurf = (EGLSurface)eglSurface_;
    auto* ctx = (EGLContext)eglContext_;
    if (edisp != nullptr && edisp != EGL_NO_DISPLAY) {
        eglMakeCurrent(edisp, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (esurf != nullptr && esurf != EGL_NO_SURFACE) eglDestroySurface(edisp, esurf);
        if (ctx != nullptr && ctx != EGL_NO_CONTEXT) eglDestroyContext(edisp, ctx);
        eglTerminate(edisp);
    }
    eglSurface_ = nullptr;
    eglContext_ = nullptr;
    eglDisplay_ = nullptr;
}

void Surface::destroyWaylandObjects() {
    auto* disp = (wl_display*)display_;
    if (readPrepared_ && disp) {
        wl_display_cancel_read(disp);
        readPrepared_ = false;
    }
    if (textModel_) {
        auto* tm = static_cast<wl_proxy*>(textModel_);
        if (imeActive_ && imeSeat_) {
            if (textModelOps().hideInputPanel >= 0)
                wl_proxy_marshal(tm, static_cast<uint32_t>(textModelOps().hideInputPanel));
            if (textModelOps().deactivate >= 0)
                wl_proxy_marshal(tm, static_cast<uint32_t>(textModelOps().deactivate),
                                 (wl_seat*)imeSeat_);
        }
        text_model_destroy((text_model*)textModel_);
        textModel_ = nullptr;
        imeSeat_ = nullptr;
        imeActive_ = false;
        imePanelVisible_ = false;
    }
    {
        Globals& globals = *sharedGlobals();
        if (globals.textModelFactory) {
            text_model_factory_destroy(globals.textModelFactory);
            globals.textModelFactory = nullptr;
        }
        globals.imeNeedsRecreate = false;
    }
    if (exported_) {
        wl_webos_exported_destroy((wl_webos_exported*)exported_);
        exported_ = nullptr;
    }
    if (webosShellSurface_) {
        wl_webos_shell_surface_destroy((wl_webos_shell_surface*)webosShellSurface_);
        webosShellSurface_ = nullptr;
    }
    if (shellSurface_) {
        wl_shell_surface_destroy((wl_shell_surface*)shellSurface_);
        shellSurface_ = nullptr;
    }
    // The EGL window surface is already destroyed; only now tear down the
    // Wayland EGL window and the surface it depends on.
    if (eglWindow_) {
        wl_egl_window_destroy((wl_egl_window*)eglWindow_);
        eglWindow_ = nullptr;
    }
    if (frameCallback_) {
        wl_callback_destroy((wl_callback*)frameCallback_);
        frameCallback_ = nullptr;
    }
    framePending_ = false;
    if (wlSurface_) {
        wl_surface_destroy((wl_surface*)wlSurface_);
        wlSurface_ = nullptr;
    }
    Globals& globals = *sharedGlobals();
    if (globals.owner == this) globals.owner = nullptr;
    for (SeatState* st : globals.seats) {
        if (!st) continue;
        if (st->keyboard) {
            if (wl_keyboard_get_version(st->keyboard) >= WL_KEYBOARD_RELEASE_SINCE_VERSION)
                wl_keyboard_release(st->keyboard);
            else
                wl_keyboard_destroy(st->keyboard);
            st->keyboard = nullptr;
        }
        if (st->seat && !st->removed) {
            if (wl_seat_get_version(st->seat) >= WL_SEAT_RELEASE_SINCE_VERSION)
                wl_seat_release(st->seat);
            else
                wl_seat_destroy(st->seat);
            st->seat = nullptr;
        }
        delete st;
    }
    globals.seats.clear();
    if (globals.textModelFactory) {
        text_model_factory_destroy(globals.textModelFactory);
        globals.textModelFactory = nullptr;
    }
    if (globals.webosForeign) {
        wl_webos_foreign_destroy((wl_webos_foreign*)globals.webosForeign);
        globals.webosForeign = nullptr;
    }
    if (globals.webosShell) {
        wl_webos_shell_destroy((wl_webos_shell*)globals.webosShell);
        globals.webosShell = nullptr;
    }
    if (globals.shell) {
        wl_shell_destroy((wl_shell*)globals.shell);
        globals.shell = nullptr;
    }
    if (globals.compositor) {
        wl_compositor_destroy((wl_compositor*)globals.compositor);
        globals.compositor = nullptr;
    }
    compositor_ = nullptr;
    webosShell_ = nullptr;
}

void Surface::flushDisplay() {
    auto* disp = (wl_display*)display_;
    if (!disp) return;
    // Best effort, no roundtrip and no spin: flush once and disconnect.
    (void)wl_display_flush(disp);
}

void Surface::disconnectDisplay() {
    auto* disp = (wl_display*)display_;
    if (disp) wl_display_disconnect(disp);
    display_ = nullptr;
}

void Surface::close() {
    if (closed_) return;
    stopRendering();
    releaseMediaBinding();
    releaseGlResources();
    destroyEglResources();
    destroyWaylandObjects();
    flushDisplay();
    disconnectDisplay();
    {
        std::lock_guard<std::mutex> lock(handlerMutex_);
        closeHandler_ = nullptr;
        fatalDisplayHandler_ = nullptr;
    }
    closed_ = true;
}

bool Surface::render() {
    if (renderingStopped_.load() || closed_) return false;
    frameSource_ = FrameSource::Hello;
    lastPaint_.clear();
    // Transparent clear: the exported video plane is composited BELOW this
    // EGL surface, so an opaque clear hides the picture entirely.
    glClearColor(kClearR / 255.0f, kClearG / 255.0f, kClearB / 255.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    if (!program_ || !textTexture_ || textW_ <= 0) return true;
    glDisable(GL_DEPTH_TEST);
    glEnable(GL_BLEND);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glUseProgram(program_);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, textTexture_);
    // Quad at bottom-left (left margin 88px = safe-x, clear of center).
    float x0 = -1.0f + 176.0f / width_, x1 = x0 + 2.0f * (float)textW_ / width_;
    float y0 = -1.0f + 80.0f / height_, y1 = y0 + 2.0f * (float)textH_ / height_;
    const float verts[] = {x0, y0, x1, y0, x0, y1, x1, y1};
    const float uvs[] = {0, 1, 1, 1, 0, 0, 1, 0}; // texture row 0 is top
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, verts);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 0, uvs);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    drawOverlayQuad();
    glDisable(GL_BLEND);
    glDisableVertexAttribArray(0);
    glDisableVertexAttribArray(1);
    return true;
}

void Surface::drawOverlayQuad() {
    std::vector<uint8_t> px;
    int ow = 0, oh = 0, ox = 0, oy = 0;
    bool present = false;
    {
        std::lock_guard<std::mutex> lock(overlayMutex_);
        present = overlayPresent_;
        if (present) {
            px = overlayPixels_;
            ow = overlayW_; oh = overlayH_; ox = overlayX_; oy = overlayY_;
        }
    }
    if (!program_ || !present || ow <= 0 || oh <= 0) return;
    if (!overlayTexture_) glGenTextures(1, &overlayTexture_);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, overlayTexture_);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, ow, oh, 0, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    const ClipRect q = clipRect(ox, oy, ow, oh, width_, height_);
    const float verts[] = {q.x0, q.y0, q.x1, q.y0, q.x0, q.y1, q.x1, q.y1};
    const float uvs[] = {0, 1, 1, 1, 0, 0, 1, 0};
    glEnable(GL_BLEND);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glUseProgram(program_);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, verts);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 0, uvs);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisableVertexAttribArray(0);
    glDisableVertexAttribArray(1);
}

bool Surface::renderFrame() {
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    const bool ok = render();
    renderTiming_.add(std::chrono::duration<double, std::milli>(Clock::now() - start).count());
    return ok;
}

bool Surface::renderFramePlayback() { return renderFramePlayback({}); }

bool Surface::renderFramePlayback(std::span<const ui::PaintRect> paint) {
    return renderFramePlayback(paint, {});
}

void Surface::drawGlyphs(std::span<const ui::GlyphQuad> glyphs) {
    if (glyphs.empty() || glyphAtlas_ == nullptr) return;
    auto* painter = static_cast<GlesTextPainter*>(textPainter_);
    if (painter == nullptr) {
        painter = new GlesTextPainter();
        textPainter_ = painter;
    }
    // A failed atlas upload leaves the frame without text rather than with
    // stale quads; /state's font.backend still reports FreeType.
    if (!painter->sync(*glyphAtlas_)) return;
    painter->draw(width_, height_, glyphs);
}

bool Surface::renderFramePlayback(std::span<const ui::PaintRect> paint,
                                  std::span<const ui::GlyphQuad> glyphs) {
    if (renderingStopped_.load() || closed_) return false;
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    frameSource_ = FrameSource::Playback;
    lastPaint_.clear(); // the shell paint no longer describes the back buffer
    lastGlyphs_.clear();
    glClearColor(kPlaybackClearR / 255.0f, kPlaybackClearG / 255.0f,
                 kPlaybackClearB / 255.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    bool ok = true;
    // Subtitles sit above the exported video plane and below the HUD: the
    // picture is what the viewer reads first, the transport UI paints over it.
    drawSubtitleQuad();
    if (!paint.empty()) {
        GlesShellPainter* painter = shellPainter();
        ok = painter->init();
        if (ok) {
            glDisable(GL_DEPTH_TEST);
            painter->draw(width_, height_, paint);
        }
    }
    drawGlyphs(glyphs); // real type above the panel rectangles
    drawOverlayQuad();
    glDisable(GL_BLEND);
    renderTiming_.add(std::chrono::duration<double, std::milli>(Clock::now() - start).count());
    return ok;
}

bool Surface::renderFrame(std::span<const ui::PaintRect> paint) {
    return renderFrame(paint, {});
}

bool Surface::renderFrame(std::span<const ui::PaintRect> paint,
                          std::span<const ui::GlyphQuad> glyphs) {
    if (renderingStopped_.load() || closed_) return false;
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    frameSource_ = FrameSource::Shell;
    // Use the tile clear for a plain, opaque canvas. Playback still uses
    // its own transparent surface.
    if (!paint.empty() && paint.front().rect == ui::Rect{0, 0, width_, height_} &&
        paint.front().alpha == 255 && paint.front().decoration == ui::Decoration::Plain &&
        paint.front().radius == 0 && paint.front().gradient == ui::GradientDir::None &&
        paint.front().icon == ui::IconKind::None && !paint.front().borderAlpha) {
        const auto color = paint.front().color;
        glClearColor(color.r / 255.f, color.g / 255.f, color.b / 255.f, 1.f);
        paint = paint.subspan(1);
    } else {
        glClearColor(kClearR / 255.f, kClearG / 255.f, kClearB / 255.f, 0.f);
    }
    glClear(GL_COLOR_BUFFER_BIT);
    GlesShellPainter* painter = shellPainter();
    const bool ok = painter->init();
    if (ok) {
        glDisable(GL_DEPTH_TEST);
        painter->draw(width_, height_, paint);
        drawGlyphs(glyphs);
        drawOverlayQuad();
        glDisable(GL_BLEND);
        glDisableVertexAttribArray(0);
        glDisableVertexAttribArray(1);
    }
    renderTiming_.add(std::chrono::duration<double, std::milli>(Clock::now() - start).count());
    return ok;
}

GlesShellPainter* Surface::shellPainter() {
    auto* painter = static_cast<GlesShellPainter*>(shellPainter_);
    if (!painter) {
        painter = new GlesShellPainter();
        shellPainter_ = painter;
    }
    return painter;
}

void Surface::presentFrame() {
    if (renderingStopped_.load() || closed_) return;
    if (!eglDisplay_ || !eglSurface_) {
        handleFatalDisplay("present without a display surface");
        return;
    }
    using Clock = std::chrono::steady_clock;
    const auto swapStart = Clock::now();
    // Arm a fresh Wayland frame callback right before swap so the next loop
    // iteration wakes up cleanly on the very next vsync.
    if (wlSurface_) {
        if (frameCallback_) {
            wl_callback_destroy((wl_callback*)frameCallback_);
            frameCallback_ = nullptr;
        }
        framePending_ = false;
        wl_callback* cb = wl_surface_frame((wl_surface*)wlSurface_);
        if (cb) {
            wl_callback_add_listener(cb, &kFrameCallbackListener, this);
            frameCallback_ = cb;
            framePending_ = true;
        }
    }
    bool ok = false;
    EGLint eglError = EGL_SUCCESS;
    if (eglSwapBuffers((EGLDisplay)eglDisplay_, (EGLSurface)eglSurface_)) {
        ++frames_;
        ok = true;
        presentErrorRun_ = 0;
    } else {
        ++presentErrors_;
        ++presentErrorRun_;
        eglError = eglGetError();
        if (presentErrors_ == 1) logEgl("eglSwapBuffers failed");
    }
    swapTiming_.add(std::chrono::duration<double, std::milli>(Clock::now() - swapStart).count());
    if (!ok && (fatalEglError(eglError) || presentErrorRun_ >= 3))
        handleFatalDisplay("eglSwapBuffers failed");
}

void Surface::drawFrame() {
    renderFrame();
    presentFrame();
}

void Surface::setOverlay(const std::vector<uint8_t>& rgba, int w, int h, int xPx, int yPx) {
    if (renderingStopped_.load() || closed_) return;
    std::lock_guard<std::mutex> lock(overlayMutex_);
    overlayPixels_ = rgba;
    overlayW_ = w;
    overlayH_ = h;
    overlayX_ = xPx;
    overlayY_ = yPx;
    overlayPresent_ = w > 0 && h > 0 && rgba.size() == (size_t)w * h * 4;
}

void Surface::clearOverlay() {
    std::lock_guard<std::mutex> lock(overlayMutex_);
    overlayPresent_ = false;
    overlayPixels_.clear();
}

void Surface::setSubtitleFrame(const player::SubtitleFrame& frame) {
    if (renderingStopped_.load() || closed_) return;
    std::lock_guard<std::mutex> lock(subtitleMutex_);
    subtitleKey_ = frame.key;
    subtitleSerial_ = frame.renderSerial;
    subtitlePresent_ = frame.visible && frame.width > 0 && frame.height > 0 &&
                       frame.rgba.size() == (size_t)frame.width * frame.height * 4u;
    if (!subtitlePresent_) {
        subtitlePixels_.clear(); // seek / off: the quad is withdrawn now
        return;
    }
    subtitlePixels_ = frame.rgba;
    subtitleW_ = frame.width;
    subtitleH_ = frame.height;
    subtitleX_ = frame.x;
    subtitleY_ = frame.y;
}

void Surface::setSubtitleLiftPx(int liftPx) {
    const float target = float(std::max(0, liftPx));
    std::lock_guard<std::mutex> lock(subtitleMutex_);
    if (std::abs(target - subtitleLiftTo_) < 0.5f) return;
    const auto now = std::chrono::steady_clock::now();
    float current = subtitleLiftTo_;
    if (subtitleLiftActive_) {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - subtitleLiftStart_).count();
        const float t = std::clamp(float(ms) / 180.0f, 0.0f, 1.0f);
        const float u = 1.0f - t;
        current = subtitleLiftFrom_ + (subtitleLiftTo_ - subtitleLiftFrom_) * (1.0f - u * u * u * u * u);
    }
    subtitleLiftFrom_ = current;
    subtitleLiftTo_ = target;
    subtitleLiftStart_ = now;
    subtitleLiftActive_ = true;
}

void Surface::drawSubtitleQuad() {
    std::vector<uint8_t> px;
    int ow = 0, oh = 0, ox = 0, oy = 0;
    bool present = false;
    bool upload = false;
    uint64_t serial = 0;
    player::SubtitleKey key;
    float liftPx = 0.0f;
    {
        std::lock_guard<std::mutex> lock(subtitleMutex_);
        present = subtitlePresent_;
        serial = subtitleSerial_;
        key = subtitleKey_;
        ow = subtitleW_;
        oh = subtitleH_;
        ox = subtitleX_;
        oy = subtitleY_;
        if (subtitleLiftActive_) {
            const float ms = std::chrono::duration<float, std::milli>(
                                 std::chrono::steady_clock::now() - subtitleLiftStart_)
                                 .count();
            const float t = std::clamp(ms / 180.0f, 0.0f, 1.0f);
            const float u = 1.0f - t;
            liftPx = subtitleLiftFrom_ + (subtitleLiftTo_ - subtitleLiftFrom_) * (1.0f - u * u * u * u * u);
            if (t >= 1.0f) subtitleLiftActive_ = false;
        } else {
            liftPx = subtitleLiftTo_;
        }
        // One composed overlay reaches the texture per frame at most, and only
        // when its identity or its serial changed: the same texture is drawn
        // again otherwise.
        upload = subtitleUploadNeeded(subtitleUploadedKey_, subtitleUploadedSerial_, key, serial);
        if (upload) px = subtitlePixels_;
    }
    if (!present || ow <= 0 || oh <= 0 || !program_) return;
    oy = std::max(0, oy - int(std::lround(liftPx)));
    if (!subtitleTexture_) glGenTextures(1, &subtitleTexture_);
    if (!subtitleTexture_) return;
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, subtitleTexture_);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    // The upload precedes the draw: the first frame of a new identity must
    // never be drawn from the texture the previous one left behind.
    if (upload) {
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, ow, oh, 0, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
        std::lock_guard<std::mutex> lock(subtitleMutex_);
        subtitleUploadedKey_ = key;
        subtitleUploadedSerial_ = serial;
    }
    const ClipRect q = clipRect(ox, oy, ow, oh, width_, height_);
    const float verts[] = {q.x0, q.y0, q.x1, q.y0, q.x0, q.y1, q.x1, q.y1};
    const float uvs[] = {0, 1, 1, 1, 0, 0, 1, 0};
    glEnable(GL_BLEND);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glUseProgram(program_);
    static unsigned cachedProgram = 0;
    static GLint cachedTexLoc = -1;
    if (cachedProgram != program_) {
        cachedProgram = program_;
        cachedTexLoc = glGetUniformLocation(program_, "tex");
    }
    if (cachedTexLoc >= 0) glUniform1i(cachedTexLoc, 0);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, verts);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 0, uvs);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisableVertexAttribArray(0);
    glDisableVertexAttribArray(1);
    if (const GLenum err = glGetError(); err != GL_NO_ERROR) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            std::fprintf(stderr, "silo-surface: subtitle quad GL error 0x%x\n", unsigned(err));
        }
    }
}

bool Surface::captureFramePNG(std::string& pngOut) {
    if (!eglDisplay_ || renderingStopped_.load() || closed_) return false;
    // main.cpp services /screenshot immediately after renderFrame() and before
    // presentFrame(), so the back buffer already holds the live Shell or
    // Playback frame without needing a redundant re-render.
    if (frameSource_ == FrameSource::Hello) render();
    return readGlesFramePng(width_, height_, pngOut);
}

void Surface::setRemoteKeyHandler(std::function<void(ui::RemoteKey)> handler) {
    std::lock_guard<std::mutex> lock(keyMutex_);
    remoteKeyHandler_ = std::move(handler);
}

void Surface::onKeyboardEnter(void* wlSurface) {
    if (wlSurface == wlSurface_)
        keyboardEnters_++;
    else
        keyboardOtherSurface_++;
}

void Surface::onKeyboardLeave(void* wlSurface) {
    if (wlSurface == wlSurface_) keyboardLeaves_++;
}

void Surface::onSeatKeyboard(bool present) {
    if (present)
        keyboardCount_++;
    else if (keyboardCount_.load() > 0)
        keyboardCount_--;
}

void Surface::onSeatBound() { seatCount_++; }

std::vector<uint32_t> Surface::recentRawCodes() const {
    std::lock_guard<std::mutex> lock(codeMutex_);
    return recentCodes_;
}

void Surface::onEvdevKey(uint32_t evdevCode, bool pressed, ui::FrameTime now, uint32_t seatId) {
    rawKeyEvents_++;
    {
        std::lock_guard<std::mutex> lock(codeMutex_);
        recentCodes_.insert(recentCodes_.begin(), evdevCode);
        if (recentCodes_.size() > 8) recentCodes_.resize(8);
        bool seen = false;
        for (auto& entry : codeCounts_) {
            if (entry.first != evdevCode) continue;
            ++entry.second;
            seen = true;
            break;
        }
        if (!seen && pressed) codeCounts_.emplace_back(evdevCode, 1);
    }
    lastKeySeat_ = seatId;
    const auto key = remoteInput_.onKey(evdevCode, pressed, now);
    if (!key) return;
    semanticKeyEvents_++;
    std::function<void(ui::RemoteKey)> handler;
    {
        std::lock_guard<std::mutex> lock(keyMutex_);
        handler = remoteKeyHandler_;
    }
    if (handler) handler(*key);
}

void Surface::resetRemoteInput() { remoteInput_.reset(); }

void Surface::onFrameDone(void* callback) {
    if (callback == frameCallback_) {
        frameCallback_ = nullptr;
        framePending_ = false;
    }
    if (callback) wl_callback_destroy((wl_callback*)callback);
}

void Surface::waitForVSync(int maxWaitMs) {
    if (renderingStopped_.load() || closed_ || displayLost_.load()) return;
    if (!framePending_) {
        dispatchEvents(0);
        return;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(maxWaitMs);
    while (framePending_ && !renderingStopped_.load() && !closed_ && !displayLost_.load()) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) break;
        const int remMs = std::max(
            1, static_cast<int>(
                   std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count()));
        dispatchEvents(remMs);
    }
    // Drain any remaining queued input events non-blockingly.
    if (!renderingStopped_.load() && !closed_ && !displayLost_.load()) dispatchEvents(0);
}

void Surface::dispatchEvents(int timeoutMs) {
    if (renderingStopped_.load() || closed_) return;
    auto* disp = (wl_display*)display_;
    if (!disp) return;
    if (displayLost_.load()) return;
    if (wl_display_get_error(disp) != 0) {
        handleFatalDisplay("wayland display error");
        return;
    }
    if (wl_display_prepare_read(disp) != 0) {
        if (wl_display_dispatch_pending(disp) < 0) handleFatalDisplay("wayland dispatch failed");
        return;
    }
    readPrepared_ = true;
    if (wl_display_flush(disp) < 0 && errno != EAGAIN) {
        wl_display_cancel_read(disp);
        readPrepared_ = false;
        handleFatalDisplay("wayland flush failed");
        return;
    }
    struct pollfd pfd{wl_display_get_fd(disp), POLLIN, 0};
    const int r = poll(&pfd, 1, timeoutMs);
    if (r > 0 && (pfd.revents & POLLIN)) {
        if (wl_display_read_events(disp) < 0) {
            readPrepared_ = false;
            handleFatalDisplay("wayland read failed");
            return;
        }
        readPrepared_ = false;
    } else {
        wl_display_cancel_read(disp);
        readPrepared_ = false;
    }
    if (r > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
        handleFatalDisplay("wayland connection lost");
        return;
    }
    if (wl_display_dispatch_pending(disp) < 0) handleFatalDisplay("wayland dispatch failed");
}

} // namespace platform
