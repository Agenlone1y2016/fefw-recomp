// SPDX-License-Identifier: GPL-3.0-or-later
// S38: the cap of the device-local pool copies (src/gfx/nvn/nvn_mirror_cap.h).
#include <cstdint>

#include "nvn_mirror_cap.h"
#include "test_framework.h"

NXTEST_GROUP(gfx_nvn_mirror_cap)

using nxrt::nvn::mirror_cap;
using nxrt::nvn::mirror_pressure;

namespace {
constexpr uint64_t MiB = 1ull << 20;
constexpr uint64_t GiB = 1ull << 30;
}  // namespace

NXTEST(large_card_caps_at_2048_mib) {
    CHECK_EQ(mirror_cap(10 * GiB, -1).bytes, 2048 * MiB);
    CHECK_EQ(mirror_cap(24 * GiB, -1).bytes, 2048 * MiB);
    CHECK_EQ(mirror_cap(8 * GiB, -1).bytes, 2048 * MiB);      // exactly a quarter
}

NXTEST(mid_card_gets_a_quarter) {
    CHECK_EQ(mirror_cap(6 * GiB, -1).bytes, 1536 * MiB);
    CHECK_EQ(mirror_cap(4608 * MiB + 1, -1).bytes, (4608 * MiB + 1) / 4);
}

NXTEST(small_or_unknown_card_gets_no_copies) {
    CHECK_EQ(mirror_cap(4608 * MiB, -1).bytes, 0ull);         // <= 4.5 GiB (4 GB cards): no copies by default
    CHECK_EQ(mirror_cap(4 * GiB, -1).bytes, 0ull);            // 4 GiB card reporting exact 4096 MiB
    CHECK_EQ(mirror_cap(3962 * MiB, -1).bytes, 0ull);         // 4 GiB card reporting 3.87 GiB
    CHECK_EQ(mirror_cap(2 * GiB, -1).bytes, 0ull);
    CHECK_EQ(mirror_cap(0, -1).bytes, 0ull);
}

NXTEST(explicit_value_wins) {
    CHECK_EQ(mirror_cap(2 * GiB, 512).bytes, 512 * MiB);      // even under 4 GiB
    CHECK_EQ(mirror_cap(24 * GiB, 4096).bytes, 4096 * MiB);   // even over 2048
    CHECK_EQ(mirror_cap(24 * GiB, 0).bytes, 0ull);            // 0 turns the copies off
    CHECK_EQ(mirror_cap(16 * GiB, -1, true).bytes, 0ull);     // integrated GPU: none by default
    CHECK_EQ(mirror_cap(16 * GiB, 1024, true).bytes, 1024 * MiB);   // but an explicit value still wins
}

NXTEST(pressure_ignores_vma_fragmentation_below_os_hard) {
    // Issue #283: VMA fragmentation pins os_pct at 86-89% while live_pct is 62%.
    const auto p = mirror_pressure(62, 86, 85);
    CHECK(!p.proactive);
    CHECK(!p.refuse);
    CHECK(!p.hard_stop);
    CHECK(!p.fast_idle);
    CHECK_EQ(p.pct, 62);

    const auto p91 = mirror_pressure(62, 91, 85);
    CHECK(!p91.proactive);
    CHECK(!p91.refuse);
}

NXTEST(pressure_triggers_on_live_or_high_os_usage) {
    // Live usage reaching press - 5 triggers proactive eviction without refusing new chunks yet.
    const auto pro = mirror_pressure(80, 87, 85);
    CHECK(pro.proactive);
    CHECK(!pro.refuse);
    CHECK(!pro.hard_stop);
    CHECK(!pro.fast_idle);

    // Live usage reaching press triggers recycling/refusal.
    const auto ref = mirror_pressure(85, 88, 85);
    CHECK(ref.proactive);
    CHECK(ref.refuse);
    CHECK(!ref.hard_stop);

    // OS usage at 92%+ triggers pressure even if live_pct is low (WDDM paging protection).
    const auto os92 = mirror_pressure(62, 92, 85);
    CHECK(os92.proactive);
    CHECK(os92.refuse);
    CHECK(!os92.hard_stop);
    CHECK(os92.fast_idle);
    CHECK_EQ(os92.pct, 92);

    // OS usage at 96%+ hard-stops allocations.
    const auto os96 = mirror_pressure(62, 96, 85);
    CHECK(os96.hard_stop);
    CHECK(os96.refuse);

    // Unknown live_pct falls back to os_pct; pressure_percent = 0 disables all pressure.
    CHECK(mirror_pressure(-1, 86, 85).refuse);
    CHECK(!mirror_pressure(-1, -1, 85).refuse);
    CHECK(!mirror_pressure(99, 99, 0).refuse);
    CHECK(!mirror_pressure(99, 99, 0).hard_stop);
}
