#pragma once

#include <chrono>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "ui/element.hpp"
#include "ui/input.hpp"

namespace ui {

struct Neighbors {
    std::string up, down, left, right;
};

// Explicit per-screen neighbor graph plus the order used to land/fall back.
struct FocusGraph {
    std::vector<std::string> landingOrder;
    std::unordered_map<std::string, Neighbors> neighbors;
};

// Usable = resolvable in the tree, effectively visible, focusable, enabled.
class FocusController {
public:
    void reconcile(const Element& root, const FocusGraph& graph);
    bool move(const Element& root, const FocusGraph& graph, Direction direction);
    void restore(const Element& root, const FocusGraph& graph, std::string_view invokerId);
    const std::string& focusedId() const { return focused_; }

private:
    std::string focused_;
    bool moved_ = false; // a directional input has happened
};

struct FocusPose {
    float scale = 1.0f;
    float liftPx = 0.0f;
    float shadowOffsetPx = 0.0f;
    float offsetX = 0.0f;
    float offsetY = 0.0f;
};

// Eased focus transform, 220 ms Apple TV-style spring settle. Poses are sampled
// per frame; layout rects are never modified.
class FocusAnimator {
public:
    static constexpr std::chrono::milliseconds kDuration{220};
    void reset(std::string_view id);
    void retarget(std::string_view id, FrameTime now);
    FocusPose pose(std::string_view id, FrameTime now) const;

private:
    struct Transition {
        FocusPose from, to;
        FrameTime start;
    };
    std::string targetId_;
    // Few active transitions. A transparent lookup avoids a heap allocation
    // for every long element id during hashing and painting.
    struct KeyHash {
        using is_transparent = void;
        std::size_t operator()(std::string_view id) const noexcept {
            return std::hash<std::string_view>{}(id);
        }
    };
    std::unordered_map<std::string, Transition, KeyHash, std::equal_to<>> transitions_;
};

} // namespace ui
