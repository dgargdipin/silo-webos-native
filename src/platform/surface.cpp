// Wayland/EGL hello surface (M0 Task 5). Mirrors Kodi's webOS pattern
// (docs/kodi-reference.md §5/§8): wl_display from runtime env, webOS
// shell surface (appId/displayAffinity properties, fullscreen state),
// EGL via the Wayland platform display, GLES2 clear + textured quad.
// Sysroot EGL/GLES are link-only stubs; the TV provides real libs at
// runtime (R10) — this file is the on-device ABI smoke test.
#define WL_EGL_PLATFORM 1

#include "surface.hpp"

#include <unistd.h>

#include "platform/remote_input.hpp"

#include <chrono>

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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

namespace platform {
namespace {

void logEgl(const char* where) {
    std::fprintf(stderr, "silo-surface: %s EGL error 0x%x\n", where, (unsigned)eglGetError());
}

// Minimal 5x7 bitmap font for the characters the version label can
// contain (hex gitdescribe + "silo"/"ffmpeg" + dotted version).
// Rows are 5-bit MSB-first; unknown characters render blank.
const std::unordered_map<char, std::array<uint8_t, 7>>& font() {
    static const std::unordered_map<char, std::array<uint8_t, 7>> f = {
        {' ', {0, 0, 0, 0, 0, 0, 0}},
        {'.', {0, 0, 0, 0, 0, 12, 12}},
        {'-', {0, 0, 0, 14, 0, 0, 0}},
        {'+', {0, 4, 4, 14, 4, 4, 0}},
        {':', {0, 4, 0, 0, 0, 4, 0}},
        {'_', {0, 0, 0, 0, 0, 0, 31}},
        {'/', {1, 2, 2, 4, 8, 8, 16}},
        {'0', {14, 17, 19, 21, 25, 17, 14}},
        {'1', {4, 12, 4, 4, 4, 4, 14}},
        {'2', {14, 17, 1, 6, 8, 16, 31}},
        {'3', {31, 2, 4, 2, 1, 17, 14}},
        {'4', {2, 6, 10, 18, 31, 2, 2}},
        {'5', {31, 16, 30, 1, 1, 17, 14}},
        {'6', {6, 8, 16, 30, 17, 17, 14}},
        {'7', {31, 1, 2, 4, 8, 8, 8}},
        {'8', {14, 17, 17, 14, 17, 17, 14}},
        {'9', {14, 17, 17, 15, 1, 2, 12}},
        {'a', {0, 0, 14, 1, 15, 17, 15}},
        {'b', {16, 16, 30, 17, 17, 17, 30}},
        {'c', {0, 0, 14, 17, 16, 17, 14}},
        {'d', {1, 1, 15, 17, 17, 17, 15}},
        {'e', {0, 0, 14, 17, 31, 16, 14}},
        {'f', {6, 9, 8, 30, 8, 8, 8}},
        {'i', {4, 0, 12, 4, 4, 4, 14}},
        {'l', {12, 4, 4, 4, 4, 4, 14}},
        {'m', {0, 0, 26, 21, 21, 21, 21}},
        {'o', {0, 0, 14, 17, 17, 17, 14}},
        {'s', {0, 0, 15, 16, 14, 1, 30}},
        {'v', {0, 0, 17, 17, 17, 10, 4}},
        {'S', {15, 16, 16, 14, 1, 1, 30}},
        {'I', {14, 4, 4, 4, 4, 4, 14}},
        {'L', {16, 16, 16, 16, 16, 16, 31}},
        {'O', {14, 17, 17, 17, 17, 17, 14}},
    };
    return f;
}

std::vector<uint8_t> renderTextRGBA(const std::string& text, int& w, int& h) {
    constexpr int kScale = 4;
    constexpr int kGlyphW = 5 * kScale, kGlyphH = 7 * kScale, kAdvance = 6 * kScale;
    w = (int)text.size() * kAdvance;
    h = kGlyphH;
    std::vector<uint8_t> px((size_t)w * h * 4, 0);
    const auto& f = font();
    for (size_t ci = 0; ci < text.size(); ++ci) {
        auto it = f.find(text[ci]);
        if (it == f.end()) continue;
        for (int row = 0; row < 7; ++row)
            for (int col = 0; col < 5; ++col)
                if (it->second[row] & (1u << (4 - col)))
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

// Minimal PNG writer: RGBA8, DEFLATE stored blocks (no compression).
// Avoids vendoring stb_image_write for a single screenshot path;
// Task 6 can swap in a real encoder behind captureFramePNG().
void put32(std::string& s, uint32_t v) {
    s.push_back(char(v >> 24)); s.push_back(char(v >> 16));
    s.push_back(char(v >> 8)); s.push_back(char(v));
}
uint32_t crc32(const uint8_t* data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int k = 0; k < 8; ++k) crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(crc & 1));
    }
    return crc ^ 0xFFFFFFFFu;
}
uint32_t adler32(const uint8_t* data, size_t len) {
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < len; ++i) { a = (a + data[i]) % 65521; b = (b + a) % 65521; }
    return (b << 16) | a;
}
void putChunk(std::string& png, const char type[4], const std::string& payload) {
    put32(png, (uint32_t)payload.size());
    size_t crcStart = png.size();
    png.append(type, 4);
    png += payload;
    put32(png, crc32((const uint8_t*)png.data() + crcStart, 4 + payload.size()));
}
std::string encodePNG(const std::vector<uint8_t>& rgbaTopDown, int w, int h) {
    std::string raw;
    raw.reserve((size_t)h * (1 + (size_t)w * 4));
    for (int y = 0; y < h; ++y) {
        raw.push_back(0); // filter: none
        raw.append((const char*)&rgbaTopDown[(size_t)y * w * 4], (size_t)w * 4);
    }
    std::string z;
    z.push_back(char(0x78)); z.push_back(char(0x01)); // zlib, no/low compression
    for (size_t off = 0; off < raw.size();) {
        size_t n = raw.size() - off < 65535 ? raw.size() - off : 65535;
        z.push_back(off + n >= raw.size() ? char(1) : char(0)); // BFINAL, stored
        uint16_t len = (uint16_t)n;
        z.push_back(char(len)); z.push_back(char(len >> 8));
        uint16_t nlen = (uint16_t)~len;
        z.push_back(char(nlen)); z.push_back(char(nlen >> 8));
        z.append(raw, off, n);
        off += n;
    }
    put32(z, adler32((const uint8_t*)raw.data(), raw.size()));

    std::string png("\x89PNG\r\n\x1a\n", 8);
    std::string ihdr;
    put32(ihdr, (uint32_t)w); put32(ihdr, (uint32_t)h);
    ihdr.push_back(char(8)); ihdr.push_back(char(6)); // RGBA8
    ihdr.push_back(0); ihdr.push_back(0); ihdr.push_back(0);
    putChunk(png, "IHDR", ihdr);
    putChunk(png, "IDAT", z);
    putChunk(png, "IEND", "");
    return png;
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

struct Globals {
    wl_compositor* compositor = nullptr;
    wl_shell* shell = nullptr;
    wl_webos_shell* webosShell = nullptr;
    wl_webos_foreign* webosForeign = nullptr;
    wl_seat* seat = nullptr;
    wl_keyboard* keyboard = nullptr;
    Surface* owner = nullptr;
};

void keyboardKeymap(void*, wl_keyboard*, uint32_t, int fd, uint32_t) {
    if (fd >= 0) close(fd); // we never read the keymap
}
void keyboardEnter(void* data, wl_keyboard*, uint32_t, wl_surface*, wl_array*) {
    if (auto* g = static_cast<Globals*>(data); g->owner) g->owner->resetRemoteInput();
}
void keyboardLeave(void* data, wl_keyboard*, uint32_t, wl_surface*) {
    // A held OK must not turn into an action after focus loss.
    if (auto* g = static_cast<Globals*>(data); g->owner) g->owner->resetRemoteInput();
}
void keyboardKey(void* data, wl_keyboard*, uint32_t, uint32_t, uint32_t key, uint32_t state) {
    auto* g = static_cast<Globals*>(data);
    if (!g->owner) return;
    g->owner->onEvdevKey(key, state == WL_KEYBOARD_KEY_STATE_PRESSED,
                         std::chrono::steady_clock::now());
}
void keyboardModifiers(void*, wl_keyboard*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) {}
void keyboardRepeatInfo(void*, wl_keyboard*, int32_t, int32_t) {}

void seatCapabilities(void* data, wl_seat* seat, uint32_t caps) {
    auto* g = static_cast<Globals*>(data);
    const bool hasKeyboard = (caps & WL_SEAT_CAPABILITY_KEYBOARD) != 0;
    static const wl_keyboard_listener kbListener{keyboardKeymap, keyboardEnter, keyboardLeave,
                                                 keyboardKey, keyboardModifiers, keyboardRepeatInfo};
    if (hasKeyboard && !g->keyboard) {
        g->keyboard = wl_seat_get_keyboard(seat);
        if (g->keyboard) wl_keyboard_add_listener(g->keyboard, &kbListener, g);
    } else if (!hasKeyboard && g->keyboard) {
        if (wl_keyboard_get_version(g->keyboard) >= WL_KEYBOARD_RELEASE_SINCE_VERSION)
            wl_keyboard_release(g->keyboard);
        else
            wl_keyboard_destroy(g->keyboard);
        g->keyboard = nullptr;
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
    else if (std::strcmp(iface, wl_seat_interface.name) == 0) {
        static const wl_seat_listener seatListener{seatCapabilities, seatName};
        g->seat = (wl_seat*)wl_registry_bind(reg, name, &wl_seat_interface, version < 5 ? version : 5);
        wl_seat_add_listener(g->seat, &seatListener, g);
    }
}
void registryRemover(void*, wl_registry*, uint32_t) {}

void onStateChanged(void*, wl_webos_shell_surface*, uint32_t state) {
    std::fprintf(stderr, "silo-surface: webos shell state %u\n", state);
}
void onPositionChanged(void*, wl_webos_shell_surface*, int32_t x, int32_t y) {
    std::fprintf(stderr, "silo-surface: exposed at %d,%d\n", x, y);
}
void onClose(void*, wl_webos_shell_surface*) { std::fprintf(stderr, "silo-surface: close requested\n"); }
void onExposed(void*, wl_webos_shell_surface*, wl_array* rects) {
    std::fprintf(stderr, "silo-surface: exposed (%zu bytes)\n", (size_t)rects->size);
}
void onStateAbout(void*, wl_webos_shell_surface*, uint32_t) {}
void onAddonStatus(void*, wl_webos_shell_surface*, uint32_t) {}

void onWindowIdAssigned(void* data, wl_webos_exported*, const char* window_id, uint32_t exported_type) {
    if (data) static_cast<Surface*>(data)->onExportedWindowId(window_id, exported_type);
}

} // namespace

std::string Surface::exportedWindowId() const {
    std::lock_guard<std::mutex> lock(exportedMutex_);
    return exportedWindowId_;
}

void Surface::onExportedWindowId(const char* windowId, uint32_t exportedType) {
    {
        std::lock_guard<std::mutex> lock(exportedMutex_);
        exportedWindowId_ = windowId ? windowId : "";
    }
    exportedReady_.store(true);
    std::fprintf(stderr, "silo-surface: exported window id assigned type=%u id=%s\n",
                 exportedType, exportedWindowId_.c_str());
    // Full-frame crop/upscale regions (Kodi SetExportedWindow pattern):
    // original == source == destination == whole surface.
    if (exported_ && compositor_) {
        auto* exp = (wl_webos_exported*)exported_;
        auto* comp = (wl_compositor*)compositor_;
        wl_region* orig = wl_compositor_create_region(comp);
        wl_region* src = wl_compositor_create_region(comp);
        wl_region* dst = wl_compositor_create_region(comp);
        wl_region_add(orig, 0, 0, width_, height_);
        wl_region_add(src, 0, 0, width_, height_);
        wl_region_add(dst, 0, 0, width_, height_);
        wl_webos_exported_set_crop_region(exp, orig, src, dst);
        wl_region_destroy(orig);
        wl_region_destroy(src);
        wl_region_destroy(dst);
    }
}

bool Surface::init(const std::string& versionText) {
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
    wl_display_roundtrip(disp);
    wl_registry_destroy(reg);
    if (!globals.compositor) { std::fprintf(stderr, "silo-surface: no wl_compositor\n"); return false; }

    wl_surface* surf = wl_compositor_create_surface(globals.compositor);
    wlSurface_ = surf;
    compositor_ = globals.compositor;

    wl_egl_window* eglWin = wl_egl_window_create(surf, width_, height_);
    eglWindow_ = eglWin;

    if (globals.webosShell) {
        wl_webos_shell_surface* ws = wl_webos_shell_get_shell_surface(globals.webosShell, surf);
        static const wl_webos_shell_surface_listener l{
            onStateChanged, onPositionChanged, onClose, onExposed, onStateAbout, onAddonStatus};
        wl_webos_shell_surface_add_listener(ws, &l, nullptr);
        const char* appId = std::getenv("APPID");
        if (!appId || !*appId) appId = kAppId;
        const char* dispId = std::getenv("DISPLAY_ID");
        if (!dispId || !*dispId) dispId = "0";
        wl_webos_shell_surface_set_property(ws, "appId", appId);
        wl_webos_shell_surface_set_property(ws, "displayAffinity", dispId);
        wl_webos_shell_surface_set_property(ws, "_WEBOS_ACCESS_POLICY_KEYS_GUIDE", "true");
        wl_webos_shell_surface_set_property(ws, "_WEBOS_ACCESS_POLICY_KEYS_BACK", "true");
        wl_webos_shell_surface_set_state(ws, WL_WEBOS_SHELL_SURFACE_STATE_FULLSCREEN);
    } else if (globals.shell) {
        wl_shell_surface* sh = wl_shell_get_shell_surface(globals.shell, surf);
        wl_shell_surface_set_class(sh, kAppId);
        wl_shell_surface_set_title(sh, "Silo");
        wl_shell_surface_set_toplevel(sh);
    }

    // Exported video plane (M1): ask the compositor for a video_object
    // window id on this surface; the pipeline Load payload carries it.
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
    if (edisp == EGL_NO_DISPLAY) { logEgl("getDisplay"); return false; }
    if (!eglInitialize(edisp, nullptr, nullptr) || eglGetError() != EGL_SUCCESS) { logEgl("initialize"); return false; }
    eglDisplay_ = edisp;
    const char* exts = eglQueryString(edisp, EGL_EXTENSIONS);
    std::fprintf(stderr, "silo-surface: EGL extensions: %s\n", exts ? exts : "(null)");

    EGLint cfgAttrs[] = {EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                         EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                         EGL_NONE};
    EGLConfig cfg; EGLint ncfg = 0;
    if (!eglChooseConfig(edisp, cfgAttrs, &cfg, 1, &ncfg) || ncfg < 1) { logEgl("chooseConfig"); return false; }
    EGLint ctxAttrs[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    EGLContext ctx = eglCreateContext(edisp, cfg, EGL_NO_CONTEXT, ctxAttrs);
    if (ctx == EGL_NO_CONTEXT) { logEgl("createContext"); return false; }
    EGLSurface esurf = eglCreateWindowSurface(edisp, cfg, (EGLNativeWindowType)eglWin, nullptr);
    if (esurf == EGL_NO_SURFACE) { logEgl("createWindowSurface"); return false; }
    eglSurface_ = esurf; eglContext_ = ctx;
    if (!eglMakeCurrent(edisp, esurf, esurf, ctx)) { logEgl("makeCurrent"); return false; }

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
    glAttachShader(program_, buildShader(GL_VERTEX_SHADER, kVert));
    glAttachShader(program_, buildShader(GL_FRAGMENT_SHADER, kFrag));
    glBindAttribLocation(program_, 0, "pos");
    glBindAttribLocation(program_, 1, "uv");
    glLinkProgram(program_);
    GLint linked = 0; glGetProgramiv(program_, GL_LINK_STATUS, &linked);
    if (!linked) { char buf[512]; glGetProgramInfoLog(program_, sizeof(buf), nullptr, buf); std::fprintf(stderr, "silo-surface: program log: %s\n", buf); return false; }

    wl_surface_commit(surf);
    wl_display_roundtrip(disp);
    std::fprintf(stderr, "silo-surface: init ok (%dx%d, text %dx%d)\n", width_, height_, tw, th);
    return true;
}

bool Surface::render() {
    // Transparent clear: the exported video plane is composited BELOW this
    // EGL surface, so an opaque clear hides the picture entirely.
    glClearColor(kClearR / 255.0f, kClearG / 255.0f, kClearB / 255.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    if (!program_ || !textTexture_ || textW_ <= 0) return true;
    glDisable(GL_DEPTH_TEST);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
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
    // Overlay quad (subtitle bitmap) above the exported video plane.
    {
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
        if (present && ow > 0 && oh > 0) {
            if (!overlayTexture_) glGenTextures(1, &overlayTexture_);
            glBindTexture(GL_TEXTURE_2D, overlayTexture_);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, ow, oh, 0, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
            const float ox0 = -1.0f + 2.0f * (float)ox / width_;
            const float ox1 = -1.0f + 2.0f * (float)(ox + ow) / width_;
            // GL y up: image top row at oy from top.
            const float oy1 = 1.0f - 2.0f * (float)oy / height_;
            const float oy0 = 1.0f - 2.0f * (float)(oy + oh) / height_;
            const float overts[] = {ox0, oy0, ox1, oy0, ox0, oy1, ox1, oy1};
            const float ouv[] = {0, 1, 1, 1, 0, 0, 1, 0};
            glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, overts);
            glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 0, ouv);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        }
    }
    glDisable(GL_BLEND);
    glDisableVertexAttribArray(0);
    glDisableVertexAttribArray(1);
    return true;
}

void Surface::drawFrame() {
    using Clock = std::chrono::steady_clock;
    const auto renderStart = Clock::now();
    render();
    renderTiming_.add(std::chrono::duration<double, std::milli>(Clock::now() - renderStart).count());
    const auto swapStart = Clock::now();
    if (eglSwapBuffers((EGLDisplay)eglDisplay_, (EGLSurface)eglSurface_)) {
        ++frames_;
    } else {
        ++presentErrors_;
        if (presentErrors_ == 1) logEgl("eglSwapBuffers failed");
    }
    swapTiming_.add(std::chrono::duration<double, std::milli>(Clock::now() - swapStart).count());
}

void Surface::setOverlay(const std::vector<uint8_t>& rgba, int w, int h, int xPx, int yPx) {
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

bool Surface::captureFramePNG(std::string& pngOut) {
    if (!eglDisplay_) return false;
    render();
    glFinish();
    std::vector<uint8_t> bottomUp((size_t)width_ * height_ * 4);
    glReadPixels(0, 0, width_, height_, GL_RGBA, GL_UNSIGNED_BYTE, bottomUp.data());
    if (glGetError() != GL_NO_ERROR) { logEgl("readPixels"); return false; }
    std::vector<uint8_t> topDown(bottomUp.size());
    size_t stride = (size_t)width_ * 4;
    for (int y = 0; y < height_; ++y)
        std::memcpy(&topDown[(size_t)y * stride], &bottomUp[(size_t)(height_ - 1 - y) * stride], stride);
    pngOut = encodePNG(topDown, width_, height_);
    return true;
}

void Surface::setRemoteKeyHandler(std::function<void(ui::RemoteKey)> handler) {
    std::lock_guard<std::mutex> lock(keyMutex_);
    remoteKeyHandler_ = std::move(handler);
}

void Surface::onEvdevKey(uint32_t evdevCode, bool pressed, ui::FrameTime now) {
    const auto key = remoteInput_.onKey(evdevCode, pressed, now);
    if (!key) return;
    std::function<void(ui::RemoteKey)> handler;
    {
        std::lock_guard<std::mutex> lock(keyMutex_);
        handler = remoteKeyHandler_;
    }
    if (handler) handler(*key);
}

void Surface::resetRemoteInput() { remoteInput_.reset(); }

void Surface::dispatchEvents(int timeoutMs) {
    auto* disp = (wl_display*)display_;
    if (!disp) return;
    if (wl_display_prepare_read(disp) != 0) { wl_display_dispatch_pending(disp); return; }
    wl_display_flush(disp);
    struct pollfd pfd{wl_display_get_fd(disp), POLLIN, 0};
    int r = poll(&pfd, 1, timeoutMs);
    if (r > 0 && (pfd.revents & POLLIN)) wl_display_read_events(disp);
    else wl_display_cancel_read(disp);
    wl_display_dispatch_pending(disp); // run the events just read
}

} // namespace platform
