// SPDX-License-Identifier: GPL-3.0-or-later
// [gfx] residency: VMA pool classification and block-aware demotion selection. Pure, so unit tests can exercise it without a GPU.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

#include "nxrt/gfx.h"

namespace nxrt::nvn {

struct TexturePoolInput {
    bool block_format = false;                  // chosen VkFormat is block-compressed (BC/ASTC/ETC)
    bool transcoded = false;                    // ASTC transcoded on host/GPU (even if stored as RGBA8)
    bool sparse = false;
    bool depth = false;
    bool promoted = false;
    bool is_display = false;
    bool vpool = false;
    bool has_mem = false;
    bool overflow = false;
    bool scaled = false;                        // render resolution scale != 1.0f
    bool is_2d = false;
    bool multisample = false;
    bool compressible_or_display_flag = false;  // NVN_TEXTURE_FLAGS_COMPRESSIBLE | NVN_TEXTURE_FLAGS_DISPLAY
    bool transfer_rw = false;                   // TRANSFER_SRC and TRANSFER_DST supported
    uint32_t levels = 1;
    uint32_t max_dim = 0;                       // max(width, height)
    uint32_t residency_dim = 256;
    uint64_t est_bytes = 0;
};

// Routes a newly created NVN texture into a dedicated VMA pool by evictability and size so that permanent small textures,
// render targets, and buffers never share VkDeviceMemory blocks with residency-demotable textures.
inline gfx::ImagePool choose_texture_pool(const TexturePoolInput& in) {
    if (in.sparse || in.depth || in.promoted || in.is_display || in.vpool || in.multisample || in.scaled)
        return gfx::ImagePool::Default;
    const bool sampled_asset = in.block_format || in.transcoded;
    if (sampled_asset && in.has_mem && !in.overflow && in.is_2d && in.levels >= 2 && in.transfer_rw &&
        in.est_bytes >= (256u << 10) && in.max_dim > in.residency_dim) {
        return gfx::ImagePool::Demotable;
    }
    if (sampled_asset) return gfx::ImagePool::Small;
    if (!in.compressible_or_display_flag && in.est_bytes <= (256u << 10)) return gfx::ImagePool::Small;
    return gfx::ImagePool::Default;
}

struct ResidCandidate {
    size_t tag = 0;               // caller-defined index
    uint32_t age_ms = 0;          // time since last sampled (already >= idle_ms)
    uint64_t est_save_bytes = 0;  // estimated live bytes freed by demoting this texture
    uint64_t block_id = 0;        // VkDeviceMemory handle (0: unknown)
    uint64_t alloc_bytes = 0;     // VMA allocation size in the block
    uint64_t block_bytes = 0;     // total VkDeviceMemory block size
    uint32_t block_allocs = 0;    // live image allocations currently in the block
    bool isolated = false;        // true when dedicated or in ImagePool::Demotable (no buffers / permanent textures)
};

struct ResidSelectPlan {
    std::vector<size_t> tags;         // ordered candidate tags to demote
    uint32_t blocks_emptied = 0;      // whole isolated blocks fully covered by `tags`
    uint64_t os_bytes_reclaimed = 0;  // sum of block_bytes for those emptied blocks
};

// Chooses which idle candidates to demote so that whole VkDeviceMemory blocks are emptied and returned to the OS first,
// instead of plucking textures across dozens of blocks and leaving OS VRAM usage pinned.
//   want_live_bytes: live VRAM reduction needed (0 if pressure is fragmentation-only)
//   want_os_bytes:   OS VRAM reduction needed (from raw usage >= os_trigger)
//   want_cap_bytes:  upper bound on live bytes demoted in one tick (e.g. 512 MiB)
//   max_count:       soft cap on demoted textures per tick (up to +64 allowed to finish an emptiable block)
inline ResidSelectPlan select_residency_demotions(const std::vector<ResidCandidate>& candidates, uint64_t want_live_bytes,
                                                  uint64_t want_os_bytes, uint64_t want_cap_bytes, size_t max_count = 400) {
    ResidSelectPlan plan;
    if (candidates.empty() || max_count == 0) return plan;
    const uint64_t cap = std::max({want_cap_bytes, want_live_bytes, uint64_t{1}});

    struct BlockGroup {
        uint64_t block_id = 0;
        uint64_t block_bytes = 0;
        uint32_t block_allocs = 0;
        uint64_t idle_alloc_bytes = 0;
        uint32_t min_age_ms = UINT32_MAX;
        uint32_t max_age_ms = 0;
        std::vector<size_t> indices;
        bool emptiable() const { return block_allocs > 0 && indices.size() >= block_allocs; }
        uint64_t stranded_bytes() const { return block_bytes > idle_alloc_bytes ? block_bytes - idle_alloc_bytes : 0; }
        bool partial_emptiable() const { return emptiable() && block_bytes > 0 && idle_alloc_bytes * 4 < block_bytes * 3; }
    };

    std::unordered_map<uint64_t, size_t> block_map;
    std::vector<BlockGroup> blocks;
    std::vector<size_t> ungrouped;
    for (size_t i = 0; i < candidates.size(); ++i) {
        const ResidCandidate& c = candidates[i];
        if (c.isolated && c.block_id != 0 && c.block_allocs > 0) {
            auto [it, inserted] = block_map.emplace(c.block_id, blocks.size());
            if (inserted) {
                BlockGroup bg;
                bg.block_id = c.block_id;
                bg.block_bytes = c.block_bytes;
                bg.block_allocs = c.block_allocs;
                blocks.push_back(std::move(bg));
            }
            BlockGroup& bg = blocks[it->second];
            bg.indices.push_back(i);
            bg.idle_alloc_bytes += c.alloc_bytes;
            bg.min_age_ms = std::min(bg.min_age_ms, c.age_ms);
            bg.max_age_ms = std::max(bg.max_age_ms, c.age_ms);
        } else {
            ungrouped.push_back(i);
        }
    }

    std::vector<size_t> emptiable_blocks;
    std::vector<size_t> partial_blocks;
    for (size_t bi = 0; bi < blocks.size(); ++bi) {
        if (blocks[bi].emptiable()) emptiable_blocks.push_back(bi);
        else partial_blocks.push_back(bi);
    }

    // Phase 1: Emptiable isolated blocks first. Partially-empty fragmented blocks come before full blocks so minimal
    // demotion work immediately frees whole VkDeviceMemory blocks back to the OS.
    std::sort(emptiable_blocks.begin(), emptiable_blocks.end(), [&](size_t a, size_t b) {
        const BlockGroup& ba = blocks[a];
        const BlockGroup& bb = blocks[b];
        const bool pa = ba.partial_emptiable();
        const bool pb = bb.partial_emptiable();
        if (pa != pb) return pa;
        if (pa) {
            const uint64_t sa = ba.stranded_bytes();
            const uint64_t sb = bb.stranded_bytes();
            if (sa != sb) return sa > sb;
            if (ba.min_age_ms != bb.min_age_ms) return ba.min_age_ms > bb.min_age_ms;
            if (ba.indices.size() != bb.indices.size()) return ba.indices.size() < bb.indices.size();
            return ba.block_id < bb.block_id;
        }
        if (ba.min_age_ms != bb.min_age_ms) return ba.min_age_ms > bb.min_age_ms;
        if (ba.block_bytes != bb.block_bytes) return ba.block_bytes > bb.block_bytes;
        return ba.block_id < bb.block_id;
    });

    uint64_t sel_live = 0;
    uint64_t sel_os = 0;
    constexpr size_t kFinishBlockGrace = 64;

    auto goal_met = [&]() -> bool {
        if (sel_live >= cap) return true;
        return sel_live >= want_live_bytes && sel_os >= want_os_bytes;
    };

    for (size_t bi : emptiable_blocks) {
        if (goal_met() || plan.tags.size() >= max_count) break;
        BlockGroup& bg = blocks[bi];
        if (bg.indices.size() > max_count + kFinishBlockGrace) {
            partial_blocks.push_back(bi);
            continue;
        }
        if (!plan.tags.empty() && plan.tags.size() + bg.indices.size() > max_count + kFinishBlockGrace) continue;
        std::sort(bg.indices.begin(), bg.indices.end(), [&](size_t a, size_t b) {
            if (candidates[a].age_ms != candidates[b].age_ms) return candidates[a].age_ms > candidates[b].age_ms;
            return candidates[a].tag < candidates[b].tag;
        });
        for (size_t idx : bg.indices) {
            plan.tags.push_back(candidates[idx].tag);
            sel_live += candidates[idx].est_save_bytes;
        }
        sel_os += bg.block_bytes;
        plan.os_bytes_reclaimed += bg.block_bytes;
        plan.blocks_emptied++;
    }

    if (goal_met() || plan.tags.size() >= max_count) return plan;

    // Phase 2: Remaining candidates (partial isolated blocks and non-isolated blocks).
    // When fragmentation drives OS pressure (want_os_bytes > want_live_bytes), prefer isolated blocks closest to emptying
    // so subsequent ticks can free them; otherwise use plain LRU by age.
    struct RemItem {
        size_t idx = 0;
        uint32_t idle_count = 0;
        uint32_t block_allocs = 0;
        bool isolated = false;
    };
    std::vector<RemItem> rem;
    for (size_t bi : partial_blocks) {
        const BlockGroup& bg = blocks[bi];
        for (size_t idx : bg.indices)
            rem.push_back({idx, static_cast<uint32_t>(bg.indices.size()), bg.block_allocs, true});
    }
    for (size_t idx : ungrouped) rem.push_back({idx, 0, 0, false});

    const bool prefer_nearly_empty = want_os_bytes > want_live_bytes;
    std::sort(rem.begin(), rem.end(), [&](const RemItem& a, const RemItem& b) {
        if (prefer_nearly_empty) {
            if (a.isolated != b.isolated) return a.isolated;
            if (a.isolated) {
                const uint64_t lhs = static_cast<uint64_t>(a.idle_count) * b.block_allocs;
                const uint64_t rhs = static_cast<uint64_t>(b.idle_count) * a.block_allocs;
                if (lhs != rhs) return lhs > rhs;
            }
        }
        const uint32_t aa = candidates[a.idx].age_ms;
        const uint32_t ba = candidates[b.idx].age_ms;
        if (aa != ba) return aa > ba;
        return candidates[a.idx].tag < candidates[b.idx].tag;
    });

    const uint64_t phase2_target = want_os_bytes > sel_os ? cap : std::min(cap, want_live_bytes);
    for (const RemItem& it : rem) {
        if (sel_live >= phase2_target || plan.tags.size() >= max_count) break;
        plan.tags.push_back(candidates[it.idx].tag);
        sel_live += candidates[it.idx].est_save_bytes;
    }
    return plan;
}

// True when the active Demotable VMA pool generation has enough stranded free space (>= 35% and >= 64 MiB across >= 4 blocks)
// to justify rotating to a new generation and evacuating its sparse blocks.
inline bool should_advance_demotable_gen(uint64_t active_blocks, uint64_t active_block_bytes, uint64_t active_alloc_bytes) {
    if (active_blocks < 4 || active_block_bytes <= active_alloc_bytes) return false;
    const uint64_t free_bytes = active_block_bytes - active_alloc_bytes;
    return free_bytes >= (64ull << 20) && free_bytes * 100 >= active_block_bytes * 35;
}

struct CompactCandidate {
    size_t tag = 0;
    uint64_t block_id = 0;
    uint64_t alloc_bytes = 0;
    uint64_t block_bytes = 0;
    uint32_t block_allocs = 0;
    uint32_t pool_gen = 0;
    bool dedicated = false;
};

struct CompactPlan {
    std::vector<size_t> tags;         // ordered block-by-block (sparsest blocks first)
    uint32_t blocks_planned = 0;
    uint64_t copy_bytes = 0;          // total live bytes to GPU-copy into active generation
    uint64_t reclaim_block_bytes = 0; // total VkDeviceMemory block bytes of evacuated draining blocks
};

// Selects sparse draining Demotable blocks to evacuate via GPU-side vkCmdCopyImage into the active generation.
// Normally picks blocks where 100% of live allocations are relocatable, fill < max_fill_percent (default 60%), and
// evacuating them strictly saves at least one full block of OS VRAM after accounting for destination block allocations.
// When consolidate_oldest is true (many older draining pools lingering), also allows evacuating a small oldest generation
// (<= 2 destination blocks of live textures, all relocatable) so that pool can be destroyed and its cached empty block freed.
inline CompactPlan select_residency_compactions(const std::vector<CompactCandidate>& candidates, uint32_t current_gen,
                                                uint64_t active_free_bytes, uint64_t dest_block_bytes,
                                                uint32_t max_fill_percent = 60, bool consolidate_oldest = false) {
    CompactPlan plan;
    if (candidates.empty() || current_gen == 0 || dest_block_bytes == 0) return plan;

    struct BlockGroup {
        uint64_t block_id = 0;
        uint64_t block_bytes = 0;
        uint32_t block_allocs = 0;
        uint32_t pool_gen = 0;
        uint64_t live_bytes = 0;
        std::vector<size_t> indices;
    };

    std::unordered_map<uint64_t, size_t> block_map;
    std::vector<BlockGroup> blocks;
    for (size_t i = 0; i < candidates.size(); ++i) {
        const CompactCandidate& c = candidates[i];
        if (c.dedicated || c.block_id == 0 || c.block_allocs == 0 || c.pool_gen == 0 || c.pool_gen == current_gen) continue;
        auto [it, inserted] = block_map.emplace(c.block_id, blocks.size());
        if (inserted) {
            BlockGroup bg;
            bg.block_id = c.block_id;
            bg.block_bytes = c.block_bytes;
            bg.block_allocs = c.block_allocs;
            bg.pool_gen = c.pool_gen;
            blocks.push_back(std::move(bg));
        }
        BlockGroup& bg = blocks[it->second];
        bg.indices.push_back(i);
        bg.live_bytes += c.alloc_bytes;
    }

    // Optionally pick the oldest small draining generation whose blocks are all relocatable so lingering dense-block pools get reaped.
    uint32_t drain_gen = 0;
    if (consolidate_oldest) {
        struct GenInfo {
            bool all_relocatable = true;
            uint64_t live_bytes = 0;
        };
        std::unordered_map<uint32_t, GenInfo> gens;
        for (const BlockGroup& bg : blocks) {
            GenInfo& gi = gens[bg.pool_gen];
            if (bg.indices.size() != bg.block_allocs || bg.block_bytes == 0) gi.all_relocatable = false;
            gi.live_bytes += bg.live_bytes;
        }
        const uint64_t max_consolidate_bytes = dest_block_bytes * 2;
        for (const auto& [gen, gi] : gens) {
            if (!gi.all_relocatable || gi.live_bytes == 0 || gi.live_bytes > max_consolidate_bytes) continue;
            if (drain_gen == 0 || gen < drain_gen) drain_gen = gen;
        }
    }

    std::vector<size_t> eligible;
    bool draining_oldest = false;
    for (size_t bi = 0; bi < blocks.size(); ++bi) {
        const BlockGroup& bg = blocks[bi];
        if (bg.indices.size() != bg.block_allocs || bg.block_bytes == 0) continue;
        const bool sparse = bg.live_bytes * 100 < bg.block_bytes * max_fill_percent;
        const bool oldest_match = drain_gen != 0 && bg.pool_gen == drain_gen;
        if (!sparse && !oldest_match) continue;
        if (oldest_match) draining_oldest = true;
        eligible.push_back(bi);
    }
    if (eligible.empty()) return plan;

    // Sparsest fill ratio first (maximum OS VRAM reclaimed per MB copied), then oldest generation, then block_id.
    std::sort(eligible.begin(), eligible.end(), [&](size_t a, size_t b) {
        const BlockGroup& ba = blocks[a];
        const BlockGroup& bb = blocks[b];
        const uint64_t lhs = ba.live_bytes * (bb.block_bytes >> 10);
        const uint64_t rhs = bb.live_bytes * (ba.block_bytes >> 10);
        if (lhs != rhs) return lhs < rhs;
        if (ba.pool_gen != bb.pool_gen) return ba.pool_gen < bb.pool_gen;
        return ba.block_id < bb.block_id;
    });

    uint64_t total_copy = 0, total_reclaim = 0;
    for (size_t bi : eligible) {
        total_copy += blocks[bi].live_bytes;
        total_reclaim += blocks[bi].block_bytes;
    }
    const uint64_t spill = total_copy > active_free_bytes ? total_copy - active_free_bytes : 0;
    const uint64_t new_dest_bytes = spill ? ((spill + dest_block_bytes - 1) / dest_block_bytes) * dest_block_bytes : 0;
    if (draining_oldest ? (total_reclaim < new_dest_bytes) : (total_reclaim <= new_dest_bytes)) return plan;

    for (size_t bi : eligible) {
        BlockGroup& bg = blocks[bi];
        std::sort(bg.indices.begin(), bg.indices.end(), [&](size_t a, size_t b) {
            return candidates[a].tag < candidates[b].tag;
        });
        for (size_t idx : bg.indices) plan.tags.push_back(candidates[idx].tag);
        plan.blocks_planned++;
        plan.copy_bytes += bg.live_bytes;
        plan.reclaim_block_bytes += bg.block_bytes;
    }
    return plan;
}

}  // namespace nxrt::nvn
