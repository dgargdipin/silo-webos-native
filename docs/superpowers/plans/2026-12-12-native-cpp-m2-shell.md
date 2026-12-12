# Native C++ Port — M2 Shell, Debug API, and OpenWiki Implementation Plan

> **For Pi:** Use `superpowers:executing-plans` to implement this plan task by task. Each task has a test, an acceptance gate, and a commit.

**Goal** — Ship a minimal native shell with deterministic layout and remote focus, observable through the three debug endpoints and testable in Docker while the TV is unavailable.

**Architecture** — A retained `ui::Element` tree owns styles and logical geometry. Platform code normalizes remote input into a bounded queue. The frame thread applies the keys, samples focus easing, renders the shell, and publishes a value snapshot to the debug server. The device and optional Mesa harness share the GLES2 renderer, and the default Docker suite uses a software renderer that consumes the same paint commands.

**Tech Stack** — C++20, CMake, doctest, vendored cpp-httplib and nlohmann/json, Wayland + EGL/GLES2, Python 3 standard library for golden comparison and tunnel QA, and Pi’s OpenWiki tools.

**Spec** — [Native C++ port design](../specs/2026-12-11-native-cpp-port-design.md), especially §§3, 5, 5.1, 5.2, 6, 7, and 9. Use the existing M1 spike as the compatibility baseline.

## Global Constraints

- Use the **1920×1080** logical UI canvas on LG OLED48C46LA. Cross-build `arm-webos-linux-gnueabi`, 32-bit Cortex-A53 softfp, and package with the existing dev-mode IPK workflow.
- Keep the one `shell` route. Home rails, HUD traversal, and menu restoration are fixtures. M3 owns real screens, Skyline’s **150 ms** rest and crossfade, and the on-screen keyboard. M4 owns player chrome. Use the existing bitmap font for the shell labels and leave production FreeType/HarfBuzz shaping to the screen work.
- Aim for **60 fps** on the panel. Focus easing changes paint transforms only. Measure panel smoothness in the deferred pass and leave numeric performance budgets to M5.
- Keep the debug listener inert until both `debugapi.enabled` and a fresh `debugapi.token` are present. Bind loopback by default. `debugapi.lan` is the additional LAN opt-in. Authenticate every endpoint and keep tokens out of logs, captures, commits, and IPKs.
- Preserve the M1 spike launch controls, exported video plane, subtitle overlay, and existing debug fields used by its scripts. The shell and debug work can proceed while the M1 TV gates are held.
- The default Docker build must work without EGL/GLES, a display server, or a TV. The required host leak gate is ASan/UBSan/LSan plus Valgrind with zero findings. Mesa has its own acceptance decision.
- Record outcomes in `progress.md`. PM updates the parity checklist, the Lead reviews the final implementation diff, and the owner supplies the deferred panel verdict before milestone close or gives an explicit disposition.

## Review Focus

1. **Late or unavailable focus targets** — An arrow press protects a valid current selection from late shelf data. Hidden, clipped, removed, and disabled targets cannot trap focus. Task 3 tests landing, fallback, and invoker restoration.
2. **Held OK across focus loss** — Leaving and re-entering the Wayland surface cannot turn an old release into an activation. A completed hold produces exactly one action. Task 4 tests both paths.
3. **Input bursts and HTTP polling** — Accepted keys remain FIFO when clients poll state concurrently. Overflow returns an error, and each published focus ID resolves within the same snapshot. Task 4 tests queue bounds and snapshot consistency.
4. **Capture racing a frame or shutdown** — Screenshots come from the rendered back buffer on the owning thread. A replacement request never receives the previous request’s pixels. Task 5 tests capture identity, timeout, and stop.
5. **Over-constrained layout** — Fixed card sizes survive overflow, clips stay within their parent, and flexible siblings divide odd pixels deterministically. Task 2 tests all three. Task 6 confirms that the image comparison rejects a displaced card.

## File Structure

| Files | Responsibility |
|---|---|
| `src/ui/element.{hpp,cpp}`, `src/ui/layout.{hpp,cpp}` | Tree, styles, geometry, and integer layout |
| `src/ui/input.hpp`, `src/ui/focus.{hpp,cpp}`, `src/ui/shell.{hpp,cpp}` | Semantic keys, focus graph and easing, and the single interactive route |
| `src/ui/shell_paint.{hpp,cpp}` | Shell paint commands and fixed bitmap labels |
| `src/platform/remote_input.{hpp,cpp}`, `src/platform/surface.{hpp,cpp}` | Wayland key normalization, device context, frame presentation, and existing spike overlay |
| `src/platform/debug_server.{hpp,cpp}`, `src/platform/shell_runtime.{hpp,cpp}` | Existing HTTP transport, frame-owned shell session, and debug snapshot construction |
| `src/platform/frame_png.{hpp,cpp}`, `src/platform/software_frame.{hpp,cpp}`, `src/platform/gles_shell.{hpp,cpp}` | Shared PNG encoding, default host rasterizer, and device/Mesa renderer |
| `src/platform/headless_shell.{hpp,cpp}`, `src/platform/mesa_context.{hpp,cpp}` | Host shell loop and opt-in offscreen EGL context |
| `src/main.cpp`, `CMakeLists.txt` | App wiring and target source selection |
| `tests/unit/`, `tests/fixtures/m2/` | Unit and loopback integration cases, deterministic fixtures, and reviewed goldens |
| `tools/tv_assert_shell.py`, `docs/qa/2026-12-12-native-m2-tv.md`, `openwiki/` | Reusable tunnel assertions, deferred TV runbook, and onboarding |

Run `tools/host-build.sh -R '^unit$'` for the unit red/green cycles. A new interface that fails to compile is an acceptable first red when the error names the expected missing symbol. Run the full suite at each task’s acceptance gate.

For cross-build gates, use the SDK and static FFmpeg/libass artifacts described in [README.md](../../../README.md). Run from the repository root:

```sh
M2_SDK_BIN="${WEBOS_SDK_ROOT:-$HOME/webos-sdk/arm-webos-linux-gnueabi_sdk-buildroot}/bin"
"$M2_SDK_BIN/cmake" -S . -B build -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=cmake/webos-arm.toolchain.cmake \
  -DCMAKE_MAKE_PROGRAM="$M2_SDK_BIN/ninja" -DCMAKE_BUILD_TYPE=Release
"$M2_SDK_BIN/cmake" --build build
file build/silo
```

Expect an ELF32 ARM executable. Cross-build success and on-device behavior are separate acceptance checks.

---

### Task 1 — Retained element tree and styles

**Files**

- Create `src/ui/element.{hpp,cpp}` and `tests/unit/test_ui_element.cpp`.
- Modify `CMakeLists.txt`.

**Interfaces**

- **Consumes** C++20 value types.
- **Produces** the following in namespace `ui`. Each `Element` owns its children in insertion order. Node IDs are nonempty and unique within a route.

```cpp
struct Rect {
    int x = 0, y = 0, w = 0, h = 0;
    bool operator==(const Rect&) const = default;
};

struct Rgb { std::uint8_t r, g, b; };
struct Insets { int left = 0, top = 0, right = 0, bottom = 0; };
struct AxisSize { std::optional<int> px; int min = 0; };
enum class Flow { Row, Column };
enum class ElementType { Container, Label, Button };

struct Style {
    Flow flow = Flow::Column;
    AxisSize width, height;
    Insets padding;
    int gap = 0;
    bool visible = true;
    bool clipChildren = false;
    std::optional<Rgb> background;
};

struct Element {
    ElementType type = ElementType::Container;
    std::string id, text;
    Style style;
    bool focusable = false;
    bool enabled = true;
    std::vector<Element> children;
    Rect rect, clip;
    bool visible = false;
};

std::string_view elementTypeName(ElementType type);
bool validateElementIds(const Element& root);
Element* findElement(Element& root, std::string_view id);
const Element* findElement(const Element& root, std::string_view id);
void visitPreorder(const Element& root,
    const std::function<void(const Element&, const Element*)>& visit);
```

- [ ] **Write the failing test.** In `m2 tree preserves identity and parent order`, build `root → row → {a,b}` followed by `label`. Assert preorder `root,row,a,b,label`, null parent for `root`, parent `row` for both buttons, and type names `container`, `label`, `button`. Look up `b` through both overloads, check a missing ID returns null, and verify that empty IDs and duplicates in separate branches are rejected.
- [ ] **Run the red test.** Register the new source in the existing `unit` target and run the unit command. Expect a missing tree interface or failed assertion.
- [ ] **Implement the value model and traversal.** Document `rect`, `clip`, and effective `visible` as solver outputs. Treat pointers returned by lookup as temporary borrows. Keep stable IDs as the cross-frame references.
- [ ] **Run the acceptance gate.** `tools/host-build.sh` passes. The tree runs in the standard suite without platform libraries.
- [ ] **Commit.** Stage the Task 1 files and commit `feat(ui): add retained element tree and styles`.

### Task 2 — Deterministic constraint layout

**Files**

- Create `src/ui/layout.{hpp,cpp}`, `tests/unit/test_ui_layout.cpp`, and `tests/unit/home_layout_fixture.hpp`.
- Modify `CMakeLists.txt`.

**Interfaces**

- **Consumes** `ui::Element`, `ui::AxisSize`, and `ui::Rect`.
- **Produces** `ui::LayoutConstraints { int width = 1920; int height = 1080; }`, `void ui::solveLayout(ui::Element& root, ui::LayoutConstraints constraints)`, and `ui::Rect ui::intersect(ui::Rect a, ui::Rect b)`. The test fixture exports `ui::Element m2test::makeHomeLayoutFixture()`.

- [ ] **Write the failing tests.** In `m2 layout uses Home dimensions`, use a column with 88 px left/right padding and a 24 px fixture gap. Assert the exact rects below. Also assert layout is identical on a second solve. In `m2 layout clips overflow and divides remainder`, use a 101 px row with one fixed 30 px child, two flexible children with 10 px minima, and two 5 px gaps. Assert widths `30,31,30`. Reduce the row to 35 px and assert widths `30,10,10`, empty effective visibility for the last two, and unchanged geometry for the fixed child. Hide the parent and assert every descendant becomes invisible while retaining its rect.

  | Fixture ID | Logical rect `{x,y,w,h}` |
  |---|---|
  | `home` | `{0,0,1920,1080}` |
  | `hero` | `{88,0,1744,516}` |
  | `posters` | `{88,540,1744,390}` |
  | `poster-a`, `poster-b` | `{88,540,260,390}`, `{372,540,260,390}` |
  | `landscapes` | `{88,954,1744,200}` |
  | `landscape-a`, `landscape-b` | `{88,954,360,200}`, `{472,954,360,200}` |

  The poster height of 390 px is a fixture choice for a 2:3 poster. The landscape cards extend to `y=1154`, with 126 px visible through the canvas clip.

- [ ] **Run the red tests.** Run the unit command. Expect missing solver symbols or rect mismatches.
- [ ] **Implement the solver.** The root fills the supplied viewport. Compute the parent’s content rect after padding. On the main axis reserve fixed sizes, flexible minima, and gaps. Share positive remainder equally among flexible children, giving remainder pixels to earlier children. On the cross axis use the fixed size or the available content size for a flexible child, respecting its minimum. Clamp negative input dimensions, padding, and gaps to zero and keep arithmetic from wrapping. Keep overflowing logical rects. Start the clip at the viewport and narrow it to a parent’s content rect when `clipChildren` is true. Set effective `visible` from ancestor visibility, local visibility, and a nonempty `intersect(rect, clip)`. Hidden nodes retain their space. Finish the fixtures with empty-root, zero-viewport, and excessive-padding cases.
- [ ] **Run the acceptance gate.** `tools/host-build.sh` passes with the exact Home and overflow assertions.
- [ ] **Commit.** Stage the Task 2 files and commit `feat(ui): solve deterministic row and column layout`.

### Task 3 — Explicit focus graph, frame clock, and shell route

**Files**

- Create `src/ui/input.hpp`, `src/ui/focus.{hpp,cpp}`, `src/ui/shell.{hpp,cpp}`, and `tests/unit/test_ui_focus.cpp`.
- Modify `CMakeLists.txt`.

**Interfaces**

- **Consumes** `ui::Element`, `ui::findElement`, and `ui::solveLayout`.
- **Produces** the following in namespace `ui`.

```cpp
enum class RemoteKey { Up, Down, Left, Right, Enter, Back, LongPress };
enum class Direction { Up, Down, Left, Right };
using FrameTime = std::chrono::steady_clock::time_point;

struct Neighbors { std::string up, down, left, right; };
struct FocusGraph {
    std::vector<std::string> landingOrder;
    std::unordered_map<std::string, Neighbors> neighbors;
};

class FocusController {
public:
    void reconcile(const Element& root, const FocusGraph& graph);
    bool move(const Element& root, const FocusGraph& graph, Direction direction);
    void restore(const Element& root, const FocusGraph& graph, std::string_view invokerId);
    const std::string& focusedId() const;
};

struct FocusPose { float scale, liftPx, shadowOffsetPx; };

class FocusAnimator {
public:
    void reset(std::string_view id);
    void retarget(std::string_view id, FrameTime now);
    FocusPose pose(std::string_view id, FrameTime now) const;
};

class Shell {
public:
    explicit Shell(FrameTime now);
    bool handleKey(RemoteKey key, FrameTime now);
    const Element& root() const;
    const std::string& focusedId() const;
    FocusPose pose(std::string_view id, FrameTime now) const;
};
```

- [ ] **Write the failing focus tests.** In `m2 focus lands and recovers by declared order`, test an empty shelf, an initially hidden shelf, an offscreen card, a disabled button, and a later usable shelf. If an earlier shelf becomes usable before any arrow, land there. After any arrow, including a clamped arrow, keep the current ID if still usable. If it disappears, take the first usable landing ID, or `""` when none exists. In a separate menu fixture restore the invoker when usable and fall back when removed. Test an edge naming an absent ID, a self-edge, and a missing edge. Each clamps.
- [ ] **Write the failing traversal and easing tests.** In `m2 HUD graph follows the traversal table`, exercise Play Right→Scrubber, Play Down→Audio or Scrubber when no track buttons exist, Scrubber Left/Right→self, Up→Play, Down→Audio, Subtitles, or Play in that order. Test clamped `Play ↔ Audio ↔ Subtitles` and Track Up/Down→Scrubber. Supply explicit graph edges for each fixture variant. In `m2 focus easing preserves layout`, assert neutral `(1,0,0)` and focused `(1.06,8,8)` endpoints at 0 and 120 ms for a fresh transition, midpoint lift 7 px, and continuous poses on both nodes when reversing at 60 ms. Assert the logical rects stay fixed.
- [ ] **Run the red tests.** Run the unit command. Expect missing focus/shell symbols or failed transitions.
- [ ] **Implement focus and the shell.** Usable IDs appear in `landingOrder` and resolve to visible, focusable, enabled nodes. Move only along explicit edges. Reconcile in declared order and track whether a directional input has occurred. Explicit menu restoration uses the invoker, then the same ordered fallback. Ease from the sampled pose with `1 - (1 - t)^3`, `t` clamped over 120 ms, and discard settled transition entries. Initialize the shell fully focused on `shell-one`.

  Build `shell-root` with title `shell-title` (`Silo`), `shell-row-a` with `shell-one` (`One`) and `shell-two` (`Two`), `shell-row-b` with `shell-three` (`Three`), and `shell-status` with empty text. Use left/right/top padding 88, column and row gaps 24, title and status height 32, row height 72, and buttons 192×72. Wire `One Right→Two`, `Two Left→One`, `One Down→Three`, and `Three Up→One`. Enter writes `Enter <label>`, LongPress writes `Held <label>`, and Back writes `Back` and restores `shell-one`. Directional `handleKey` returns whether focus moved. Other mapped keys return true when handled.
- [ ] **Run the acceptance gate.** `tools/host-build.sh` passes. Add a shell replay asserting `Right, Enter, LongPress, Back` yields `shell-two`, `Enter Two`, `Held Two`, then `shell-one` with `Back`. Compare the rectangle of `shell-one`, `{88,144,192,72}`, before and after the replay.
- [ ] **Commit.** Stage the Task 3 files and commit `feat(ui): add shell focus graph and frame-clock easing`.

### Task 4 — Publish `/state` and route `/input` through the physical key handler

**Files**

- Create `src/platform/remote_input.{hpp,cpp}`, `src/platform/shell_runtime.{hpp,cpp}`, `src/platform/headless_shell.{hpp,cpp}`, and `tests/unit/test_shell_debug.cpp`.
- Modify `src/platform/debug_server.{hpp,cpp}`, `src/platform/surface.{hpp,cpp}`, `src/main.cpp`, `tests/unit/test_debugapi_gating.cpp`, and `CMakeLists.txt`.

**Interfaces**

- **Consumes** `ui::Shell::handleKey(ui::RemoteKey, ui::FrameTime)`, `ui::visitPreorder`, `player::pipelineStatsJson(const player::PipelineStats&)`, and the existing `debugapi::loadConfig`.
- **Produces** the following interfaces. `ShellRuntime::enqueue` and `Server::publishState` are the synchronized boundaries. `ShellRuntime::step`, `shell`, and `snapshot` are frame-owned.

```cpp
// src/platform/remote_input.hpp
std::optional<ui::RemoteKey> platform::parseRemoteKey(std::string_view name);

class platform::RemoteInput {
public:
    std::optional<ui::RemoteKey> onKey(std::uint32_t evdevCode, bool pressed,
                                      ui::FrameTime now);
    void reset();
};

// New platform::Surface member
void setRemoteKeyHandler(std::function<void(ui::RemoteKey)> handler);

// debugapi::Server members
void publishState(debugapi::State state);
void setKeyHandler(std::function<bool(ui::RemoteKey)> handler);

// src/platform/shell_runtime.hpp
class platform::ShellRuntime {
public:
    explicit ShellRuntime(ui::FrameTime now);
    bool enqueue(ui::RemoteKey key);
    void step(ui::FrameTime now);
    const ui::Shell& shell() const;
    debugapi::State snapshot(std::uint64_t frames, std::uint64_t presentErrors) const;
};

struct platform::SubtitleEntry { int streamIndex; std::string codec; };
enum class platform::SubtitlePath { None, EmbeddedText, EmbeddedBitmap, Sidecar };

struct platform::PlayerDiagnostics {
    std::vector<SubtitleEntry> subtitleInventory;
    SubtitlePath servedPath = SubtitlePath::None;
    std::uint64_t packets = 0, decoded = 0, bitmapBuffered = 0;
    bool cueVisible = false;
    ui::Rect cueRect;
    std::int64_t cuePtsNs = -1;
    std::optional<int> audioStreamIndex, subtitleStreamIndex;
};

std::string platform::playerSnapshotJson(const player::PipelineStats& stats,
                                         const platform::PlayerDiagnostics& diagnostics);

// src/platform/headless_shell.hpp
int platform::runHeadlessShell(const debugapi::Config& config);
```

Use ordinary namespace blocks when writing these declarations. Add `std::optional<std::string> parentId` at the end of `debugapi::Element`. Keep `debugapi::State::player` as the existing JSON-object string and validate that it serializes to an object.

**Wire contract**

- `GET /state` returns the route/screen as `route: "shell"`, `focusedElement: "shell-one"` at boot, and `elements` in preorder. Each element has `type`, `id`, `rect: {"x":0,"y":0,"w":1920,"h":1080}` for the root or its logical rect for descendants, `text`, `visible`, and `parentId`. Root `parentId` is null. A child references its parent by ID, preserving the existing flat `elements` array while making the tree reconstructible. Empty focus is `""`. `visible` is effective visibility. Focus animation never alters `rect`.
- `player` includes the existing pipeline stats and `subtitleInventory: [{"streamIndex":2,"codec":"ass"}]` when available. It also contains `servedPath` (`null`, `"embedded-text"`, `"embedded-bitmap"`, or `"sidecar"`), `cueCounts: {"packets":0,"decoded":0,"bitmapBuffered":0}`, `cue: {"visible":false,"x":0,"y":0,"w":0,"h":0,"ptsNs":-1}`, and `trackStates: {"audioStreamIndex":null,"subtitleStreamIndex":null}`. The idle shell publishes zero stats and empty inventory. In spike mode preserve `spike`/`spike:exported`, the existing hello element, legacy `player` fields, and `state`, `width`, `height`, `frames`, `presentErrors`. Only publish track selections the spike actually knows. Report the subtitle render path when a decoder or sidecar track is successfully attached.
- `log` contains up to 50 recent debug lines, oldest to newest. A successful `POST /input` returns `200 {"ok":true,"key":"right"}` for accepted input and logs `input: right`. Acceptance means queued. The next frame publication makes the result observable. Support `up`, `down`, `left`, `right`, `enter`, `back`, and the existing wire spelling `longpress`. Return 400 on malformed or unsupported input, 503 when the queue is full or no handler is available, and 401 before routing when authentication fails.

- [ ] **Write the failing tests.** In `m2 debug publishes a complete shell tree`, parse JSON and check exact parent IDs, types, Home-independent shell rects, hidden-node projection, focused ID membership, idle player fields, fake nonempty player diagnostics, and log truncation. In `m2 debug keys share the physical handler`, replay Right and OK by both HTTP and Wayland key codes into `ShellRuntime`, step at the same clock time, and compare the resulting focus and text. Assert 499 ms OK release→Enter, 500 ms→LongPress, duplicate OK down→one action, reset during held OK→no action, and unknown code→no action. In `m2 debug input is bounded and frame-owned`, fill 64 queue slots, assert the next HTTP key gets 503, and verify exact FIFO effects after draining. Poll concurrent state reads while publishing alternating focus/status pairs and assert each pair and focus reference belongs to one generation. Keep the existing flag, LAN, auth, and screenshot tests.
- [ ] **Run the red tests.** Run the unit command. Expect typed handler, publication, or routing assertions to fail against the M0 implementation.
- [ ] **Implement snapshot publication and typed routing.** Replace `setStateProvider` with mutex-protected value publication. Copy under the lock and serialize afterward. Swap the bounded FIFO into a frame-local batch and call `Shell::handleKey` in order. Move the existing spike JSON construction onto the frame thread and publish at the end of each spike iteration. Keep the adapter’s own synchronization for its asynchronous stats. Publish the initial snapshot before starting the listener. Keep the legacy spike’s input acknowledgment and logging. Use the shell handler for both input sources on the shell route.
- [ ] **Wire the device and host entry points.** Add a Wayland `wl_seat`/`wl_keyboard` listener, dispatch pending events after reads, close the keymap FD, and release keyboard resources on capability loss. Reset the OK tracker on keyboard leave or removal. Use raw evdev codes from `<linux/input.h>` for arrows, `KEY_BACK`/`KEY_ESC`, and `KEY_OK`/`KEY_ENTER`/`KEY_KPENTER`. Emit arrows and Back on press. Classify OK on matching release using an injected `FrameTime` and a 500 ms threshold. The host `silo --headless` starts the same runtime and server, reading the gate files from `SILO_DEBUG_DIR` or the current directory and using port 1997 by default. An explicit `SILO_DEBUG_PORT=0` permits an ephemeral test port. Keep the existing version output for an ordinary host invocation. At this commit the host screenshot provider may return 503. Task 5 supplies pixels.
- [ ] **Run the acceptance gate.** The full Docker suite and SDK cross-build pass. Host loopback tests prove input behavior with and without a reachable debug server. Adapt the existing stop/drain test to use a blocked screenshot provider when removing the state provider.
- [ ] **Commit.** Stage the Task 4 files and commit `feat(debug): publish shell state and route typed remote input`.

### Task 5 — Render the shell and serve current-frame PNGs

**Files**

- Create `src/ui/shell_paint.{hpp,cpp}`, `src/platform/frame_png.{hpp,cpp}`, `src/platform/software_frame.{hpp,cpp}`, `src/platform/gles_shell.{hpp,cpp}`, and `tests/unit/test_shell_frame.cpp`.
- Modify `src/platform/surface.{hpp,cpp}`, `src/platform/debug_server.{hpp,cpp}`, `src/platform/headless_shell.cpp`, `src/main.cpp`, `tests/unit/test_debugapi_gating.cpp`, and `CMakeLists.txt`.

**Interfaces**

- **Consumes** `ui::Shell::root()`, `ui::Shell::pose(std::string_view, ui::FrameTime) const`, `ui::intersect`, `debugapi::Server::setScreenshotProvider(std::function<bool(std::string&)>)`, and `debugapi::Server::serviceScreenshot()`.
- **Produces** `ui::PaintRect { ui::Rect rect; ui::Rgb color; }` and the following functions and members.

```cpp
std::vector<ui::PaintRect> ui::buildShellPaint(const ui::Shell& shell,
                                             ui::FrameTime now, ui::Rgb clear);

std::vector<std::uint8_t> platform::rasterizeShell(
    int width, int height, std::span<const ui::PaintRect> paint);
std::string platform::encodeFramePng(
    std::span<const std::uint8_t> rgbaTopDown, int width, int height);

class platform::GlesShellPainter {
public:
    bool init();
    bool draw(int width, int height, std::span<const ui::PaintRect> paint);
    ~GlesShellPainter();
};

bool platform::readGlesFramePng(int width, int height, std::string& pngOut);

// platform::Surface members
bool renderFrame();  // existing spike render, including its subtitle overlay
bool renderFrame(std::span<const ui::PaintRect> paint);
void presentFrame();
bool captureFramePNG(std::string& pngOut);
```

- [ ] **Write the failing frame tests.** In `m2 shell paints the exact sampled frame`, start settled on `shell-one`. At `(96,136)` and `(310,136)` assert button RGB `#315471` and clear RGB `#123456`, respectively. After Right and 120 ms, assert the reverse. Check the same logical rects before and after, then assert clipping using a partially off-canvas paint rect. In `m2 screenshot serves the frame owner`, make a loopback request, advance a controlled frame, and compare the PNG body to that frame’s encoded pixels. Check MIME, PNG signature, and 1920×1080 IHDR. Test no provider→503, render/readback failure→503, and preserve the generation test where A is superseded and B receives only B’s frame. Test stop waking a pending capture without a stalled teardown. Use promises or condition variables to establish ordering in the new concurrency cases.
- [ ] **Run the red tests.** Run the unit command. Expect missing paint/capture interfaces or incorrect capture behavior.
- [ ] **Implement the paint path.** Produce ordered opaque rectangles with a full-canvas clear, visible element fills, and bitmap glyph runs. Reuse the M0 5×7 glyph data and add only glyphs needed by the fixed shell strings. Apply scale about the button center and lift upward, round rectangle edges, and clip to the ancestor clip. Draw the shadow immediately under each button using its eased vertical offset. The software renderer fills the same commands in order into top-down RGBA8. The TV GLES2 renderer batches the commands as colored triangles with blend, depth, and dither disabled for the shell pass. Keep GLES calls on the context owner and release new GL resources while the context is current.
- [ ] **Wire capture before present.** Move the existing PNG writer into `frame_png.cpp`. The TV loop pumps input and spike work, samples the frame clock, renders once, services a waiting capture before `eglSwapBuffers`, presents, then publishes state and counters. Read and vertically flip GLES pixels only for a pending capture. A failed render yields 503 for that capture. The host provider rasterizes the same commands at the frame sample used by the headless loop. Preserve the two-second screenshot deadline and generation isolation. Notify waiting workers on stop. Keep the spike’s version text, overlay draw order, and screenshot view of the GLES layer.
- [ ] **Run the acceptance gate.** `tools/host-build.sh` and the SDK cross-build pass. An authenticated host screenshot contains the shell and changes after focus settles. Reading state or capturing a screenshot generates no input event.
- [ ] **Commit.** Stage the Task 5 files and commit `feat(render): draw the shell and capture the rendered frame`.

### Task 6 — Deterministic headless harness and reviewed goldens

**Files**

- Create `tests/unit/shell_golden_driver.cpp`, `tests/unit/check_shell_goldens.py`, and `tests/fixtures/m2/{home.rects.json,shell-initial.png,shell-right-60ms.png,shell-right-settled.png}`.
- Modify `CMakeLists.txt` and `progress.md`.

**Interfaces**

- **Consumes** `m2test::makeHomeLayoutFixture()`, `ui::solveLayout`, `ShellRuntime::enqueue`, `ShellRuntime::step`, `ui::buildShellPaint`, `platform::rasterizeShell`, and `platform::encodeFramePng`. Use `decode_png_rgba(data: bytes)` from `tools/tv_assert_frame.py` for decoded-pixel comparison.
- **Produces** host-only `silo_shell_golden --out DIR`, which exits 0 after writing the four named candidate files. `check_shell_goldens.py --driver EXE --expected DIR --actual DIR` runs the driver, returns 1 for missing/mismatched goldens, and leaves actuals available for review. Register `m2_shell_goldens` with CTest.

- [ ] **Write the failing golden checks.** Compare Home JSON structurally using preorder entries `{id,rect,visible}` for every fixture node. Compare decoded RGBA pixels exactly for the default software backend. Fix the clock at `FrameTime{}` for initial, dispatch Right at that time, then capture at 60 and 120 ms. Assert the sampled midpoint is distinct from both endpoints. Keep dimensions at 1920×1080 and record the first differing pixel and differing-pixel count when a comparison fails.
- [ ] **Run the red check.** Run `tools/host-build.sh -R '^m2_shell_goldens$'`. Expect a missing expected fixture or a mismatch. After generating candidates, repeat with a temporary expected directory containing one displaced rectangle and one changed pixel. Both comparisons must fail.
- [ ] **Implement the driver and review the baseline.** Generate candidate files under `build-host/m2-actual/`. Drive the actual shell runtime and layout code with the explicit clock. Check the rect candidate against Task 2 and view the initial, midpoint, and settled images before staging the baseline. Store the reference PNGs losslessly compressed using Python `zlib` if needed. Keep candidate generation and comparison independent of baseline updates.
- [ ] **Run the acceptance gate.** `tools/host-build.sh` passes, and two clean candidate runs decode to identical images and equal JSON. Run `tools/run-leak-gate.sh`. The doctest suite must exercise the same frame and loopback paths so the Valgrind phase covers them. Record the results and the golden review in `progress.md`.
- [ ] **Commit.** Stage the Task 6 files and commit `test(ui): gate shell layout and frames with headless goldens`.

### Task 7 — Gate the Mesa surfaceless/llvmpipe experiment

**Files**

- On success create `src/platform/mesa_context.{hpp,cpp}` and modify `tests/unit/shell_golden_driver.cpp`, `tests/unit/check_shell_goldens.py`, and `CMakeLists.txt`.
- On either outcome modify `progress.md`.

**Interfaces**

- **Consumes** `platform::GlesShellPainter::draw(int, int, std::span<const ui::PaintRect>)`, `platform::readGlesFramePng(int, int, std::string&)`, and Task 6’s driver and goldens.
- **Produces on success** host-only `SILO_M2_MESA=ON`, `silo_shell_golden --out DIR --backend mesa`, and CTest `m2_shell_mesa`. Use an owning `platform::MesaContext` with `bool init(int width, int height)`, `std::string renderer() const`, and `~MesaContext()`. The context must outlive the painter.

- [ ] **Write the failing Mesa check.** Require the same Home rects and shell frames as Task 6, successful GLES2 readback, and `GL_RENDERER` containing `llvmpipe`. Fail on dimension or alpha differences. For RGB permit channel differences of at most 2 without counting a mismatch, then permit at most 0.1% of pixels above that difference. Reuse the exact focus-background probes from Task 5 to catch a shifted or stale focus frame independently of the tolerance.
- [ ] **Run the red check in Docker.** Register the check before implementing the backend so an unavailable backend produces a failing test. Mesa’s EGL driver supports the surfaceless platform, and its environment controls can select llvmpipe. [Mesa EGL](https://docs.mesa3d.org/egl.html) · [Mesa environment variables](https://docs.mesa3d.org/envvars.html) · [Debian EGL headers](https://packages.debian.org/bookworm/libegl-dev) · [Debian GLES headers](https://packages.debian.org/bookworm/libgles-dev)

  ```sh
  BUILD_ARGS="-DSILO_M2_MESA=ON" \
  EXTRA_PACKAGES="libegl-dev libgles-dev libegl-mesa0 libgl1-mesa-dri" \
    tools/host-build.sh -R '^m2_shell_mesa$'
  ```

- [ ] **Implement and time-box the experiment.** Allow one working session of up to two hours. Use `eglGetPlatformDisplayEXT` with `EGL_PLATFORM_SURFACELESS_MESA`, bind GLES, choose an RGBA8 GLES2 pbuffer config, and make the pbuffer current. Set `EGL_PLATFORM=surfaceless`, `LIBGL_ALWAYS_SOFTWARE=1`, and `GALLIUM_DRIVER=llvmpipe` on the CTest case inside Docker. Keep default software builds free of Mesa dependencies. Record failed package installation, context creation, renderer selection, readback, or comparison with the actual error.
- [ ] **Run the acceptance gate.** If the experiment works, rerun the command with `--repeat until-fail:3` and record renderer and diff counts. Then run `BUILD_ARGS="-DSILO_M2_MESA=OFF" tools/host-build.sh`. If the experiment misses its gate, keep the software PNG and rect goldens as the M2 renderer gate, drop the experimental build wiring, and record the fallback and measured blocker. Accept the fallback only with the full default suite green.
- [ ] **Commit.** Commit `test(render): verify shell goldens on Mesa llvmpipe` on success or `docs: record Mesa experiment and software golden gate` on fallback.

### Task 8 — Initialize OpenWiki with Pi

**Files**

- Create through OpenWiki `openwiki/quickstart.md`, `openwiki/architecture/native-shell.md`, `openwiki/interfaces/debug-api.md`, `openwiki/testing/test-rig.md`, and `openwiki/concepts/focus-rules.md`, plus tool-generated metadata and indexes.
- Modify `progress.md` after the run finishes.

**Interfaces**

- **Consumes** Tasks 1–7 at committed HEAD and the spec. Pi runs the OpenWiki tools in its agent environment.
- **Produces** a completed OpenWiki init run, five readable pages, and a repository commit.

- [ ] **Write the acceptance check and observe it red.** Resolve the root with `git rev-parse --show-toplevel`. The page check is that all five canonical paths are readable with Claims provenance, the quickstart links to the four topics, and the init run has returned `complete` from `openwiki_finish`. At an uninitialized root the read check fails. If a durable run exists, continue it and check which jobs remain.
- [ ] **Begin and submit the page plan.** Call `openwiki_begin({root, mode:"init"})`. In planning phase call `openwiki_submit_plan({runId,pages})` with title, purpose, seed paths, and related pages for each entry below. Use the language returned by `openwiki_begin`.

  | Canonical path | Content and seed sources |
  |---|---|
  | `/openwiki/quickstart.md` | Build and test entry points, M2 status, and links to the four topics. Seed `README.md`, `CMakeLists.txt`, `progress.md`. |
  | `/openwiki/architecture/native-shell.md` | Tree ownership, frame loop, layout, render paths, and exported-plane boundary. Seed `src/main.cpp`, `src/ui/`, `src/platform/surface.cpp`. Link debug API and focus rules. |
  | `/openwiki/interfaces/debug-api.md` | Gate files, auth, endpoint schemas and statuses, publish/queue/capture ordering, and the M0 tunnel setup. Seed `src/platform/debug_server.cpp`, `src/platform/shell_runtime.cpp`, `tests/unit/test_shell_debug.cpp`, `progress.md`. Link architecture and test rig. |
  | `/openwiki/testing/test-rig.md` | Docker and SDK builds, sanitizer and Valgrind scopes, replay and golden review, Mesa disposition, and open TV gate. Seed `tools/host-build.sh`, `tools/run-leak-gate.sh`, `tests/unit/check_shell_goldens.py`, `progress.md`. Link architecture and debug API. |
  | `/openwiki/concepts/focus-rules.md` | Landing, directional protection, edge stops, restore, OK classification, and easing. Seed `src/ui/focus.cpp`, `src/ui/shell.cpp`, `src/platform/remote_input.cpp`, `tests/unit/test_ui_focus.cpp`. Link architecture and debug API. |

- [ ] **Complete page jobs and finish.** Repeatedly call `openwiki_next_page({runId})`. Author only the assigned page with valid frontmatter. Submit `openwiki_submit_page({runId,jobId,claims})` with material Claims supported by `repo://...#Lx-Ly` evidence. For resumed jobs reconcile any flagged Claims with the supplied confirmation or retraction fields. Resolve rejected submissions before advancing. When `next_page` reports complete, call `openwiki_finish({runId})`. If source drift invalidates the plan, begin again and submit an updated plan against the new source.
- [ ] **Run the acceptance gate.** Verify `finish` returns `complete`. Read the five pages through `openwiki_read`, spot-check the snapshot, focus, and Mesa Claims against source and tests, and record the run result and page paths in `progress.md`.
- [ ] **Commit.** Stage the resulting wiki and `progress.md`. Commit `docs: initialize OpenWiki for the native shell`.

### Task 9 — Rehearse the TV QA script on host and record the deferred panel gate

**Files**

- Create `tools/tv_assert_shell.py`, `tests/unit/test_shell_qa.py`, and `docs/qa/2026-12-12-native-m2-tv.md`.
- Modify `CMakeLists.txt`, `progress.md`, and `docs/team-native-m0/parity-checklist.md`.

**Interfaces**

- **Consumes** `/state`, `/input`, `/screenshot`, the shell IDs from Task 3, and `decode_png_rgba(data: bytes)` from `tools/tv_assert_frame.py`.
- **Produces** `python3 tools/tv_assert_shell.py --base http://127.0.0.1:1997 --out DIR`, using `SILO_DEBUG_TOKEN` for authentication. Exit 0 means the scripted assertions passed. The script saves initial and settled state JSON and PNG evidence, with a nonzero exit on a failed assertion or deadline. Register CTest `m2_shell_qa`.

- [ ] **Write the failing QA rehearsal.** In `test_shell_qa.py`, launch `build-host/silo --headless` with temporary flag/token files and `SILO_DEBUG_PORT=0`. Read the actual port from the startup message. Assert the QA script passes on a fresh instance, produces both state/PNG pairs, and fails promptly with a bad token. Bound startup and shutdown, and always reap the child.
- [ ] **Run the red rehearsal.** Run `tools/host-build.sh -R '^m2_shell_qa$'`. Expect a missing runner or an unmet shell assertion.
- [ ] **Implement the script and write the TV runbook.** Require cold route `shell`, focus `shell-one`, expected element parent IDs and stable logical rects. Send `right`, poll for `shell-two`, capture a settled PNG within a bounded deadline, and assert the two focus probes from Task 5. Exercise `left`, `down`, `up`, `enter`, `longpress`, and `back` with exact focus and status assertions after each valid action. Check malformed input→400 and missing/wrong tokens→401. Use bounded polling because a successful POST acknowledges the queue. Assert advancing frames and zero `presentErrors` during the pass.
- [ ] **Run the acceptance gate.** Run `tools/host-build.sh`, `tools/run-leak-gate.sh`, and the SDK cross-build. Confirm the QA runner passes against the real host binary. Record the no-TV result and mark the panel run **deferred — owner desktop offline**. Update the PM checklist with M2 infrastructure evidence and keep the §8 product items attached to their own milestone evidence. Record the Lead’s post-diff review and resolve its M2 findings.
- [ ] **Commit.** Stage the Task 9 files and commit `test(qa): rehearse shell tunnel pass and record TV gate`.

## Deferred on-TV acceptance

Run the following on the first available desktop/TV session. Pi runs the scripted checks and the owner supplies the panel verdict.

1. Cross-build and package the reviewed SHA using the README and `tools/package-ipk.sh`. Install with `ares-install -d tv` from the owner desktop. Cold-launch without debug files and verify that the shell paints and the listener is absent.
2. Stage `debugapi.enabled` and a fresh token. Verify device loopback on port `9999` and the expected refusal over direct LAN. If using the M0 desktop-to-TV LAN tunnel, stage `debugapi.lan` for that run, relaunch, and forward workstation `127.0.0.1:1997` through the desktop to TV port `9999`. Verify all three endpoints authenticate through the tunnel with the Task 9 runner.
3. Repeat the directional, short OK, held OK, and Back sequences with the physical remote. Observe the same focus IDs and status text through `/state`. Verify one action per hold, no stale activation after app focus loss, smooth scale/lift/shadow, and legible labels without clipping. Have the owner check panel smoothness and framing.
4. Run the known-good M1 H.264/AAC control and subtitle top-cue replay in spike mode. Verify exported window startup, advancing `frameReady`/presentation PTS, clean unload, and top-cue bounds and pixels. Use the `/state` player evidence and owner panel observation for the Starfish video plane. `/screenshot` is the GLES shell/overlay buffer.
5. Close and relaunch the shell, verify initial focus and listener teardown, and remove temporary flag/token/LAN files. Record installed SHA/IPK, TV model and firmware, script result, representative JSON/PNG evidence, and owner verdict in `progress.md`. Commit the gate evidence separately when the run happens.

## M2 definition of done

- **Implementation ready** — Tasks 1–9 committed, full default Docker suite and ASan/UBSan/LSan plus Valgrind green, SDK cross-build green, all three endpoints verified on host, rect and software PNG goldens reviewed, Mesa disposition recorded, and OpenWiki init complete. PM and Lead evidence is recorded.
- **Milestone closed** — Deferred TV acceptance recorded with owner verdict, or an explicit owner disposition naming the outstanding criterion, impact, owner, and carry milestone. M1’s outstanding media gates retain their own dispositions.
