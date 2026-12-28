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

    std::puts("Subresource clamp: PASS (in-bounds, over-extent, overflow, out-of-range base, view clamping)");
    return 0;
}
