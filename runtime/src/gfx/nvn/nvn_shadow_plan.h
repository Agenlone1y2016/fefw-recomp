// SPDX-License-Identifier: GPL-3.0-or-later
// Pure planning helpers for compute shadow buffers (coalescing, dirty-page partial copies,
// range containment/alignment for draw read-forwarding, and LRU VRAM capping). Kept header-only
// and Vulkan-free so CPU unit tests cover every boundary and overlap edge case.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace nxrt::nvn::be::gpu {

struct ShadowKey {
    uint64_t addr = 0;
    uint64_t size = 0;
    bool operator==(const ShadowKey& o) const { return addr == o.addr && size == o.size; }
};

struct ShadowKeyHash {
    size_t operator()(const ShadowKey& k) const noexcept {
        uint64_t h = k.addr * 0x9e3779b97f4a7c15ull;
        h ^= (k.size + 0x9e3779b97f4a7c15ull) + (h << 6) + (h >> 2);
        return static_cast<size_t>(h);
    }
};

struct ShadowDirtySpan {
    uint64_t first_page = 0;   // pool page index (inclusive)
    uint64_t page_count = 0;   // number of pages in this dirty run
    uint64_t byte_offset = 0;  // offset from shadow `addr` (also dstOffset in sh.buf)
    uint64_t byte_size = 0;    // exact clamped byte count within [addr, addr + size)
};

// Plans minimal contiguous copy spans for the dirty pages covering [addr, addr + size).
// `is_valid(page)` returns true if pool page `page` is already valid in the shadow buffer.
// Returned spans are clamped to [addr, addr + size) so non-page-aligned bindings never read
// or overwrite bytes outside the shadow buffer.
template <class ValidFn>
inline void plan_shadow_dirty_spans(uint64_t addr, uint64_t size, uint64_t pool_base, uint64_t page_bytes,
                                    ValidFn&& is_valid, std::vector<ShadowDirtySpan>& out) {
    out.clear();
    if (!size || !page_bytes || addr < pool_base) return;
    const uint64_t off = addr - pool_base;
    const uint64_t first = off / page_bytes;
    const uint64_t last = (off + size - 1) / page_bytes;
    const uint64_t end_addr = addr + size;
    for (uint64_t p = first; p <= last;) {
        if (is_valid(p)) {
            ++p;
            continue;
        }
        uint64_t q = p + 1;
        while (q <= last && !is_valid(q)) ++q;
        const uint64_t run_lo = std::max<uint64_t>(addr, pool_base + p * page_bytes);
        const uint64_t run_hi = std::min<uint64_t>(end_addr, pool_base + q * page_bytes);
        if (run_hi > run_lo) {
            out.push_back(ShadowDirtySpan{p, q - p, run_lo - addr, run_hi - run_lo});
        }
        p = q;
    }
}

// Computes the half-open page range [first_whole, end_whole) of pool pages that lie WHOLLY inside
// [poff, poff + size). Partial boundary pages are excluded so re-arming after an eager copy-back
// cannot mask a CPU write to unrelated bytes sharing a boundary page.
inline bool shadow_whole_pages(uint64_t poff, uint64_t size, uint64_t page_bytes,
                               uint64_t* first_whole, uint64_t* end_whole) {
    if (!size || !page_bytes) {
        *first_whole = 0;
        *end_whole = 0;
        return false;
    }
    const uint64_t f = (poff + page_bytes - 1) / page_bytes;
    const uint64_t e = (poff + size) / page_bytes;
    *first_whole = f;
    *end_whole = e;
    return f < e;
}

// True when [req_addr, req_addr + req_size) can be served directly from a held shadow buffer
// covering [sh_addr, sh_addr + sh_size) while satisfying `align` on the relative buffer offset.
// When `require_exact` is true (writable draw SSBO), only an exact range match is accepted.
inline bool shadow_range_servable(uint64_t sh_addr, uint64_t sh_size, uint64_t req_addr, uint64_t req_size,
                                  uint64_t align = 1, bool require_exact = false) {
    if (!sh_size || !req_size) return false;
    if (require_exact) {
        return req_addr == sh_addr && req_size == sh_size;
    }
    if (req_addr < sh_addr) return false;
    const uint64_t rel = req_addr - sh_addr;
    if (rel > sh_size || req_size > sh_size - rel) return false;
    if (align > 1) {
        if ((align & (align - 1)) == 0) {
            if ((rel & (align - 1)) != 0) return false;
        } else if ((rel % align) != 0) {
            return false;
        }
    }
    return true;
}

// Exact byte-granular overlap between [a_addr, a_addr + a_size) and [b_addr, b_addr + b_size).
inline bool shadow_bytes_overlap(uint64_t a_addr, uint64_t a_size, uint64_t b_addr, uint64_t b_size) {
    if (!a_size || !b_size) return false;
    const uint64_t a1 = a_size >= UINT64_MAX - a_addr ? UINT64_MAX : a_addr + a_size;
    const uint64_t b1 = b_size >= UINT64_MAX - b_addr ? UINT64_MAX : b_addr + b_size;
    return a_addr < b1 && b_addr < a1;
}

// Page-granular overlap between [a_addr, a_addr + a_size) and [b_addr, b_addr + b_size).
inline bool shadow_pages_overlap(uint64_t a_addr, uint64_t a_size, uint64_t b_addr, uint64_t b_size,
                                 uint64_t page_bytes = 4096) {
    if (!a_size || !b_size || !page_bytes) return false;
    const uint64_t mask = page_bytes - 1;
    const uint64_t a0 = a_addr & ~mask;
    const uint64_t a1 = a_size >= UINT64_MAX - a_addr ? UINT64_MAX : ((a_addr + a_size + mask) & ~mask);
    const uint64_t b0 = b_addr & ~mask;
    const uint64_t b1 = b_size >= UINT64_MAX - b_addr ? UINT64_MAX : ((b_addr + b_size + mask) & ~mask);
    return a0 < b1 && b0 < a1;
}

struct ShadowEvictItem {
    ShadowKey key;
    uint64_t size = 0;
    uint64_t last_serial = 0;
    bool pinned = false;
};

// True when a compute binding of `size` bytes is allowed to copy-fill missing mirror pages
// (mirror_fill) or allocate a fallback g_shadows buffer. Non-atomic bindings smaller than
// `min_bytes` (default 4096) only bind the mirror when its pages are already valid (zero-copy)
// and otherwise stay on direct host reads, avoiding 4 KiB page-copy + VirtualProtect bursts
// whenever hot_until expires.
inline bool shadow_allow_copy_fill(uint64_t size, uint64_t min_bytes, bool atomic) {
    return atomic || size >= min_bytes;
}

// Selects oldest-used unpinned shadows to evict so `live_bytes - freed + need_bytes <= cap_bytes`.
// Returns true if enough room can be freed (or was already available), false if even evicting
// every unpinned shadow cannot fit `need_bytes` within `cap_bytes`.
inline bool plan_shadow_evictions(uint64_t live_bytes, uint64_t cap_bytes, uint64_t need_bytes,
                                  const std::vector<ShadowEvictItem>& items, std::vector<ShadowKey>& out_evict) {
    out_evict.clear();
    if (!cap_bytes) return true;  // 0 = uncapped
    if (need_bytes > cap_bytes) return false;
    if (live_bytes <= cap_bytes - need_bytes) return true;
    const uint64_t need_free = live_bytes - (cap_bytes - need_bytes);
    std::vector<const ShadowEvictItem*> cands;
    cands.reserve(items.size());
    for (const ShadowEvictItem& it : items)
        if (!it.pinned && it.size > 0) cands.push_back(&it);
    std::sort(cands.begin(), cands.end(), [](const ShadowEvictItem* a, const ShadowEvictItem* b) {
        if (a->last_serial != b->last_serial) return a->last_serial < b->last_serial;
        if (a->size != b->size) return a->size > b->size;
        return a->key.addr < b->key.addr;
    });
    uint64_t freed = 0;
    for (const ShadowEvictItem* c : cands) {
        out_evict.push_back(c->key);
        freed += c->size;
        if (freed >= need_free) return true;
    }
    return false;
}

struct PoolAddrRange {
    uint64_t base = 0;
    uint64_t size = 0;
};

// Computes the maximal sub-ranges of [base, base + size) not covered by any range in `live`.
// Used by pool_gpu_destroy() so deferred retirement of an old PoolGpu after a new pool has already
// reused part or all of its guest address range never unregisters the newer pool's live compute
// outputs or evicts its shadow buffers.
inline void subtract_live_pool_ranges(uint64_t base, uint64_t size,
                                      const std::vector<PoolAddrRange>& live,
                                      std::vector<PoolAddrRange>& out) {
    out.clear();
    if (!size) return;
    const uint64_t end = size >= UINT64_MAX - base ? UINT64_MAX : base + size;
    std::vector<std::pair<uint64_t, uint64_t>> clipped;
    clipped.reserve(live.size());
    for (const PoolAddrRange& r : live) {
        if (!r.size) continue;
        const uint64_t r_end = r.size >= UINT64_MAX - r.base ? UINT64_MAX : r.base + r.size;
        const uint64_t lo = std::max(base, r.base);
        const uint64_t hi = std::min(end, r_end);
        if (lo < hi) clipped.emplace_back(lo, hi);
    }
    if (clipped.empty()) {
        out.push_back(PoolAddrRange{base, end - base});
        return;
    }
    std::sort(clipped.begin(), clipped.end());
    uint64_t cur = base;
    for (const auto& iv : clipped) {
        if (iv.first > cur) out.push_back(PoolAddrRange{cur, iv.first - cur});
        if (iv.second > cur) cur = iv.second;
        if (cur >= end) break;
    }
    if (cur < end) out.push_back(PoolAddrRange{cur, end - cur});
}

}  // namespace nxrt::nvn::be::gpu
