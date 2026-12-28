// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport textures: the small types of the texture cache.
#pragma once

#include <algorithm>
#include <compare>

#include "common/slot_vector.h"
#include "common/types.h"

namespace VideoCore {

using ImageId = Common::SlotId;
using ImageViewId = Common::SlotId;

struct Extent2D {
    u32 width;
    u32 height;

    bool operator==(const Extent2D&) const = default;
};

struct Extent3D {
    u32 width;
    u32 height;
    u32 depth;

    bool operator==(const Extent3D&) const = default;
};

/// The first mip level and array layer of a part of an image.
struct SubresourceBase {
    u32 level = 0;
    u32 layer = 0;

    auto operator<=>(const SubresourceBase&) const = default;
};

/// How many mip levels and array layers.
struct SubresourceExtent {
    u32 levels = 1;
    u32 layers = 1;

    auto operator<=>(const SubresourceExtent&) const = default;
};

struct SubresourceRange {
    SubresourceBase base;
    SubresourceExtent extent;

    auto operator<=>(const SubresourceRange&) const = default;
};

/// Clamps `range` to `[0, limits)` without uint32 overflow; out-of-range bases collapse to empty extent.
[[nodiscard]] constexpr SubresourceRange ClampSubresourceRange(SubresourceRange range,
                                                               SubresourceExtent limits) noexcept {
    const u32 base_level = std::min(range.base.level, limits.levels);
    const u32 base_layer = std::min(range.base.layer, limits.layers);
    const u32 max_levels = limits.levels - base_level;
    const u32 max_layers = limits.layers - base_layer;
    return {
        .base = {.level = base_level, .layer = base_layer},
        .extent = {.levels = std::min(range.extent.levels, max_levels),
                   .layers = std::min(range.extent.layers, max_layers)},
    };
}

/// Clamps `range` for a Vulkan image view, keeping at least one valid mip level and array layer
/// whenever `limits` is non-empty (VkImageViewCreateInfo requires levelCount >= 1, layerCount >= 1).
[[nodiscard]] constexpr SubresourceRange ClampViewSubresourceRange(SubresourceRange range,
                                                                   SubresourceExtent limits) noexcept {
    if (limits.levels == 0 || limits.layers == 0) {
        return {{0, 0}, {0, 0}};
    }
    const u32 base_level = std::min(range.base.level, limits.levels - 1);
    const u32 base_layer = std::min(range.base.layer, limits.layers - 1);
    const u32 max_levels = limits.levels - base_level;
    const u32 max_layers = limits.layers - base_layer;
    const u32 levels = range.extent.levels == 0 ? 1u : std::min(range.extent.levels, max_levels);
    const u32 layers = range.extent.layers == 0 ? 1u : std::min(range.extent.layers, max_layers);
    return {
        .base = {.level = base_level, .layer = base_layer},
        .extent = {.levels = levels, .layers = layers},
    };
}

} // namespace VideoCore
