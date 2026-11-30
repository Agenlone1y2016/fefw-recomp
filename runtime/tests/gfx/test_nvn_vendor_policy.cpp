// SPDX-License-Identifier: GPL-3.0-or-later
// Unit tests for vendor / iGPU policy helpers (src/gfx/nvn/nvn_vendor_policy.h).
#include <cstdint>
#include <cstring>
#include <vector>

#include "nvn_vendor_policy.h"
#include "tegra_tiling.h"
#include "test_framework.h"

NXTEST_GROUP(gfx_nvn_vendor_policy)

using nxrt::nvn::gpl_cold_auto_enabled;
using nxrt::nvn::kVendorAmd;
using nxrt::nvn::kVendorIntel;
using nxrt::nvn::kVendorNvidia;
using nxrt::nvn::lean_barriers_vendor_name;
using nxrt::nvn::lean_barriers_vendor_supported;
using nxrt::nvn::pick_host_import_memory_type;
using nxrt::nvn::should_drop_top_mip;
using nxrt::nvn::texture_readback_range;

namespace {

VkPhysicalDeviceMemoryProperties make_mp(std::initializer_list<VkMemoryPropertyFlags> flags) {
    VkPhysicalDeviceMemoryProperties mp{};
    mp.memoryHeapCount = 1;
    mp.memoryHeaps[0].size = 8ull << 30;
    mp.memoryHeaps[0].flags = VK_MEMORY_HEAP_DEVICE_LOCAL_BIT;
    uint32_t i = 0;
    for (VkMemoryPropertyFlags f : flags) {
        mp.memoryTypes[i].heapIndex = 0;
        mp.memoryTypes[i].propertyFlags = f;
        ++i;
    }
    mp.memoryTypeCount = i;
    return mp;
}

}  // namespace

NXTEST(lean_barriers_supports_nvidia_and_amd_only_until_intel_tested) {
    CHECK(lean_barriers_vendor_supported(kVendorNvidia));
    CHECK(lean_barriers_vendor_supported(kVendorAmd));
    CHECK(!lean_barriers_vendor_supported(kVendorIntel));   // opted in via [nvn] lean_barriers = true until verified on Intel hardware
    CHECK(!lean_barriers_vendor_supported(0x13b5));         // ARM Mali / untested
    CHECK(!lean_barriers_vendor_supported(0));

    CHECK(std::strcmp(lean_barriers_vendor_name(kVendorNvidia), "NVIDIA GPU") == 0);
    CHECK(std::strcmp(lean_barriers_vendor_name(kVendorAmd), "AMD GPU") == 0);
    CHECK(std::strcmp(lean_barriers_vendor_name(kVendorIntel), "Intel GPU, untested") == 0);
    CHECK(std::strcmp(lean_barriers_vendor_name(0x13b5), "untested GPU vendor") == 0);
}

NXTEST(host_import_prefers_cached_coherent_on_intel_iris_xe) {
    // Intel Iris Xe reports 0:0x1 (DEVICE_LOCAL), 1:0x7 (DEVICE_LOCAL|HOST_VISIBLE|HOST_COHERENT),
    // 2:0xf (DEVICE_LOCAL|HOST_VISIBLE|HOST_COHERENT|HOST_CACHED).
    const auto mp = make_mp({
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
            VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
    });
    // Both 1 and 2 allowed -> must pick 2 (cached), not lowest bit 1 (write-combined).
    CHECK_EQ(pick_host_import_memory_type(mp, (1u << 1) | (1u << 2)), 2u);
    // All bits set -> still picks 2.
    CHECK_EQ(pick_host_import_memory_type(mp, 0x7u), 2u);
    // Only uncached coherent bit offered -> falls back to 1.
    CHECK_EQ(pick_host_import_memory_type(mp, (1u << 1)), 1u);
}

NXTEST(host_import_avoids_amd_uncached_coherent_types) {
    constexpr VkMemoryPropertyFlags kAmdUncached =
        VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD | VK_MEMORY_PROPERTY_DEVICE_UNCACHED_BIT_AMD;
    // Representative AMD Windows iGPU table: 0:0x1, 1:0x6 (WC), 2:0xe (WB cached), 3:0xc6 (AMD uncached), 4:0xce (AMD uncached+cached)
    const auto mp = make_mp({
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | kAmdUncached,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT | kAmdUncached,
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
            VK_MEMORY_PROPERTY_HOST_CACHED_BIT | kAmdUncached,
    });
    // Even though type 5 has DEVICE_LOCAL, it has AMD uncached/coherent flags, so standard cached coherent type 2 wins.
    CHECK_EQ(pick_host_import_memory_type(mp, 0x3fu), 2u);
    // If only AMD uncached types are offered, still picks the cached+device-local one over WC.
    CHECK_EQ(pick_host_import_memory_type(mp, (1u << 3) | (1u << 4) | (1u << 5)), 5u);
}

NXTEST(host_import_device_local_tiebreak_and_fallbacks) {
    const auto mp = make_mp({
        VK_MEMORY_PROPERTY_PROTECTED_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
            VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
            VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT,   // non-coherent
    });
    // Protected type 0 is skipped; DEVICE_LOCAL cached coherent type 2 beats non-device-local type 1.
    CHECK_EQ(pick_host_import_memory_type(mp, 0x0fu), 2u);
    // Without type 2, coherent cached type 1 beats non-coherent type 3 and protected type 0.
    CHECK_EQ(pick_host_import_memory_type(mp, (1u << 0) | (1u << 1) | (1u << 3)), 1u);
    // Non-coherent type 3 beats protected type 0.
    CHECK_EQ(pick_host_import_memory_type(mp, (1u << 0) | (1u << 3)), 3u);
    // Empty mask returns UINT32_MAX.
    CHECK_EQ(pick_host_import_memory_type(mp, 0u), UINT32_MAX);
}

NXTEST(top_mip_drop_policy) {
    // Transcoded ASTC->BC7 drops on auto_half, explicit_half, or pressure.
    CHECK(!should_drop_top_mip(true, true, false, false, false));
    CHECK(should_drop_top_mip(true, true, true, false, false));
    CHECK(should_drop_top_mip(true, true, false, true, false));
    CHECK(should_drop_top_mip(true, true, false, false, true));

    // Native compressed (e.g. ASTC on Intel Iris Xe): full under auto_half while healthy, drops on explicit_half or pressure.
    CHECK(!should_drop_top_mip(false, true, false, false, false));
    CHECK(!should_drop_top_mip(false, true, true, false, false));
    CHECK(should_drop_top_mip(false, true, false, true, false));
    CHECK(should_drop_top_mip(false, true, false, false, true));

    // Uncompressed textures never drop their top mip.
    CHECK(!should_drop_top_mip(false, false, true, true, true));
}

NXTEST(gpl_cold_auto_disabled_on_igpus) {
    // Discrete GPUs: off <= 8 threads, on > 8 threads.
    CHECK(!gpl_cold_auto_enabled(4, false));
    CHECK(!gpl_cold_auto_enabled(8, false));
    CHECK(gpl_cold_auto_enabled(12, false));
    CHECK(gpl_cold_auto_enabled(16, false));

    // Integrated GPUs: always off in auto regardless of thread count (hybrid laptop CPUs).
    CHECK(!gpl_cold_auto_enabled(4, true));
    CHECK(!gpl_cold_auto_enabled(8, true));
    CHECK(!gpl_cold_auto_enabled(12, true));
    CHECK(!gpl_cold_auto_enabled(16, true));
    CHECK(!gpl_cold_auto_enabled(24, true));
}

NXTEST(texture_readback_range_skips_unwritten_and_clamps_dropped_mips) {
    // CPU-uploaded texture never written by GPU: skip readback so CPU storage stays untouched.
    CHECK(!texture_readback_range(false, 10, 10, 0).run);
    CHECK(!texture_readback_range(false, 10, 9, 1).run);

    // Full-resolution GPU-written texture: read back all levels [0, 10).
    const auto full = texture_readback_range(true, 10, 10, 0);
    CHECK(full.run);
    CHECK_EQ(full.first_level, 0u);
    CHECK_EQ(full.end_level, 10u);

    // Reduced texture (top mip dropped via texture_detail = half / pressure_detail): read back [1, 10).
    const auto half = texture_readback_range(true, 10, 9, 1);
    CHECK(half.run);
    CHECK_EQ(half.first_level, 1u);
    CHECK_EQ(half.end_level, 10u);

    // Residency-demoted texture (3 mips dropped): read back [3, 10).
    const auto demoted = texture_readback_range(true, 10, 7, 3);
    CHECK(demoted.run);
    CHECK_EQ(demoted.first_level, 3u);
    CHECK_EQ(demoted.end_level, 10u);

    // Defensive edge cases: drop past layout, zero levels, img_levels exceeding remaining layout levels (no overflow).
    CHECK(!texture_readback_range(true, 10, 1, 10).run);
    CHECK(!texture_readback_range(true, 10, 0, 1).run);
    CHECK(!texture_readback_range(true, 0, 1, 0).run);
    const auto clamped = texture_readback_range(true, 10, UINT32_MAX, 2);
    CHECK(clamped.run);
    CHECK_EQ(clamped.first_level, 2u);
    CHECK_EQ(clamped.end_level, 10u);
}

NXTEST(partial_readback_tiling_preserves_dropped_top_mip) {
    // 512x512, 2-layer, 10-level ASTC 8x8 block-linear texture (16 bytes/block).
    tegra::TextureDesc d{};
    d.width = 512;
    d.height = 512;
    d.depth = 1;
    d.levels = 10;
    d.layers = 2;
    d.block_w = 8;
    d.block_h = 8;
    d.bytes_per_block = 16;
    d.gob_blocks_y = 4;
    d.gob_blocks_z = 1;
    d.linear_stride_align = 1;
    const tegra::Layout lay = tegra::compute_layout(d);
    REQUIRE(lay.valid);
    REQUIRE(lay.levels.size() == 10u);

    std::vector<uint8_t> orig_lin(static_cast<size_t>(lay.linear_size));
    for (size_t i = 0; i < orig_lin.size(); ++i) orig_lin[i] = static_cast<uint8_t>((i * 37u + 11u) & 0xffu);
    std::vector<uint8_t> tiled(static_cast<size_t>(lay.tiled_size), 0);
    REQUIRE(tegra::tile(d, lay, orig_lin.data(), tiled.data()));

    // Simulate a reduced image (drop = 1, 9 present levels) read back with updated bytes for levels 1..9.
    const auto range = texture_readback_range(true, d.levels, d.levels - 1, 1);
    REQUIRE(range.run);
    const uint64_t base_off = lay.levels[range.first_level].linear_offset;
    const uint64_t rb_size = lay.linear_size - base_off;
    std::vector<uint8_t> rb_lin(static_cast<size_t>(rb_size));
    for (size_t i = 0; i < rb_lin.size(); ++i) rb_lin[i] = static_cast<uint8_t>((i * 13u + 0xa5u) & 0xffu);

    for (uint32_t l = range.first_level; l < range.end_level; ++l) {
        const tegra::LevelLayout& lv = lay.levels[l];
        for (uint32_t layer = 0; layer < d.layers; ++layer) {
            uint8_t* dst_tile = tiled.data() + layer * lay.tiled_layer_stride + lv.tiled_offset;
            std::memset(dst_tile, 0, static_cast<size_t>(lv.tiled_size));
            tegra::tile_level(d, lv, rb_lin.data() + (lv.linear_offset - base_off) + layer * lv.linear_slice_size, dst_tile);
        }
    }

    // Untile full storage and verify level 0 is preserved bit-for-bit while levels 1..9 match rb_lin.
    std::vector<uint8_t> after_lin(static_cast<size_t>(lay.linear_size), 0);
    REQUIRE(tegra::untile(d, lay, tiled.data(), after_lin.data()));
    CHECK(std::memcmp(after_lin.data(), orig_lin.data(), static_cast<size_t>(base_off)) == 0);
    CHECK(std::memcmp(after_lin.data() + base_off, rb_lin.data(), static_cast<size_t>(rb_size)) == 0);
}
