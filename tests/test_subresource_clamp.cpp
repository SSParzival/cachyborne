// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// Standalone unit tests for subresource range clamping (barriers, sampled transit, image views).
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <limits>
#include "textures/types.h"

using namespace VideoCore;

int main() {
    constexpr SubresourceExtent tex{.levels = 4, .layers = 6};

    // Normal in-bounds partial range stays intact.
    {
        constexpr SubresourceRange r = ClampSubresourceRange({{1, 2}, {2, 3}}, tex);
        assert(r.base.level == 1 && r.base.layer == 2);
        assert(r.extent.levels == 2 && r.extent.layers == 3);
    }

    // Over-long extent from base 0 collapses to full image extent (avoids spurious partial tracking).
    {
        constexpr SubresourceRange r = ClampSubresourceRange({{0, 0}, {16, 32}}, tex);
        assert(r.base == (SubresourceBase{0, 0}));
        assert(r.extent == tex);
    }

    // Partial over-long extent clamps cleanly to remaining mips/layers without wraparound.
    {
        constexpr SubresourceRange r = ClampSubresourceRange({{2, 4}, {10, 10}}, tex);
        assert(r.base.level == 2 && r.base.layer == 4);
        assert(r.extent.levels == 2 && r.extent.layers == 2);
    }

    // Overflow-inducing uint32 extents must not wrap around.
    {
        constexpr u32 max_u32 = std::numeric_limits<u32>::max();
        constexpr SubresourceRange r = ClampSubresourceRange({{1, 2}, {max_u32, max_u32}}, tex);
        assert(r.base.level == 1 && r.base.layer == 2);
        assert(r.extent.levels == 3 && r.extent.layers == 4);
    }

    // Base strictly past limits collapses to empty extent.
    {
        constexpr SubresourceRange r1 = ClampSubresourceRange({{4, 0}, {2, 2}}, tex);
        assert(r1.base.level == 4 && r1.extent.levels == 0);
        constexpr SubresourceRange r2 = ClampSubresourceRange({{0, 99}, {2, 2}}, tex);
        assert(r2.base.layer == 6 && r2.extent.layers == 0);
    }

    // Zero extent stays zero.
    {
        constexpr SubresourceRange r = ClampSubresourceRange({{0, 0}, {0, 3}}, tex);
        assert(r.extent.levels == 0 && r.extent.layers == 3);
    }

    // ImageView clamping guarantees valid non-empty [base, base + count) within limits.
    {
        constexpr SubresourceRange v1 = ClampViewSubresourceRange({{10, 20}, {5, 5}}, tex);
        assert(v1.base.level == 3 && v1.extent.levels == 1);
        assert(v1.base.layer == 5 && v1.extent.layers == 1);

        constexpr SubresourceRange v2 = ClampViewSubresourceRange({{2, 3}, {0, 0}}, tex);
        assert(v2.base.level == 2 && v2.extent.levels == 1);
        assert(v2.base.layer == 3 && v2.extent.layers == 1);

        constexpr u32 max_u32 = std::numeric_limits<u32>::max();
        constexpr SubresourceRange v3 = ClampViewSubresourceRange({{1, 1}, {max_u32, max_u32}}, tex);
        assert(v3.base.level == 1 && v3.extent.levels == 3);
        assert(v3.base.layer == 1 && v3.extent.layers == 5);

        constexpr SubresourceRange v0 = ClampViewSubresourceRange({{0, 0}, {1, 1}}, {0, 0});
        assert(v0.extent.levels == 0 && v0.extent.layers == 0);
    }

    // 3D volume textures: arrayLayers == 1, depth == 16 (e.g. 16x16x16 color grading LUT / fog).
    {
        constexpr SubresourceExtent vol{.levels = 4, .layers = 1};

        // 2DArray slice view preserves depth slices [5, 9) and enforces levelCount == 1 (VUID-04970).
        constexpr SubresourceRange slice_arr =
            ClampViewSubresourceRange({{0, 5}, {2, 4}}, vol, /*volume_depth=*/16, false);
        assert(slice_arr.base.level == 0 && slice_arr.extent.levels == 1);
        assert(slice_arr.base.layer == 5 && slice_arr.extent.layers == 4);

        // 2D slice view at mip 2 (depth 16 >> 2 = 4 slices) clamps slice to [0, 4) with layerCount == 1.
        constexpr SubresourceRange slice_2d =
            ClampViewSubresourceRange({{2, 9}, {3, 8}}, vol, /*volume_depth=*/16, true);
        assert(slice_2d.base.level == 2 && slice_2d.extent.levels == 1);
        assert(slice_2d.base.layer == 3 && slice_2d.extent.layers == 1);

        // 3D view (`e3D`) passes volume_depth=0, single_layer_view=true -> baseArrayLayer=0, layerCount=1.
        constexpr SubresourceRange view_3d =
            ClampViewSubresourceRange({{1, 7}, {3, 4}}, vol, /*volume_depth=*/0, true);
        assert(view_3d.base.level == 1 && view_3d.extent.levels == 3);
        assert(view_3d.base.layer == 0 && view_3d.extent.layers == 1);

        // Non-array 2D view on a 2DArray image enforces layerCount == 1 (VUID-04973).
        constexpr SubresourceRange single_2d =
            ClampViewSubresourceRange({{1, 3}, {2, 5}}, tex, /*volume_depth=*/0, true);
        assert(single_2d.base.level == 1 && single_2d.extent.levels == 2);
        assert(single_2d.base.layer == 3 && single_2d.extent.layers == 1);

        // 3D volume barrier from a 2D slice view (base.layer = 5 > layers=1) MUST NOT collapse to empty!
        constexpr SubresourceRange vol_bar =
            ClampSubresourceRange({{1, 5}, {2, 1}}, vol, /*is_volume=*/true);
        assert(vol_bar.base.level == 1 && vol_bar.extent.levels == 2);
        assert(vol_bar.base.layer == 0 && vol_bar.extent.layers == 1);

        // Empty slice count on a volume barrier still collapses to empty.
        constexpr SubresourceRange vol_empty =
            ClampSubresourceRange({{0, 5}, {1, 0}}, vol, /*is_volume=*/true);
        assert(vol_empty.extent.layers == 0);
    }

    std::puts("Subresource clamp: PASS (in-bounds, over-extent, overflow, out-of-range base, view clamping, 3D volume slices/barriers)");
    return 0;
}
