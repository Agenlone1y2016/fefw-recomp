// SPDX-License-Identifier: GPL-3.0-or-later
// [gfx] residency: VMA texture pool routing and block-aware demotion selection (src/gfx/nvn/nvn_resid_select.h).
#include "nvn_resid_select.h"
#include "test_framework.h"

NXTEST_GROUP(gfx_nvn_resid_select)

using nxrt::gfx::ImagePool;
using nxrt::nvn::CompactCandidate;
using nxrt::nvn::ResidCandidate;
using nxrt::nvn::TexturePoolInput;
using nxrt::nvn::choose_texture_pool;
using nxrt::nvn::select_residency_compactions;
using nxrt::nvn::select_residency_demotions;
using nxrt::nvn::should_advance_demotable_gen;

namespace {
constexpr uint64_t kKiB = 1ull << 10;
constexpr uint64_t kMiB = 1ull << 20;

TexturePoolInput make_demotable_input() {
    TexturePoolInput in;
    in.block_format = true;
    in.transcoded = true;
    in.has_mem = true;
    in.is_2d = true;
    in.transfer_rw = true;
    in.levels = 11;
    in.max_dim = 1024;
    in.residency_dim = 256;
    in.est_bytes = 1365 * kKiB;
    return in;
}
}  // namespace

NXTEST(pool_routes_demotable_textures_into_demotable_pool) {
    const TexturePoolInput bc7 = make_demotable_input();
    CHECK(choose_texture_pool(bc7) == ImagePool::Demotable);

    // Transcoded ASTC stored as RGBA8 (not block-compressed) is still a sampled demotable asset.
    TexturePoolInput rgba_astc = bc7;
    rgba_astc.block_format = false;
    rgba_astc.transcoded = true;
    CHECK(choose_texture_pool(rgba_astc) == ImagePool::Demotable);

    // Native BCn asset (not transcoded) is also demotable.
    TexturePoolInput native_bcn = bc7;
    native_bcn.transcoded = false;
    CHECK(choose_texture_pool(native_bcn) == ImagePool::Demotable);
}

NXTEST(pool_routes_small_and_non_demotable_sampled_textures_to_small_pool) {
    // At/under residency_dim -> Small, never Demotable.
    TexturePoolInput small_dim = make_demotable_input();
    small_dim.max_dim = 256;
    CHECK(choose_texture_pool(small_dim) == ImagePool::Small);

    // Single mip level -> Small.
    TexturePoolInput one_mip = make_demotable_input();
    one_mip.levels = 1;
    CHECK(choose_texture_pool(one_mip) == ImagePool::Small);

    // Under 256 KiB -> Small.
    TexturePoolInput tiny_bytes = make_demotable_input();
    tiny_bytes.est_bytes = 128 * kKiB;
    CHECK(choose_texture_pool(tiny_bytes) == ImagePool::Small);

    // 3D / cubemap (not 2D) block texture -> Small.
    TexturePoolInput not_2d = make_demotable_input();
    not_2d.is_2d = false;
    CHECK(choose_texture_pool(not_2d) == ImagePool::Small);

    // Small uncompressed UI/LUT texture (<= 256 KiB, not a render target) -> Small.
    TexturePoolInput ui;
    ui.has_mem = true;
    ui.is_2d = true;
    ui.est_bytes = 64 * kKiB;
    CHECK(choose_texture_pool(ui) == ImagePool::Small);
}

NXTEST(pool_keeps_targets_depth_and_special_textures_in_default_pool) {
    // Large uncompressed render target / attachment stays in Default.
    TexturePoolInput rt;
    rt.has_mem = true;
    rt.is_2d = true;
    rt.compressible_or_display_flag = true;
    rt.est_bytes = 16 * kMiB;
    CHECK(choose_texture_pool(rt) == ImagePool::Default);

    // Even a small compressible/display target stays in Default.
    rt.est_bytes = 64 * kKiB;
    CHECK(choose_texture_pool(rt) == ImagePool::Default);

    // Depth, sparse, promoted, display, vpool, multisample, scaled all stay in Default.
    for (int mode = 0; mode < 7; ++mode) {
        TexturePoolInput in = make_demotable_input();
        if (mode == 0) in.depth = true;
        else if (mode == 1) in.sparse = true;
        else if (mode == 2) in.promoted = true;
        else if (mode == 3) in.is_display = true;
        else if (mode == 4) in.vpool = true;
        else if (mode == 5) in.multisample = true;
        else if (mode == 6) in.scaled = true;
        CHECK(choose_texture_pool(in) == ImagePool::Default);
    }
}

NXTEST(select_empties_fragmented_block_first_and_stops_when_os_goal_met) {
    // Block 1 (isolated, 32 MiB): only 2 idle textures left (4 MiB total -> 28 MiB stranded!).
    // Block 2 (isolated, 32 MiB): full (30 MiB of older idle textures).
    // Block 3 (isolated, 32 MiB): partial (1 of 4 textures is active, not emptiable).
    std::vector<ResidCandidate> cands = {
        {0, 60000, 2 * kMiB, 1, 2 * kMiB, 32 * kMiB, 2, true},
        {1, 61000, 2 * kMiB, 1, 2 * kMiB, 32 * kMiB, 2, true},
        {2, 200000, 15 * kMiB, 2, 15 * kMiB, 32 * kMiB, 2, true},
        {3, 210000, 15 * kMiB, 2, 15 * kMiB, 32 * kMiB, 2, true},
        {4, 300000, 4 * kMiB, 3, 4 * kMiB, 32 * kMiB, 4, true},
        {5, 310000, 4 * kMiB, 3, 4 * kMiB, 32 * kMiB, 4, true},
        {6, 320000, 4 * kMiB, 3, 4 * kMiB, 32 * kMiB, 4, true},
    };
    // Fragmentation-only pressure: live_pct below trigger (want_live = 0), need 32 MiB back to the OS.
    const auto plan = select_residency_demotions(cands, /*want_live=*/0, /*want_os=*/32 * kMiB, /*want_cap=*/128 * kMiB, 400);
    CHECK_EQ(plan.blocks_emptied, 1u);
    CHECK_EQ(plan.os_bytes_reclaimed, 32 * kMiB);
    CHECK_EQ(plan.tags.size(), 2u);
    // Block 1 emptied (tags 1, 0 in age order); Block 2 and Block 3 untouched!
    CHECK_EQ(plan.tags[0], 1u);
    CHECK_EQ(plan.tags[1], 0u);
}

NXTEST(select_finishes_emptiable_block_instead_of_stopping_mid_block) {
    // One 32 MiB isolated block with 4 idle textures (4 MiB each); want_live is 6 MiB, want_os is 16 MiB.
    // Must demote all 4 so the entire 32 MiB block returns to the OS.
    std::vector<ResidCandidate> cands = {
        {10, 70000, 4 * kMiB, 99, 4 * kMiB, 32 * kMiB, 4, true},
        {11, 71000, 4 * kMiB, 99, 4 * kMiB, 32 * kMiB, 4, true},
        {12, 72000, 4 * kMiB, 99, 4 * kMiB, 32 * kMiB, 4, true},
        {13, 73000, 4 * kMiB, 99, 4 * kMiB, 32 * kMiB, 4, true},
    };
    const auto plan = select_residency_demotions(cands, 6 * kMiB, 16 * kMiB, 64 * kMiB, 400);
    CHECK_EQ(plan.blocks_emptied, 1u);
    CHECK_EQ(plan.os_bytes_reclaimed, 32 * kMiB);
    CHECK_EQ(plan.tags.size(), 4u);
}

NXTEST(select_never_treats_non_isolated_blocks_as_emptiable) {
    // Non-isolated block (shared default pool) cannot guarantee vkFreeMemory even if all image allocs are idle.
    std::vector<ResidCandidate> cands = {
        {0, 100000, 4 * kMiB, 7, 4 * kMiB, 64 * kMiB, 2, false},
        {1, 200000, 4 * kMiB, 7, 4 * kMiB, 64 * kMiB, 2, false},
    };
    const auto plan = select_residency_demotions(cands, 4 * kMiB, 0, 16 * kMiB, 400);
    CHECK_EQ(plan.blocks_emptied, 0u);
    CHECK_EQ(plan.os_bytes_reclaimed, 0ull);
    CHECK_EQ(plan.tags.size(), 1u);
    CHECK_EQ(plan.tags[0], 1u);   // oldest by LRU
}

NXTEST(select_phase2_prefers_nearly_empty_isolated_blocks_under_fragmentation) {
    // Neither block is fully emptiable: Block 10 has 3/4 idle (75%), Block 20 has 1/10 idle (10%, older).
    std::vector<ResidCandidate> cands = {
        {0, 60000, 4 * kMiB, 10, 4 * kMiB, 32 * kMiB, 4, true},
        {1, 61000, 4 * kMiB, 10, 4 * kMiB, 32 * kMiB, 4, true},
        {2, 62000, 4 * kMiB, 10, 4 * kMiB, 32 * kMiB, 4, true},
        {3, 500000, 4 * kMiB, 20, 4 * kMiB, 32 * kMiB, 10, true},
    };
    // Fragmentation-driven (want_os > want_live): prefers Block 10 (75% idle) over Block 20 (10% idle).
    const auto frag = select_residency_demotions(cands, 0, 64 * kMiB, 12 * kMiB, 400);
    CHECK_EQ(frag.tags.size(), 3u);
    CHECK_EQ(frag.tags[0], 2u);
    CHECK_EQ(frag.tags[1], 1u);
    CHECK_EQ(frag.tags[2], 0u);

    // Pure live-VRAM pressure (want_os == 0): uses LRU, picking tag 3 (age 500s) first.
    const auto live = select_residency_demotions(cands, 4 * kMiB, 0, 4 * kMiB, 400);
    CHECK_EQ(live.tags.size(), 1u);
    CHECK_EQ(live.tags[0], 3u);
}

NXTEST(select_falls_back_to_phase2_if_single_emptiable_block_exceeds_count_cap) {
    // An emptiable block with more textures than max_count + grace (64) must not be silently dropped.
    std::vector<ResidCandidate> cands;
    for (size_t i = 0; i < 80; ++i)
        cands.push_back({i, static_cast<uint32_t>(100000 + i), 1 * kMiB, 5, 1 * kMiB, 32 * kMiB, 80, true});
    const auto plan = select_residency_demotions(cands, 5 * kMiB, 32 * kMiB, 5 * kMiB, /*max_count=*/10);
    CHECK_EQ(plan.blocks_emptied, 0u);
    CHECK_EQ(plan.tags.size(), 5u);
    CHECK_EQ(plan.tags[0], 79u);   // oldest first
}

NXTEST(compact_advance_gen_threshold) {
    // Under 4 blocks or under 64 MiB free or under 35% free -> do not advance.
    CHECK(!should_advance_demotable_gen(3, 96 * kMiB, 16 * kMiB));
    CHECK(!should_advance_demotable_gen(4, 128 * kMiB, 80 * kMiB));   // 48 MiB free (< 64 MiB)
    CHECK(!should_advance_demotable_gen(10, 320 * kMiB, 220 * kMiB)); // 100 MiB free = 31.25% (< 35%)
    // >= 4 blocks, >= 64 MiB free, >= 35% free -> advance.
    CHECK(should_advance_demotable_gen(4, 128 * kMiB, 64 * kMiB));    // 64 MiB free = 50%
    CHECK(should_advance_demotable_gen(72, 2304 * kMiB, 917 * kMiB)); // Dagsion case: 60% free
}

NXTEST(compact_selects_sparse_draining_blocks_only_and_orders_sparsest_first) {
    // Active gen is 2. Draining gen 1 has:
    //   Block 10 (32 MiB): 2 allocs, 4 MiB live (12.5% full) -> SPARSE, sparsest!
    //   Block 20 (32 MiB): 2 allocs, 10 MiB live (31.25% full) -> SPARSE
    //   Block 30 (32 MiB): 2 allocs, 24 MiB live (75% full) -> DENSE, must NOT be copied!
    //   Block 40 (32 MiB): 3 live allocs in block, only 2 relocatable -> incomplete, must NOT be copied!
    //   Block 50 (32 MiB): in active gen 2 -> must NOT be copied!
    //   Block 60 (24 MiB): dedicated allocation -> must NOT be copied!
    std::vector<CompactCandidate> cands = {
        {0, 20, 5 * kMiB, 32 * kMiB, 2, 1, false},
        {1, 20, 5 * kMiB, 32 * kMiB, 2, 1, false},
        {2, 10, 2 * kMiB, 32 * kMiB, 2, 1, false},
        {3, 10, 2 * kMiB, 32 * kMiB, 2, 1, false},
        {4, 30, 12 * kMiB, 32 * kMiB, 2, 1, false},
        {5, 30, 12 * kMiB, 32 * kMiB, 2, 1, false},
        {6, 40, 2 * kMiB, 32 * kMiB, 3, 1, false},
        {7, 40, 2 * kMiB, 32 * kMiB, 3, 1, false},
        {8, 50, 2 * kMiB, 32 * kMiB, 1, 2, false},
        {9, 60, 24 * kMiB, 24 * kMiB, 1, 1, true},
    };
    const auto plan = select_residency_compactions(cands, /*current_gen=*/2, /*active_free=*/0, /*dest_block=*/32 * kMiB);
    CHECK_EQ(plan.blocks_planned, 2u);
    CHECK_EQ(plan.copy_bytes, 14 * kMiB);
    CHECK_EQ(plan.reclaim_block_bytes, 64 * kMiB);
    CHECK_EQ(plan.tags.size(), 4u);
    // Block 10 (tags 2, 3) comes before Block 20 (tags 0, 1).
    CHECK_EQ(plan.tags[0], 2u);
    CHECK_EQ(plan.tags[1], 3u);
    CHECK_EQ(plan.tags[2], 0u);
    CHECK_EQ(plan.tags[3], 1u);
}

NXTEST(compact_skips_pointless_one_for_one_block_move) {
    // Single 32 MiB draining block with 10 MiB live and 0 free room in active gen -> would allocate 32 MiB to free 32 MiB.
    std::vector<CompactCandidate> cands = {
        {0, 10, 10 * kMiB, 32 * kMiB, 1, 1, false},
    };
    const auto skip = select_residency_compactions(cands, 2, /*active_free=*/0, 32 * kMiB);
    CHECK_EQ(skip.blocks_planned, 0u);
    CHECK(skip.tags.empty());

    // With 12 MiB of free room already inside active gen -> fits with 0 new blocks, freeing 32 MiB net!
    const auto pack = select_residency_compactions(cands, 2, /*active_free=*/12 * kMiB, 32 * kMiB);
    CHECK_EQ(pack.blocks_planned, 1u);
    CHECK_EQ(pack.tags.size(), 1u);
}

NXTEST(compact_consolidates_oldest_dense_pool_when_many_draining) {
    // Gen 1 has 1 dense 75%-full block (24 MiB / 32 MiB); gen 2 has 1 dense 75%-full block; current gen is 10.
    // Normally neither is picked (>= 60% full). With consolidate_oldest=true, gen 1 is evacuated so its VmaPool can be reaped.
    std::vector<CompactCandidate> cands = {
        {0, 10, 12 * kMiB, 32 * kMiB, 2, 1, false},
        {1, 10, 12 * kMiB, 32 * kMiB, 2, 1, false},
        {2, 20, 24 * kMiB, 32 * kMiB, 1, 2, false},
    };
    const auto normal = select_residency_compactions(cands, 10, /*active_free=*/0, 32 * kMiB, 60, /*consolidate_oldest=*/false);
    CHECK_EQ(normal.blocks_planned, 0u);

    const auto drain = select_residency_compactions(cands, 10, /*active_free=*/0, 32 * kMiB, 60, /*consolidate_oldest=*/true);
    CHECK_EQ(drain.blocks_planned, 1u);
    CHECK_EQ(drain.tags.size(), 2u);
    CHECK_EQ(drain.tags[0], 0u);
    CHECK_EQ(drain.tags[1], 1u);
}
