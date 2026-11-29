// SPDX-License-Identifier: GPL-3.0-or-later
// S38: how much video memory the device-local pool copies ([nvn] pool_mirror) may take. Pure, so the tests can call it.
#pragma once

#include <algorithm>
#include <cstdint>

namespace nxrt::nvn {

struct MirrorCap {
    uint64_t bytes = 0;     // most bytes the copies may take in all (0: no copies)
    const char* why = "";   // for the log line
};

constexpr uint64_t kMirrorCapMax = 2048ull << 20;      // the default cap on a large card
constexpr uint64_t kMirrorMinVram = 4608ull << 20;     // <= 4.5 GiB (4 GB cards): no copies by default (matches vma_preferred_block_size)

// vram_bytes: the largest device-local heap (0 when unknown). explicit_mb >= 0: [nvn] pool_mirror_mb was set in the ini or the
// environment, and that value wins; -1: not set, the cap follows the card: min(2048 MiB, a quarter of the heap), none on 4 GiB
// cards (<= 4.5 GiB) where Windows' OS budget is only ~2.7-3.3 GiB.
// shared_memory: an integrated GPU or APU, whose "video memory" is system RAM; the copies would only cost RAM there, so none by default.
inline MirrorCap mirror_cap(uint64_t vram_bytes, int64_t explicit_mb, bool shared_memory = false) {
    if (explicit_mb >= 0) return {static_cast<uint64_t>(explicit_mb) << 20, "[nvn] pool_mirror_mb"};
    if (shared_memory) return {0, "integrated GPU (shares system memory)"};
    if (vram_bytes <= kMirrorMinVram) return {0, "4 GiB or less of video memory"};
    return {std::min(kMirrorCapMax, vram_bytes / 4), vram_bytes / 4 < kMirrorCapMax ? "a quarter of the video memory" : "2048 MiB"};
}

struct MirrorPressure {
    bool proactive = false;   // proactively evict idle chunks in mirror_begin_submit
    bool refuse = false;      // require evict credit (or hard_stop) before allocating a new chunk
    bool hard_stop = false;   // emergency OOM (>= 96%): do not allocate even with evict credit
    bool fast_idle = false;   // use shorter (10 s) idle threshold for proactive eviction
    int pct = 0;              // effective pressure percent (for target size & logging)
};

// All in percent; -1: not known. live_pct: video memory in use without free room inside VMA blocks; os_pct: raw OS usage
// (VK_EXT_memory_budget) including free space inside VMA blocks; pressure_percent: [nvn] pool_mirror_pressure_percent (0 = off).
// Fragmented VMA blocks can pin os_pct at 85-91% while live_pct is much lower (#283); only trigger pressure when live_pct reaches
// pressure_percent or os_pct nears WDDM paging (>= max(pressure_percent + 7, 92)%).
inline MirrorPressure mirror_pressure(int live_pct, int os_pct, int pressure_percent) {
    MirrorPressure p;
    if (pressure_percent <= 0) return p;
    const int os_hard = std::min(96, std::max(pressure_percent + 7, 92));
    int eff = live_pct;
    if (eff < 0) {
        eff = os_pct;
    } else if (os_pct >= os_hard) {
        eff = std::max(eff, os_pct);
    }
    if (eff < 0) return p;
    p.pct = eff;
    p.hard_stop = os_pct >= 96 || eff >= 96;
    p.refuse = eff >= pressure_percent;
    p.proactive = eff >= std::max(pressure_percent - 5, 1);
    p.fast_idle = eff >= 90;
    return p;
}

}  // namespace nxrt::nvn
