// SPDX-License-Identifier: GPL-3.0-or-later
// Pure Vulkan 1.3 section 14.2.2 descriptor-set binding planner for the NVN replay.
// Kept header-only and Vulkan-free so CPU unit tests can verify compatibility and disturbance
// invariants against a reference command-buffer simulator across arbitrary multi-draw sequences.
#pragma once

#include <cstdint>

namespace nxrt::nvn::be::gpu {

constexpr uint32_t kDescSetCount = 5;   // sets 0..3 + kPoolSet (4)

// Tracked graphics descriptor-set state on the current command buffer.
// Invariant: valid_mask is always a contiguous prefix of bits 0..M (or 0 when empty).
// For each bit s set in valid_mask, set s is currently bound on the command buffer to ds[s]
// (or pushed descriptors if s == 0 && ds[0] == 0) with a pipeline layout whose push constant
// range signature is push_key and whose descriptor set layouts for 0..s are set_layout[0..s].
struct GfxDescState {
    uint64_t push_key = 0;
    uint64_t set_layout[kDescSetCount] = {};
    uint64_t ds[kDescSetCount] = {};
    uint8_t valid_mask = 0;
};

struct GfxDescBindPlan {
    uint32_t compat = 0;                     // prefix length 0..kDescSetCount compatible with current state
    uint32_t elided = 0;                     // number of real descriptor sets skipped because already bound
    int max_bind = -1;                       // highest set index in need_bind[] (-1 if none)
    bool need_bind[kDescSetCount] = {};      // sets to emit via vkCmdBindDescriptorSets
    bool need_empty[kDescSetCount] = {};     // subset of need_bind[] that need an empty 0-binding VkDescriptorSet
    bool any_bind = false;                   // true iff max_bind >= 0
    bool invalidate_push0 = false;           // true when cached push-descriptor delta state must be cleared first
    bool state_incomplete = false;           // true if a required non-empty lower set was missing (e.g. alloc failure)
};

// Plans graphics descriptor-set binds and empty-gap fills so Vulkan 1.3 section 14.2.2 pipeline layout
// compatibility is always preserved:
// - Every set s < compat is already validly bound with an identical descriptor set layout for 0..s and
//   matching push constant ranges, so binding/pushing sets >= compat never disturbs sets 0..compat-1.
// - Every empty gap g in [compat, max_bind) where !has_set[g] is filled with an empty 0-binding set so
//   binding higher sets > g never crosses a previously bound incompatible layout at g (which per section
//   14.2.2 would disturb all lower sets 0..g-1, including set 0 push descriptors).
// - Maintaining valid_mask as a contiguous prefix 0..M ensures compat never skips over an unbound hole
//   and higher-set disturbance when binding an incompatible set is tracked exactly.
inline GfxDescBindPlan plan_gfx_desc_bind(const GfxDescState& st, uint64_t push_key,
                                          const uint64_t pl_sets[kDescSetCount],
                                          const bool has_set[kDescSetCount],
                                          const uint64_t ds[kDescSetCount],
                                          bool will_push0) {
    GfxDescBindPlan p;
    if (st.valid_mask != 0 && st.push_key == push_key) {
        while (p.compat < kDescSetCount && ((st.valid_mask >> p.compat) & 1u) &&
               st.set_layout[p.compat] == pl_sets[p.compat]) {
            ++p.compat;
        }
    }
    for (uint32_t s = 0; s < kDescSetCount; ++s) {
        if (!ds[s]) {
            if (has_set[s] && !(s == 0 && will_push0)) p.state_incomplete = true;
            continue;
        }
        if (s < p.compat && st.ds[s] == ds[s]) {
            ++p.elided;
        } else {
            p.need_bind[s] = true;
            p.max_bind = static_cast<int>(s);
        }
    }
    if (p.max_bind >= 0) {
        for (uint32_t g = p.compat; g < static_cast<uint32_t>(p.max_bind); ++g) {
            if (p.need_bind[g]) continue;
            if (g == 0 && will_push0) continue;   // push_set0 binds set 0 with pl.layout before vkCmdBindDescriptorSets
            if (!has_set[g]) {
                p.need_empty[g] = true;
                p.need_bind[g] = true;
            } else {
                p.state_incomplete = true;
            }
        }
    }
    p.any_bind = p.max_bind >= 0;
    p.invalidate_push0 = (p.compat == 0) && (will_push0 || p.any_bind);
    return p;
}

// Updates `st` after push_set0 (reported via `pushed`) and vkCmdBindDescriptorSets have executed.
// Returns true if tracked state had to be reset (caller should also invalidate its push_set0 cache).
inline bool apply_gfx_desc_bind(GfxDescState& st, const GfxDescBindPlan& p, uint64_t push_key,
                                const uint64_t pl_sets[kDescSetCount],
                                const uint64_t final_ds[kDescSetCount],
                                bool will_push0, bool pushed, bool empty_alloc_failed) {
    if (p.state_incomplete || empty_alloc_failed || (p.compat == 0 && will_push0 && !pushed)) {
        st = GfxDescState{};
        return true;
    }
    if (!pushed && !p.any_bind) return false;
    int top = p.max_bind;
    if (pushed && top < 0) top = 0;
    if (top >= static_cast<int>(p.compat)) {
        // Binding at compat (or pushing set 0 with compat == 0) disturbs every set > top on the command buffer.
        st.push_key = push_key;
        for (uint32_t s = 0; s <= static_cast<uint32_t>(top); ++s) st.set_layout[s] = pl_sets[s];
        for (uint32_t s = static_cast<uint32_t>(top) + 1; s < kDescSetCount; ++s) {
            st.set_layout[s] = 0;
            st.ds[s] = 0;
        }
        st.valid_mask = static_cast<uint8_t>((1u << (static_cast<uint32_t>(top) + 1)) - 1u);
    }
    // When top < compat, every bound/pushed set was already valid and compatible for its set index,
    // so neither lower nor higher sets on the command buffer were disturbed; keep set_layout[] and valid_mask intact.
    if (pushed) st.ds[0] = 0;
    for (uint32_t s = 0; s < kDescSetCount; ++s) {
        if (p.need_bind[s]) st.ds[s] = final_ds[s];
    }
    return false;
}

// Computes which empty set slots below the highest bound set on the compute bind point need an empty
// 0-binding descriptor set so vkCmdBindDescriptorSets binds a contiguous range with no incompatible gaps.
// Returns false if any required non-empty set is missing (e.g. descriptor allocation failure).
inline bool plan_compute_desc_gaps(const bool has_set[kDescSetCount], const uint64_t ds[kDescSetCount],
                                   bool will_push0, bool out_need_empty[kDescSetCount]) {
    int max_bind = -1;
    bool complete = true;
    for (uint32_t s = 0; s < kDescSetCount; ++s) {
        out_need_empty[s] = false;
        if (ds[s]) {
            max_bind = static_cast<int>(s);
        } else if (has_set[s] && !(s == 0 && will_push0)) {
            complete = false;
        }
    }
    if (!complete || max_bind <= 0) return complete;
    for (uint32_t g = 0; g < static_cast<uint32_t>(max_bind); ++g) {
        if (ds[g]) continue;
        if (g == 0 && will_push0) continue;
        if (!has_set[g]) out_need_empty[g] = true;
    }
    return true;
}

}  // namespace nxrt::nvn::be::gpu
