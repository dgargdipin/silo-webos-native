#include "ui/focus.hpp"

#include <algorithm>

#include "ui/theme.hpp"

namespace ui {
namespace {

constexpr FocusPose kNeutral{1.0f, 0.0f, 0.0f};
constexpr FocusPose kFocused{1.08f, 10.0f, 14.0f};

bool usable(const Element& root, const std::string& id) {
    if (id.empty()) return false;
    const Element* e = findElement(root, id);
    return e && e->visible && e->focusable && e->enabled;
}

std::string firstUsable(const Element& root, const FocusGraph& graph) {
    for (const std::string& id : graph.landingOrder)
        if (usable(root, id)) return id;
    return {};
}

FocusPose lerp(FocusPose a, FocusPose b, float t) {
    return FocusPose{a.scale + (b.scale - a.scale) * t,
                     a.liftPx + (b.liftPx - a.liftPx) * t,
                     a.shadowOffsetPx + (b.shadowOffsetPx - a.shadowOffsetPx) * t};
}

} // namespace

void FocusController::reconcile(const Element& root, const FocusGraph& graph) {
    const std::string landing = firstUsable(root, graph);
    if (focused_.empty()) {
        focused_ = landing;
    } else if (!moved_) {
        // Before any arrow, an earlier shelf becoming usable wins.
        focused_ = landing;
    } else if (!usable(root, focused_)) {
        focused_ = landing;
    }
}

bool FocusController::move(const Element& root, const FocusGraph& graph, Direction direction) {
    moved_ = true;
    if (focused_.empty()) return false;
    const auto it = graph.neighbors.find(focused_);
    if (it == graph.neighbors.end()) return false;
    const Neighbors& n = it->second;
    const std::string& target = direction == Direction::Up      ? n.up
                                : direction == Direction::Down  ? n.down
                                : direction == Direction::Left  ? n.left
                                                               : n.right;
    if (target.empty() || target == focused_) return false; // clamp
    if (!usable(root, target)) return false;                 // clamp
    focused_ = target;
    return true;
}

void FocusController::restore(const Element& root, const FocusGraph& graph,
                              std::string_view invokerId) {
    moved_ = true;
    const std::string invoker(invokerId);
    focused_ = usable(root, invoker) ? invoker : firstUsable(root, graph);
}

FocusPose FocusAnimator::pose(std::string_view id, FrameTime now) const {
    // Reduced motion removes lift/zoom everywhere, not just on Home: focus is
    // still visible through fill/outline contrast, but its pose is static.
    if (theme::reducedMotion()) return kNeutral;
    const auto it = transitions_.find(std::string(id));
    if (it == transitions_.end()) return kNeutral;
    const Transition& tr = it->second;
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - tr.start);
    const float t = std::clamp(float(elapsed.count()) / float(kDuration.count()), 0.0f, 1.0f);
    // Apple TV-style silky settle: subtle spring overshoot when expanding onto
    // a card, clean quintic ease-out when shrinking back to rest.
    float eased = 0.0f;
    if (tr.to.scale > tr.from.scale) {
        constexpr float c1 = 1.15f;
        constexpr float c3 = c1 + 1.0f;
        const float u = t - 1.0f;
        eased = 1.0f + c3 * u * u * u + c1 * u * u;
    } else {
        const float u = 1.0f - t;
        eased = 1.0f - u * u * u * u * u;
    }
    return lerp(tr.from, tr.to, eased);
}

void FocusAnimator::retarget(std::string_view id, FrameTime now) {
    const std::string target(id);
    if (theme::reducedMotion()) {
        transitions_.erase(target);
        targetId_ = target;
        return;
    }
    // The previous target (if any) eases back to neutral from its sampled
    // pose, so reversing mid-transition is continuous on both nodes.
    if (!targetId_.empty() && targetId_ != target) {
        auto prev = transitions_.find(targetId_);
        if (prev != transitions_.end()) {
            prev->second = Transition{pose(targetId_, now), kNeutral, now};
        }
    }
    targetId_ = target;
    Transition& tr = transitions_[target];
    tr = Transition{pose(target, now), kFocused, now};
    // Discard settled neutral entries (bounded memory).
    for (auto it = transitions_.begin(); it != transitions_.end();) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - it->second.start);
        const bool settledNeutral = elapsed >= kDuration && it->second.to.liftPx == kNeutral.liftPx;
        if (settledNeutral && it->first != targetId_)
            it = transitions_.erase(it);
        else
            ++it;
    }
}

void FocusAnimator::reset(std::string_view id) { transitions_.erase(std::string(id)); }

} // namespace ui
