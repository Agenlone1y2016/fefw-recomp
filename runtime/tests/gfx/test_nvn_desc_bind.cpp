// SPDX-License-Identifier: GPL-3.0-or-later
// Unit tests for Vulkan 1.3 section 14.2.2 descriptor-set binding planner (src/gfx/nvn/nvn_desc_bind.h).
// Runs targeted regressions and a 10,000-draw randomized sequence against a literal Vulkan 1.3
// section 14.2.2 command-buffer compatibility/disturbance simulator.
#include <array>
#include <cstdint>

#include "nvn_desc_bind.h"
#include "test_framework.h"

NXTEST_GROUP(gfx_nvn_desc_bind)

using nxrt::nvn::be::gpu::GfxDescBindPlan;
using nxrt::nvn::be::gpu::GfxDescState;
using nxrt::nvn::be::gpu::apply_gfx_desc_bind;
using nxrt::nvn::be::gpu::kDescSetCount;
using nxrt::nvn::be::gpu::plan_compute_desc_gaps;
using nxrt::nvn::be::gpu::plan_gfx_desc_bind;

namespace {

constexpr uint64_t kEmptyLayout = 0xE000ull;
constexpr uint64_t kEmptyDs = 0xED50ull;

struct LayoutDesc {
    uint64_t push_key = 0;
    uint64_t sets[kDescSetCount] = {};
    bool has_set[kDescSetCount] = {};
    bool push_set0 = false;
};

// Literal Vulkan 1.3 section 14.2.2 command-buffer bind-point simulator.
struct VkSpecBindSim {
    struct BoundSlot {
        bool bound = false;
        bool is_push = false;
        uint64_t ds = 0;
        uint64_t push_val = 0;
        uint64_t layout_push_key = 0;
        uint64_t layout_sets[kDescSetCount] = {};
    };
    BoundSlot slot[kDescSetCount] = {};

    bool compatible_for_set(uint32_t s, const LayoutDesc& pl) const {
        if (!slot[s].bound) return false;
        if (slot[s].layout_push_key != pl.push_key) return false;
        for (uint32_t k = 0; k <= s; ++k) {
            if (slot[s].layout_sets[k] != pl.sets[k]) return false;
        }
        return true;
    }

    void push_set0(const LayoutDesc& pl, uint64_t val) {
        const bool keep_higher = compatible_for_set(0, pl);
        if (!keep_higher) {
            for (uint32_t k = 1; k < kDescSetCount; ++k) slot[k] = BoundSlot{};
        }
        slot[0].bound = true;
        slot[0].is_push = true;
        slot[0].ds = 0;
        slot[0].push_val = val;
        slot[0].layout_push_key = pl.push_key;
        slot[0].layout_sets[0] = pl.sets[0];
    }

    void bind_range(const LayoutDesc& pl, uint32_t first, uint32_t count, const uint64_t* ds) {
        // Section 14.2.2: binding sets [first, first + count) sequentially.
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t n = first + i;
            bool lower_ok = true;
            for (uint32_t k = 0; k < n; ++k) {
                if (slot[k].bound && !compatible_for_set(k, pl)) {
                    lower_ok = false;
                    break;
                }
            }
            if (!lower_ok) {
                for (uint32_t k = 0; k < n; ++k) slot[k] = BoundSlot{};
            }
            const bool keep_higher = lower_ok && compatible_for_set(n, pl);
            if (!keep_higher) {
                for (uint32_t k = n + 1; k < kDescSetCount; ++k) slot[k] = BoundSlot{};
            }
            slot[n].bound = true;
            slot[n].is_push = false;
            slot[n].ds = ds[i];
            slot[n].push_val = 0;
            slot[n].layout_push_key = pl.push_key;
            for (uint32_t k = 0; k <= n; ++k) slot[n].layout_sets[k] = pl.sets[k];
        }
    }

    bool verify_draw(const LayoutDesc& pl, bool expect_push0, uint64_t expect_push_val,
                     const uint64_t expect_ds[kDescSetCount]) const {
        for (uint32_t s = 0; s < kDescSetCount; ++s) {
            if (s == 0 && expect_push0) {
                if (!slot[0].bound || !slot[0].is_push || slot[0].push_val != expect_push_val) return false;
                if (!compatible_for_set(0, pl)) return false;
                continue;
            }
            if (!pl.has_set[s]) continue;
            if (!slot[s].bound || slot[s].is_push || slot[s].ds != expect_ds[s]) return false;
            if (!compatible_for_set(s, pl)) return false;
            // Pipeline can only access set s if all lower bound sets were bound with compatible layouts.
            for (uint32_t k = 0; k < s; ++k) {
                if (slot[k].bound && !compatible_for_set(k, pl)) return false;
            }
        }
        return true;
    }
};

struct Push0CacheSim {
    bool valid = false;
    uint64_t set0_layout = 0;
    uint64_t push_key = 0;
    uint64_t val = 0;

    bool push(VkSpecBindSim& cb, const LayoutDesc& pl, uint64_t new_val) {
        const bool same = valid && set0_layout == pl.sets[0] && push_key == pl.push_key && val == new_val;
        valid = true;
        set0_layout = pl.sets[0];
        push_key = pl.push_key;
        val = new_val;
        if (same) return false;
        cb.push_set0(pl, new_val);
        return true;
    }
};

bool is_contiguous_prefix(uint8_t mask) {
    return (mask & static_cast<uint8_t>(mask + 1)) == 0;
}

bool execute_gfx_draw(VkSpecBindSim& cb, GfxDescState& st, Push0CacheSim& p0,
                      const LayoutDesc& pl, uint64_t push_val,
                      const uint64_t ds_in[kDescSetCount], uint32_t* out_calls = nullptr) {
    uint64_t ds[kDescSetCount] = {};
    for (uint32_t s = 0; s < kDescSetCount; ++s) ds[s] = ds_in[s];
    const bool will_push0 = pl.has_set[0] && pl.push_set0;
    GfxDescBindPlan plan = plan_gfx_desc_bind(st, pl.push_key, pl.sets, pl.has_set, ds, will_push0);
    for (uint32_t g = 0; g < kDescSetCount; ++g) {
        if (plan.need_empty[g]) ds[g] = kEmptyDs;
    }
    if (plan.invalidate_push0 || plan.state_incomplete) p0.valid = false;
    bool pushed = false;
    if (will_push0) pushed = p0.push(cb, pl, push_val);
    uint32_t calls = 0;
    if (plan.any_bind) {
        for (uint32_t i = 0; i < kDescSetCount;) {
            if (!plan.need_bind[i]) { ++i; continue; }
            uint32_t j = i + 1;
            while (j < kDescSetCount && plan.need_bind[j]) ++j;
            cb.bind_range(pl, i, j - i, ds + i);
            ++calls;
            i = j;
        }
    }
    if (out_calls) *out_calls = calls;
    if (pushed || plan.any_bind || plan.state_incomplete) {
        if (apply_gfx_desc_bind(st, plan, pl.push_key, pl.sets, ds, will_push0, pushed, false)) {
            p0.valid = false;
        }
    }
    if (!is_contiguous_prefix(st.valid_mask)) return false;
    return cb.verify_draw(pl, will_push0, push_val, ds_in);
}

LayoutDesc make_layout(uint64_t push_key, uint64_t l0, uint64_t l1, uint64_t l2, uint64_t l3, uint64_t l4,
                       bool push_set0 = true) {
    LayoutDesc pl;
    pl.push_key = push_key;
    pl.sets[0] = l0 ? l0 : kEmptyLayout;
    pl.sets[1] = l1 ? l1 : kEmptyLayout;
    pl.sets[2] = l2 ? l2 : kEmptyLayout;
    pl.sets[3] = l3 ? l3 : kEmptyLayout;
    pl.sets[4] = l4;
    pl.has_set[0] = l0 != 0;
    pl.has_set[1] = l1 != 0;
    pl.has_set[2] = l2 != 0;
    pl.has_set[3] = l3 != 0;
    pl.has_set[4] = l4 != 0;
    pl.push_set0 = pl.has_set[0] && push_set0;
    return pl;
}

}  // namespace

NXTEST(gap_after_ssbo_preserves_set0_push) {
    VkSpecBindSim cb;
    GfxDescState st;
    Push0CacheSim p0;

    // Draw 1: set 0 pushed (L0), set 1 SSBO (L1), set 2 textures (L2a), set 4 pool (L4).
    const LayoutDesc pl1 = make_layout(0, 0x10, 0x20, 0x30, 0, 0x50, true);
    const uint64_t ds1[kDescSetCount] = {0, 0x101, 0x201, 0, 0x401};
    CHECK(execute_gfx_draw(cb, st, p0, pl1, 0xAAAA, ds1));
    CHECK_EQ(st.valid_mask, uint8_t{0x1f});

    // Draw 2: same set 0 (L0) with IDENTICAL push values, NO set 1 (empty), different set 2 (L2b).
    // Binding set 2 across incompatible set 1 without filling set 1 with empty_ds would disturb set 0.
    const LayoutDesc pl2 = make_layout(0, 0x10, 0, 0x31, 0, 0x50, true);
    const uint64_t ds2[kDescSetCount] = {0, 0, 0x202, 0, 0x401};
    uint32_t calls = 0;
    CHECK(execute_gfx_draw(cb, st, p0, pl2, 0xAAAA, ds2, &calls));
    CHECK_EQ(calls, 1u);   // sets 1..4 bound in a single contiguous vkCmdBindDescriptorSets call
    CHECK(cb.slot[0].bound && cb.slot[0].push_val == 0xAAAA);

    // Draw 3: same layout as Draw 2 with different set 2 handle -> set 1 empty already compatible, only set 2 binds.
    const uint64_t ds3[kDescSetCount] = {0, 0, 0x203, 0, 0x401};
    CHECK(execute_gfx_draw(cb, st, p0, pl2, 0xAAAA, ds3, &calls));
    CHECK_EQ(calls, 1u);
    CHECK(cb.slot[4].ds == 0x401);   // set 4 elided and undisturbed
}

NXTEST(set0_only_draw_does_not_mask_still_bound_set1) {
    VkSpecBindSim cb;
    GfxDescState st;
    Push0CacheSim p0;

    // Draw 1 binds [L0, L1, L2a].
    const LayoutDesc pl1 = make_layout(0, 0x10, 0x20, 0x30, 0, 0, true);
    const uint64_t ds1[kDescSetCount] = {0, 0x101, 0x201, 0, 0};
    CHECK(execute_gfx_draw(cb, st, p0, pl1, 0x1111, ds1));

    // Draw 2 only uses set 0 (L0, empty sets 1..4) and pushes new UBO values.
    // Because set 0 was compatible, sets 1 and 2 remain bound with pl1 on the command buffer;
    // tracked state must NOT overwrite set_layout[1] with empty.
    const LayoutDesc pl2 = make_layout(0, 0x10, 0, 0, 0, 0, true);
    const uint64_t ds2[kDescSetCount] = {0, 0, 0, 0, 0};
    CHECK(execute_gfx_draw(cb, st, p0, pl2, 0x2222, ds2));
    CHECK_EQ(st.set_layout[1], 0x20ull);
    CHECK_EQ(st.valid_mask, uint8_t{0x07});

    // Draw 3 uses [L0, empty, L2b]: must still see set 1 as L1 (incompatible), bind empty_ds at set 1,
    // and preserve set 0 = 0x2222.
    const LayoutDesc pl3 = make_layout(0, 0x10, 0, 0x31, 0, 0, true);
    const uint64_t ds3[kDescSetCount] = {0, 0, 0x202, 0, 0};
    CHECK(execute_gfx_draw(cb, st, p0, pl3, 0x2222, ds3));
    CHECK(cb.slot[0].bound && cb.slot[0].push_val == 0x2222);
}

NXTEST(middle_gap_preserves_elided_set0_and_set1) {
    VkSpecBindSim cb;
    GfxDescState st;
    Push0CacheSim p0;

    // Draw 1: [L0, L1, L2, L3a, L4].
    const LayoutDesc pl1 = make_layout(0, 0x10, 0x20, 0x30, 0x40, 0x50, true);
    const uint64_t ds1[kDescSetCount] = {0, 0x101, 0x201, 0x301, 0x401};
    CHECK(execute_gfx_draw(cb, st, p0, pl1, 0x5555, ds1));

    // Draw 2: [L0, L1, empty, L3b, L4] with identical set 0 and set 1 (both elided).
    // Must fill set 2 with empty_ds so binding set 3..4 does not disturb elided sets 0 and 1.
    const LayoutDesc pl2 = make_layout(0, 0x10, 0x20, 0, 0x41, 0x50, true);
    const uint64_t ds2[kDescSetCount] = {0, 0x101, 0, 0x302, 0x401};
    CHECK(execute_gfx_draw(cb, st, p0, pl2, 0x5555, ds2));
    CHECK(cb.slot[0].bound && cb.slot[0].push_val == 0x5555);
    CHECK(cb.slot[1].bound && cb.slot[1].ds == 0x101);
}

NXTEST(set0_absent_and_push_constant_transitions) {
    VkSpecBindSim cb;
    GfxDescState st;
    Push0CacheSim p0;

    // Draw 1 has no set 0: [empty, L1, L2].
    const LayoutDesc pl_no0 = make_layout(0, 0, 0x20, 0x30, 0, 0, false);
    const uint64_t ds_no0[kDescSetCount] = {0, 0x101, 0x201, 0, 0};
    CHECK(execute_gfx_draw(cb, st, p0, pl_no0, 0, ds_no0));
    CHECK_EQ(st.valid_mask, uint8_t{0x07});
    CHECK_EQ(cb.slot[0].ds, kEmptyDs);

    // Draw 2 adds pushed set 0: [L0, L1, L2] -> compat == 0, rebinds all sets cleanly.
    const LayoutDesc pl_with0 = make_layout(0, 0x10, 0x20, 0x30, 0, 0, true);
    const uint64_t ds_with0[kDescSetCount] = {0, 0x101, 0x201, 0, 0};
    CHECK(execute_gfx_draw(cb, st, p0, pl_with0, 0x7777, ds_with0));

    // Draw 3 changes push constant key (e.g. alpha-test variant): compat == 0, forces full re-push & rebind.
    const LayoutDesc pl_alpha = make_layout(1, 0x10, 0x20, 0x30, 0, 0, true);
    CHECK(execute_gfx_draw(cb, st, p0, pl_alpha, 0x7777, ds_with0));

    // Draw 4 drops set 0 again: [empty, L1, L2] with push_key 1.
    const LayoutDesc pl_no0_a = make_layout(1, 0, 0x20, 0x30, 0, 0, false);
    CHECK(execute_gfx_draw(cb, st, p0, pl_no0_a, 0, ds_no0));
}

NXTEST(compute_gaps_filled_for_contiguous_spec_compliant_binds) {
    VkSpecBindSim cb;

    // Dispatch 1: [L0, L1, L2, L3, L4].
    const LayoutDesc cs1 = make_layout(0, 0x10, 0x20, 0x30, 0x40, 0x50, true);
    const uint64_t ds1[kDescSetCount] = {0, 0x11, 0x21, 0x31, 0x41};
    cb.push_set0(cs1, 0xC001);
    cb.bind_range(cs1, 1, 4, ds1 + 1);
    CHECK(cb.verify_draw(cs1, true, 0xC001, ds1));

    // Dispatch 2: [L0, L1, empty, L3b, L4]. Without filling gap 2, binding set 3..4 across
    // incompatible set 2 (0x30 != empty) would disturb sets 0 and 1 (SSBOs!).
    const LayoutDesc cs2 = make_layout(0, 0x10, 0x20, 0, 0x41, 0x50, true);
    uint64_t ds2[kDescSetCount] = {0, 0x12, 0, 0x32, 0x41};
    const uint64_t expect2[kDescSetCount] = {0, 0x12, 0, 0x32, 0x41};
    bool need_empty[kDescSetCount] = {};
    CHECK(plan_compute_desc_gaps(cs2.has_set, ds2, true, need_empty));
    CHECK(!need_empty[0] && !need_empty[1] && need_empty[2] && !need_empty[3] && !need_empty[4]);
    cb.push_set0(cs2, 0xC002);
    for (uint32_t g = 0; g < kDescSetCount; ++g)
        if (need_empty[g]) ds2[g] = kEmptyDs;
    cb.bind_range(cs2, 1, 4, ds2 + 1);
    CHECK(cb.verify_draw(cs2, true, 0xC002, expect2));

    // Dispatch 3: no set 0, no set 2: [empty, L1, empty, L3b, empty].
    const LayoutDesc cs3 = make_layout(0, 0, 0x20, 0, 0x41, 0, false);
    uint64_t ds3[kDescSetCount] = {0, 0x13, 0, 0x33, 0};
    const uint64_t expect3[kDescSetCount] = {0, 0x13, 0, 0x33, 0};
    CHECK(plan_compute_desc_gaps(cs3.has_set, ds3, false, need_empty));
    CHECK(need_empty[0] && !need_empty[1] && need_empty[2] && !need_empty[3] && !need_empty[4]);
    for (uint32_t g = 0; g < kDescSetCount; ++g)
        if (need_empty[g]) ds3[g] = kEmptyDs;
    cb.bind_range(cs3, 0, 4, ds3);
    CHECK(cb.verify_draw(cs3, false, 0, expect3));

    // Dispatch 4: missing required non-empty set -> plan_compute_desc_gaps returns false so dispatch is skipped.
    const uint64_t ds_missing[kDescSetCount] = {0, 0, 0, 0x33, 0};
    CHECK(!plan_compute_desc_gaps(cs3.has_set, ds_missing, false, need_empty));
}

NXTEST(incomplete_or_alloc_failure_resets_state_cleanly) {
    GfxDescState st;
    st.push_key = 0;
    st.valid_mask = 0x07;
    st.set_layout[0] = 0x10;
    st.set_layout[1] = 0x20;
    st.set_layout[2] = 0x30;
    st.ds[1] = 0x101;
    st.ds[2] = 0x201;

    // Missing required non-empty lower set (e.g. build_set OOM) while binding set 2 -> state_incomplete.
    const LayoutDesc pl = make_layout(0, 0x10, 0x21, 0x31, 0, 0, true);
    const uint64_t ds_missing[kDescSetCount] = {0, 0, 0x202, 0, 0};
    const GfxDescBindPlan plan = plan_gfx_desc_bind(st, pl.push_key, pl.sets, pl.has_set, ds_missing, true);
    CHECK(plan.state_incomplete);
    CHECK(apply_gfx_desc_bind(st, plan, pl.push_key, pl.sets, ds_missing, true, true, false));
    CHECK_EQ(st.valid_mask, uint8_t{0});

    // Missing required highest non-empty set (s >= max_bind) also marks state_incomplete.
    const uint64_t ds_missing_hi[kDescSetCount] = {0, 0x102, 0, 0, 0};
    const GfxDescBindPlan p_hi = plan_gfx_desc_bind(st, pl.push_key, pl.sets, pl.has_set, ds_missing_hi, true);
    CHECK(p_hi.state_incomplete);

    // Empty-set allocation failure also forces a clean state reset when passed to apply_gfx_desc_bind.
    st.valid_mask = 0x07;
    const LayoutDesc pl_gap = make_layout(0, 0x10, 0, 0x31, 0, 0, true);
    const uint64_t ds_gap[kDescSetCount] = {0, 0, 0x202, 0, 0};
    const GfxDescBindPlan p2 = plan_gfx_desc_bind(st, pl_gap.push_key, pl_gap.sets, pl_gap.has_set, ds_gap, true);
    CHECK(p2.need_empty[1]);
    CHECK(apply_gfx_desc_bind(st, p2, pl_gap.push_key, pl_gap.sets, ds_gap, true, false, true));
    CHECK_EQ(st.valid_mask, uint8_t{0});
}

NXTEST(randomized_10000_draw_vulkan_spec_stress) {
    uint64_t rng = 0x9e3779b97f4a7c15ull;
    auto next_u64 = [&]() {
        rng ^= rng >> 12;
        rng ^= rng << 25;
        rng ^= rng >> 27;
        return rng * 0x2545F4914F6CDD1Dull;
    };

    VkSpecBindSim cb;
    GfxDescState st;
    Push0CacheSim p0;

    // Set 0 layouts: 0=empty, 0x10/0x11=push0, 0x18/0x19=non-push0 (distinct layouts, as in prog_layout()).
    const uint64_t l0_pool[5] = {0, 0x10, 0x11, 0x18, 0x19};
    const uint64_t l1_pool[4] = {0, 0x20, 0x21, 0x22};
    const uint64_t l2_pool[4] = {0, 0x30, 0x31, 0x32};
    const uint64_t l3_pool[3] = {0, 0x40, 0x41};
    const uint64_t l4_pool[2] = {0, 0x50};

    for (int iter = 0; iter < 10000; ++iter) {
        if (iter % 250 == 0) {
            cb = VkSpecBindSim{};
            st = GfxDescState{};
            p0 = Push0CacheSim{};
        }
        const uint64_t pkey = next_u64() % 3;
        const uint64_t l0 = l0_pool[next_u64() % 5];
        const bool is_push0 = (l0 == 0x10 || l0 == 0x11);
        const LayoutDesc pl = make_layout(pkey, l0, l1_pool[next_u64() % 4], l2_pool[next_u64() % 4],
                                          l3_pool[next_u64() % 3], l4_pool[next_u64() % 2], is_push0);
        uint64_t ds[kDescSetCount] = {};
        for (uint32_t s = 0; s < kDescSetCount; ++s) {
            if (!pl.has_set[s]) continue;
            if (s == 0 && pl.push_set0) continue;
            ds[s] = (static_cast<uint64_t>(s + 1) << 12) | (next_u64() % 4) | 1ull;
        }
        const uint64_t push_val = (next_u64() % 4) + 1;
        CHECK(execute_gfx_draw(cb, st, p0, pl, push_val, ds));
    }
}
