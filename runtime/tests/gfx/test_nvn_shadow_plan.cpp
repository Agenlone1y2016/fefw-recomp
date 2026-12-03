// SPDX-License-Identifier: GPL-3.0-or-later
// Unit tests for compute shadow planning helpers (src/gfx/nvn/nvn_shadow_plan.h):
// exact (addr, size) keys, dirty-page span clamping, whole-page re-arm calculation,
// draw read-forwarding containment/alignment, page overlap, and LRU VRAM eviction.
#include <cstdint>
#include <unordered_set>
#include <vector>

#include "nvn_shadow_plan.h"
#include "test_framework.h"

NXTEST_GROUP(gfx_nvn_shadow_plan)

using nxrt::nvn::be::gpu::PoolAddrRange;
using nxrt::nvn::be::gpu::ShadowDirtySpan;
using nxrt::nvn::be::gpu::ShadowEvictItem;
using nxrt::nvn::be::gpu::ShadowKey;
using nxrt::nvn::be::gpu::ShadowKeyHash;
using nxrt::nvn::be::gpu::plan_shadow_dirty_spans;
using nxrt::nvn::be::gpu::plan_shadow_evictions;
using nxrt::nvn::be::gpu::shadow_allow_copy_fill;
using nxrt::nvn::be::gpu::shadow_bytes_overlap;
using nxrt::nvn::be::gpu::shadow_pages_overlap;
using nxrt::nvn::be::gpu::shadow_range_servable;
using nxrt::nvn::be::gpu::shadow_whole_pages;
using nxrt::nvn::be::gpu::subtract_live_pool_ranges;

namespace {
constexpr uint64_t kPg = 4096;
constexpr uint64_t kMiB = 1ull << 20;
}  // namespace

NXTEST(shadow_key_distinguishes_addr_and_size) {
    ShadowKey a{0x7100001000ull, 4096};
    ShadowKey b{0x7100001000ull, 8192};
    ShadowKey c{0x7100002000ull, 4096};
    CHECK(a == a);
    CHECK(!(a == b));
    CHECK(!(a == c));
    std::unordered_set<ShadowKey, ShadowKeyHash> set;
    set.insert(a);
    set.insert(b);
    set.insert(c);
    CHECK_EQ(set.size(), size_t{3});
    CHECK(set.count(a) == 1);
    CHECK(set.count(b) == 1);
    CHECK(set.count(c) == 1);
}

NXTEST(dirty_spans_all_clean_and_all_dirty) {
    const uint64_t base = 0x1000000ull;
    std::vector<ShadowDirtySpan> spans;

    // Page-aligned 4-page buffer, all valid -> 0 spans.
    plan_shadow_dirty_spans(base + 2 * kPg, 4 * kPg, base, kPg, [](uint64_t) { return true; }, spans);
    CHECK(spans.empty());

    // Same buffer, all dirty -> 1 merged span covering the entire buffer.
    plan_shadow_dirty_spans(base + 2 * kPg, 4 * kPg, base, kPg, [](uint64_t) { return false; }, spans);
    CHECK_EQ(spans.size(), size_t{1});
    CHECK_EQ(spans[0].first_page, 2ull);
    CHECK_EQ(spans[0].page_count, 4ull);
    CHECK_EQ(spans[0].byte_offset, 0ull);
    CHECK_EQ(spans[0].byte_size, 4 * kPg);
}

NXTEST(dirty_spans_clamps_unaligned_boundaries_and_splits_runs) {
    const uint64_t base = 0x2000000ull;
    // Range starts 256 bytes into page 1 and ends 512 bytes into page 5:
    //   page 1: [256, 4096) -> 3840 bytes (dst offset 0)
    //   page 2: full 4096 bytes
    //   page 3: full 4096 bytes (valid -> skipped)
    //   page 4: full 4096 bytes
    //   page 5: [0, 512) -> 512 bytes
    const uint64_t addr = base + kPg + 256;
    const uint64_t size = 3840 + kPg + kPg + kPg + 512;
    std::vector<ShadowDirtySpan> spans;
    plan_shadow_dirty_spans(addr, size, base, kPg, [](uint64_t p) { return p == 3; }, spans);
    CHECK_EQ(spans.size(), size_t{2});

    // Run 0: pages 1..2 -> bytes [0, 3840 + 4096)
    CHECK_EQ(spans[0].first_page, 1ull);
    CHECK_EQ(spans[0].page_count, 2ull);
    CHECK_EQ(spans[0].byte_offset, 0ull);
    CHECK_EQ(spans[0].byte_size, 3840ull + kPg);

    // Run 1: pages 4..5 -> starts at offset (3840 + 4096 + 4096), length (4096 + 512)
    CHECK_EQ(spans[1].first_page, 4ull);
    CHECK_EQ(spans[1].page_count, 2ull);
    CHECK_EQ(spans[1].byte_offset, 3840ull + 2 * kPg);
    CHECK_EQ(spans[1].byte_size, kPg + 512ull);
    CHECK_EQ(spans[1].byte_offset + spans[1].byte_size, size);

    // Sub-page range wholly within one page: clamped to exact size.
    plan_shadow_dirty_spans(base + 128, 300, base, kPg, [](uint64_t) { return false; }, spans);
    CHECK_EQ(spans.size(), size_t{1});
    CHECK_EQ(spans[0].first_page, 0ull);
    CHECK_EQ(spans[0].page_count, 1ull);
    CHECK_EQ(spans[0].byte_offset, 0ull);
    CHECK_EQ(spans[0].byte_size, 300ull);
}

NXTEST(whole_pages_excludes_partial_boundary_pages) {
    uint64_t f = 0, e = 0;

    // Exact page-aligned range [8192, 20480): pages [2, 5).
    CHECK(shadow_whole_pages(2 * kPg, 3 * kPg, kPg, &f, &e));
    CHECK_EQ(f, 2ull);
    CHECK_EQ(e, 5ull);

    // Unaligned start & end spanning pages 1..5 -> only interior pages [2, 5) are wholly inside.
    CHECK(shadow_whole_pages(kPg + 64, 4 * kPg, kPg, &f, &e));
    CHECK_EQ(f, 2ull);
    CHECK_EQ(e, 5ull);

    // Unaligned start only -> excludes first page, includes last page.
    CHECK(shadow_whole_pages(kPg + 64, 2 * kPg - 64, kPg, &f, &e));
    CHECK_EQ(f, 2ull);
    CHECK_EQ(e, 3ull);

    // Range spanning 2 partial pages (no whole page inside) -> returns false.
    CHECK(!shadow_whole_pages(kPg - 512, 1024, kPg, &f, &e));
    CHECK_EQ(f, 1ull);
    CHECK_EQ(e, 1ull);

    // Sub-page range -> returns false.
    CHECK(!shadow_whole_pages(100, 500, kPg, &f, &e));
    CHECK(!shadow_whole_pages(0, 0, kPg, &f, &e));
}

NXTEST(range_servable_checks_containment_alignment_and_exact) {
    const uint64_t sh_addr = 0x4000000ull;
    const uint64_t sh_size = 65536;

    // Exact match passes all modes.
    CHECK(shadow_range_servable(sh_addr, sh_size, sh_addr, sh_size, 256, false));
    CHECK(shadow_range_servable(sh_addr, sh_size, sh_addr, sh_size, 256, true));

    // Aligned sub-range passes read-only, fails require_exact (writable draw SSBO).
    CHECK(shadow_range_servable(sh_addr, sh_size, sh_addr + 256, 1024, 256, false));
    CHECK(!shadow_range_servable(sh_addr, sh_size, sh_addr + 256, 1024, 256, true));

    // Unaligned relative offset fails UBO/SSBO alignment even if inside the shadow.
    CHECK(!shadow_range_servable(sh_addr, sh_size, sh_addr + 128, 1024, 256, false));
    CHECK(shadow_range_servable(sh_addr, sh_size, sh_addr + 128, 1024, 64, false));
    CHECK(shadow_range_servable(sh_addr, sh_size, sh_addr + 128, 1024, 1, false));

    // Non-power-of-two alignment (defensive path).
    CHECK(shadow_range_servable(sh_addr, sh_size, sh_addr + 48, 64, 24, false));
    CHECK(!shadow_range_servable(sh_addr, sh_size, sh_addr + 32, 64, 24, false));

    // Out of bounds (before start, past end, overflow) fails.
    CHECK(!shadow_range_servable(sh_addr, sh_size, sh_addr - 256, 512, 256, false));
    CHECK(!shadow_range_servable(sh_addr, sh_size, sh_addr + sh_size - 256, 512, 256, false));
    CHECK(!shadow_range_servable(sh_addr, sh_size, sh_addr, sh_size + 1, 1, false));
    CHECK(!shadow_range_servable(sh_addr, sh_size, sh_addr, 0, 1, false));
}

NXTEST(pages_overlap_handles_shared_boundary_pages) {
    // Disjoint byte ranges sharing page 0x1000 overlap at page granularity, but NOT at byte granularity.
    CHECK(shadow_pages_overlap(0x1000, 128, 0x1800, 128, kPg));
    CHECK(!shadow_bytes_overlap(0x1000, 128, 0x1800, 128));
    CHECK(!shadow_bytes_overlap(0x1000, 2048, 0x1800, 2048));
    CHECK(shadow_bytes_overlap(0x1000, 2049, 0x1800, 2048));
    // Adjacent page-aligned ranges [0x1000, 0x2000) and [0x2000, 0x3000) do not overlap.
    CHECK(!shadow_pages_overlap(0x1000, kPg, 0x2000, kPg, kPg));
    CHECK(!shadow_bytes_overlap(0x1000, kPg, 0x2000, kPg));
    // Overlapping by 1 byte into page 0x2000 overlaps.
    CHECK(shadow_pages_overlap(0x1000, kPg + 1, 0x2000, kPg, kPg));
    CHECK(shadow_bytes_overlap(0x1000, kPg + 1, 0x2000, kPg));
    // Zero-sized ranges never overlap.
    CHECK(!shadow_pages_overlap(0x1000, 0, 0x1000, kPg, kPg));
    CHECK(!shadow_bytes_overlap(0x1000, 0, 0x1000, kPg));
}

NXTEST(eviction_picks_lru_unpinned_and_respects_cap) {
    std::vector<ShadowEvictItem> items = {
        {ShadowKey{0x1000, 4 * kMiB}, 4 * kMiB, 100, false},  // oldest unpinned
        {ShadowKey{0x2000, 8 * kMiB}, 8 * kMiB, 50, true},    // oldest, but pinned -> must be skipped
        {ShadowKey{0x3000, 6 * kMiB}, 6 * kMiB, 200, false},  // second oldest unpinned
        {ShadowKey{0x4000, 2 * kMiB}, 2 * kMiB, 300, false},  // newest unpinned
    };
    const uint64_t live = (4 + 8 + 6 + 2) * kMiB;  // 20 MiB
    std::vector<ShadowKey> evict;

    // Uncapped (0) -> nothing evicted.
    CHECK(plan_shadow_evictions(live, 0, 16 * kMiB, items, evict));
    CHECK(evict.empty());

    // Already fits under 32 MiB cap -> nothing evicted.
    CHECK(plan_shadow_evictions(live, 32 * kMiB, 8 * kMiB, items, evict));
    CHECK(evict.empty());

    // Need 8 MiB under 20 MiB cap -> must free 8 MiB: evicts 4 MiB (serial 100) then 6 MiB (serial 200) = 10 MiB, skipping pinned 8 MiB.
    CHECK(plan_shadow_evictions(live, 20 * kMiB, 8 * kMiB, items, evict));
    CHECK_EQ(evict.size(), size_t{2});
    CHECK(evict[0] == (ShadowKey{0x1000, 4 * kMiB}));
    CHECK(evict[1] == (ShadowKey{0x3000, 6 * kMiB}));

    // Need 14 MiB under 20 MiB cap -> only 12 MiB is unpinned (8 MiB pinned), so cannot fit -> returns false.
    CHECK(!plan_shadow_evictions(live, 20 * kMiB, 14 * kMiB, items, evict));

    // Request larger than entire cap -> returns false immediately with empty list.
    CHECK(!plan_shadow_evictions(live, 10 * kMiB, 12 * kMiB, items, evict));
    CHECK(evict.empty());
}

NXTEST(allow_copy_fill_skips_small_non_atomic_bindings) {
    // Non-atomic bindings below threshold skip mirror_fill and g_shadows (zero-copy mirror binds only).
    CHECK(!shadow_allow_copy_fill(200, kPg, false));
    CHECK(!shadow_allow_copy_fill(kPg - 1, kPg, false));

    // Bindings at or above threshold always allow copy-fill / shadowing.
    CHECK(shadow_allow_copy_fill(kPg, kPg, false));
    CHECK(shadow_allow_copy_fill(16 * kPg, kPg, false));

    // Atomic bindings (e.g. exposure histograms) always allow copy-fill / shadowing regardless of size.
    CHECK(shadow_allow_copy_fill(64, kPg, true));
    CHECK(shadow_allow_copy_fill(200, kPg, true));

    // Threshold 0 enables copy-fill / shadowing for every size.
    CHECK(shadow_allow_copy_fill(1, 0, false));
    CHECK(shadow_allow_copy_fill(200, 0, false));
}

NXTEST(subtract_live_pool_ranges_protects_reused_addresses) {
    const uint64_t base = 0x7100000000ull;
    std::vector<PoolAddrRange> out;

    // No live overlaps: entire range returned unchanged.
    subtract_live_pool_ranges(base, 4 * kMiB, {}, out);
    CHECK_EQ(out.size(), size_t{1});
    CHECK_EQ(out[0].base, base);
    CHECK_EQ(out[0].size, 4 * kMiB);

    // Adjacent non-overlapping live pools at both edges: entire range still uncovered.
    subtract_live_pool_ranges(base, 4 * kMiB,
                              {{base - kMiB, kMiB}, {base + 4 * kMiB, kMiB}}, out);
    CHECK_EQ(out.size(), size_t{1});
    CHECK_EQ(out[0].base, base);
    CHECK_EQ(out[0].size, 4 * kMiB);

    // Exact or superset reuse by a newer live pool: nothing uncovered -> newer pool untouched.
    subtract_live_pool_ranges(base, 4 * kMiB, {{base, 4 * kMiB}}, out);
    CHECK(out.empty());
    subtract_live_pool_ranges(base, 4 * kMiB, {{base - kMiB, 6 * kMiB}}, out);
    CHECK(out.empty());

    // Partial overlaps (unsorted, overlapping live ranges) leave only the exact gaps.
    // Live covers [0.5, 1.5), [1.0, 2.0), and [3.0, 4.5) MiB -> uncovered: [0, 0.5) and [2.0, 3.0).
    subtract_live_pool_ranges(base, 4 * kMiB,
                              {{base + 3 * kMiB, 3 * kMiB / 2},
                               {base + kMiB, kMiB},
                               {base + kMiB / 2, kMiB},
                               {base, 0}},
                              out);
    CHECK_EQ(out.size(), size_t{2});
    CHECK_EQ(out[0].base, base);
    CHECK_EQ(out[0].size, kMiB / 2);
    CHECK_EQ(out[1].base, base + 2 * kMiB);
    CHECK_EQ(out[1].size, kMiB);

    // Middle hole only: live covers [1, 3) MiB -> uncovered: [0, 1) and [3, 4).
    subtract_live_pool_ranges(base, 4 * kMiB, {{base + kMiB, 2 * kMiB}}, out);
    CHECK_EQ(out.size(), size_t{2});
    CHECK_EQ(out[0].base, base);
    CHECK_EQ(out[0].size, kMiB);
    CHECK_EQ(out[1].base, base + 3 * kMiB);
    CHECK_EQ(out[1].size, kMiB);

    // Zero size returns empty.
    subtract_live_pool_ranges(base, 0, {{base, kMiB}}, out);
    CHECK(out.empty());
}
