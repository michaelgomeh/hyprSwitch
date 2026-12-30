// Where a dragged card would land. Pure, so it can be tested without Hyprland.
#pragma once

#include <cstddef>
#include <optional>

namespace HyprSwitch {

    enum class EZone {
        Before, // a new column left of this one
        Onto,   // join this column, top-bottom
        After,  // a new column right of this one
    };

    constexpr float EDGE = 0.22F; // fraction of a card's width, on each side, that counts as "between windows"

    inline EZone zoneAt(float x, float left, float width) {
        if (x < left + width * EDGE)
            return EZone::Before;
        if (x > left + width * (1.F - EDGE))
            return EZone::After;
        return EZone::Onto;
    }

    // Moving a window out of column `src` (holding `srcSize` windows) into a new column at gap `gap` (0 = far left).
    // Returns the new column's index once the window has left, or nothing if that would change nothing.
    inline std::optional<size_t> insertIndex(size_t src, size_t srcSize, size_t gap) {
        if (srcSize > 1)
            return gap;
        if (gap == src || gap == src + 1)
            return std::nullopt;
        return gap > src ? gap - 1 : gap;
    }
}
