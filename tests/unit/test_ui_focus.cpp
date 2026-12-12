#include <doctest.h>

#include <chrono>
#include <string>

#include "ui/focus.hpp"
#include "ui/shell.hpp"

using namespace std::chrono_literals;

namespace {

using ui::Element;
using ui::ElementType;
using ui::FrameTime;

Element leaf(std::string id, bool focusable = true, bool visible = true, bool enabled = true) {
    Element e;
    e.type = ElementType::Button;
    e.id = std::move(id);
    e.focusable = focusable;
    e.style.visible = visible;
    e.enabled = enabled;
    e.visible = visible;
    return e;
}

Element container(std::string id) {
    Element e;
    e.id = std::move(id);
    return e;
}

bool approx(float a, float b) { return a > b - 0.001f && a < b + 0.001f; }

} // namespace

TEST_CASE("m2 focus lands and recovers by declared order") {
    Element root = container("root");
    root.children.push_back(leaf("shelf-early", true, /*visible=*/false));
    root.children.push_back(leaf("shelf-late"));
    root.children.push_back(leaf("card", true, /*visible=*/false));
    root.children.push_back(leaf("disabled", true, true, /*enabled=*/false));

    ui::FocusGraph graph;
    graph.landingOrder = {"shelf-early", "shelf-late", "card", "disabled"};
    ui::FocusController focus;

    // Only the later shelf is usable initially.
    focus.reconcile(root, graph);
    CHECK(focus.focusedId() == "shelf-late");

    // An earlier shelf becoming usable wins before any arrow.
    ui::findElement(root, "shelf-early")->style.visible = true;
    ui::findElement(root, "shelf-early")->visible = true;
    focus.reconcile(root, graph);
    CHECK(focus.focusedId() == "shelf-early");

    // After a (clamped) arrow, the current ID is protected while usable.
    CHECK_FALSE(focus.move(root, graph, ui::Direction::Right)); // no edges at all
    ui::findElement(root, "shelf-late")->style.visible = true;
    focus.reconcile(root, graph);
    CHECK(focus.focusedId() == "shelf-early");

    // Disappearing target falls back to the first usable landing ID.
    ui::findElement(root, "shelf-early")->visible = false;
    focus.reconcile(root, graph);
    CHECK(focus.focusedId() == "shelf-late");

    // Nothing usable -> empty focus, never a dangling ID.
    for (const char* id : {"shelf-late", "card", "disabled"})
        ui::findElement(root, id)->visible = false;
    focus.reconcile(root, graph);
    CHECK(focus.focusedId().empty());

    // Explicit menu restore: invoker when usable, ordered fallback when removed.
    Element menu = container("menu");
    menu.children.push_back(leaf("invoker"));
    menu.children.push_back(leaf("item"));
    ui::FocusGraph menuGraph;
    menuGraph.landingOrder = {"invoker", "item"};
    ui::FocusController menuFocus;
    menuFocus.restore(menu, menuGraph, "invoker");
    CHECK(menuFocus.focusedId() == "invoker");
    menu.children.erase(menu.children.begin()); // invoker removed
    menuFocus.restore(menu, menuGraph, "invoker");
    CHECK(menuFocus.focusedId() == "item");
}

TEST_CASE("m2 HUD graph follows the traversal table") {
    Element root = container("hud");
    for (const char* id : {"play", "scrubber", "audio", "subtitles", "track"})
        root.children.push_back(leaf(id));

    ui::FocusGraph graph;
    graph.landingOrder = {"play", "scrubber", "audio", "subtitles", "track"};
    graph.neighbors["play"] = {"", "audio", "", "scrubber"};
    graph.neighbors["scrubber"] = {"play", "audio", "scrubber", "scrubber"};
    graph.neighbors["audio"] = {"scrubber", "subtitles", "", ""};
    graph.neighbors["subtitles"] = {"audio", "play", "", ""};
    graph.neighbors["track"] = {"scrubber", "scrubber", "", ""};

    ui::FocusController focus;
    focus.reconcile(root, graph);
    CHECK(focus.focusedId() == "play");
    CHECK(focus.move(root, graph, ui::Direction::Right)); // Play Right -> Scrubber
    CHECK(focus.focusedId() == "scrubber");
    CHECK_FALSE(focus.move(root, graph, ui::Direction::Left)); // self edge clamps
    CHECK(focus.focusedId() == "scrubber");
    CHECK(focus.move(root, graph, ui::Direction::Up)); // Scrubber Up -> Play
    CHECK(focus.focusedId() == "play");
    CHECK(focus.move(root, graph, ui::Direction::Down)); // Play Down -> Audio
    CHECK(focus.focusedId() == "audio");
    CHECK(focus.move(root, graph, ui::Direction::Down)); // Audio Down -> Subtitles
    CHECK(focus.focusedId() == "subtitles");
    CHECK(focus.move(root, graph, ui::Direction::Down)); // Subtitles Down -> Play
    CHECK(focus.focusedId() == "play");
    // Track Up/Down -> Scrubber.
    focus.restore(root, graph, "track");
    CHECK(focus.move(root, graph, ui::Direction::Down));
    CHECK(focus.focusedId() == "scrubber");

    // Variant without track buttons: Play Down goes to Scrubber.
    ui::FocusGraph noTracks = graph;
    noTracks.neighbors["play"].down = "scrubber";
    focus.restore(root, noTracks, "play");
    CHECK(focus.move(root, noTracks, ui::Direction::Down));
    CHECK(focus.focusedId() == "scrubber");

    // Edge naming an absent ID clamps; a missing edge clamps.
    ui::FocusGraph broken = graph;
    broken.neighbors["play"].right = "ghost";
    focus.restore(root, broken, "play");
    CHECK_FALSE(focus.move(root, broken, ui::Direction::Right));
    CHECK(focus.focusedId() == "play");
    broken.neighbors.erase("play");
    CHECK_FALSE(focus.move(root, broken, ui::Direction::Up));
    CHECK(focus.focusedId() == "play");
}

TEST_CASE("m2 focus easing preserves layout") {
    const FrameTime t0{};
    ui::FocusAnimator animator;
    animator.retarget("x", t0);
    ui::FocusPose p = animator.pose("x", t0);
    CHECK(approx(p.scale, 1.0f));
    CHECK(approx(p.liftPx, 0.0f));
    CHECK(approx(p.shadowOffsetPx, 0.0f));
    p = animator.pose("x", t0 + 60ms); // 120 ms cubic-out at midpoint
    CHECK(approx(p.liftPx, 7.0f));
    CHECK(approx(p.shadowOffsetPx, 7.0f));
    p = animator.pose("x", t0 + 120ms);
    CHECK(approx(p.scale, 1.06f));
    CHECK(approx(p.liftPx, 8.0f));
    CHECK(approx(p.shadowOffsetPx, 8.0f));

    // Reversing at 60 ms is continuous on both nodes.
    const ui::FocusPose beforeX = animator.pose("x", t0 + 60ms);
    animator.retarget("y", t0 + 60ms);
    const ui::FocusPose afterX = animator.pose("x", t0 + 60ms);
    CHECK(approx(afterX.liftPx, beforeX.liftPx));
    const ui::FocusPose yStart = animator.pose("y", t0 + 60ms);
    CHECK(approx(yStart.liftPx, 0.0f));
    CHECK(approx(animator.pose("y", t0 + 180ms).liftPx, 8.0f));
    CHECK(approx(animator.pose("x", t0 + 180ms).liftPx, 0.0f));
}

TEST_CASE("m2 shell route focuses, replays keys and keeps rects") {
    const FrameTime t0{};
    ui::Shell shell(t0);
    const ui::Element& root = shell.root();
    CHECK(shell.focusedId() == "shell-one");
    const ui::Element* one = ui::findElement(root, "shell-one");
    REQUIRE(one != nullptr);
    CHECK(one->rect == ui::Rect{88, 144, 192, 72});
    REQUIRE(ui::findElement(root, "shell-title") != nullptr);
    CHECK(ui::findElement(root, "shell-title")->text == "Silo");

    CHECK(shell.handleKey(ui::RemoteKey::Right, t0));
    CHECK(shell.focusedId() == "shell-two");
    CHECK(shell.handleKey(ui::RemoteKey::Enter, t0));
    CHECK(ui::findElement(root, "shell-status")->text == "Enter Two");
    CHECK(shell.handleKey(ui::RemoteKey::LongPress, t0));
    CHECK(ui::findElement(root, "shell-status")->text == "Held Two");
    CHECK(shell.handleKey(ui::RemoteKey::Back, t0));
    CHECK(shell.focusedId() == "shell-one");
    CHECK(ui::findElement(root, "shell-status")->text == "Back");
    // Animation never changes logical geometry.
    CHECK(ui::findElement(root, "shell-one")->rect == ui::Rect{88, 144, 192, 72});
    // A clamped direction reports no move.
    CHECK_FALSE(shell.handleKey(ui::RemoteKey::Left, t0));
}
