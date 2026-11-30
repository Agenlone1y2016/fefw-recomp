// SPDX-License-Identifier: GPL-3.0-or-later
// Pure vendor / iGPU policy helpers for the NVN Vulkan back end, kept header-only so unit tests can exercise them without a GPU.
#pragma once

#include <cstdint>

#include <vulkan/vulkan.h>

namespace nxrt::nvn {

constexpr uint32_t kVendorNvidia = 0x10de;
constexpr uint32_t kVendorAmd = 0x1002;
constexpr uint32_t kVendorIntel = 0x8086;

// [nvn] lean_barriers = auto: enabled for NVIDIA and AMD GPUs while pass_barriers is tracked.
// Intel (0x8086) stays off in auto until verified on real Intel hardware (can be opted into via [nvn] lean_barriers = true).
inline bool lean_barriers_vendor_supported(uint32_t vendor_id) {
    return vendor_id == kVendorNvidia || vendor_id == kVendorAmd;
}

inline const char* lean_barriers_vendor_name(uint32_t vendor_id) {
    switch (vendor_id) {
        case kVendorNvidia: return "NVIDIA GPU";
        case kVendorAmd: return "AMD GPU";
        case kVendorIntel: return "Intel GPU, untested";
        default: return "untested GPU vendor";
    }
}

// Selects the best memory type index from `type_bits` (intersection of vkGetMemoryHostPointerPropertiesEXT and buffer requirements)
// for a VK_EXT_external_memory_host import. Imported guest pools are normal CPU write-back RAM written directly by the CPU without
// vkFlushMappedMemoryRanges, so we require HOST_COHERENT when offered, prefer HOST_CACHED (matches CPU WB cacheability and avoids
// write-combined / uncached paths on unified-memory iGPUs like Intel Iris Xe), avoid AMD's uncached device-coherent types, and prefer
// DEVICE_LOCAL within the same tier. Returns UINT32_MAX only when no valid bit is set.
inline uint32_t pick_host_import_memory_type(const VkPhysicalDeviceMemoryProperties& mp, uint32_t type_bits) {
    uint32_t best = UINT32_MAX;
    int best_score = -1;
    const uint32_t count = mp.memoryTypeCount < VK_MAX_MEMORY_TYPES ? mp.memoryTypeCount : VK_MAX_MEMORY_TYPES;
    for (uint32_t i = 0; i < count; ++i) {
        if (!(type_bits & (1u << i))) continue;
        const VkMemoryPropertyFlags f = mp.memoryTypes[i].propertyFlags;
        const bool visible = (f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;
        const bool coherent = (f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
        const bool cached = (f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) != 0;
        const bool dev_local = (f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0;
        const bool prot = (f & VK_MEMORY_PROPERTY_PROTECTED_BIT) != 0;
        const bool uncached_amd = (f & (VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD | VK_MEMORY_PROPERTY_DEVICE_UNCACHED_BIT_AMD)) != 0;

        int score = 0;
        if (!prot) {
            if (visible && coherent && cached) score = 40;
            else if (visible && coherent) score = 30;
            else if (coherent) score = 20;
            else score = 10;
            if (!uncached_amd) score += 4;
            if (dev_local) score += 2;
        }
        if (score > best_score) {
            best_score = score;
            best = i;
        }
    }
    if (best != UINT32_MAX) return best;
    if (!type_bits) return UINT32_MAX;
    uint32_t ty = 0;
    while (ty < 32 && !(type_bits & (1u << ty))) ++ty;
    return ty < 32 ? ty : UINT32_MAX;
}

// Whether a newly created mipmapped 2D texture should leave out its top mip level ([gfx] texture_detail / pressure_detail).
// Transcoded ASTC->BC7 textures grow 2.7-4x over native ASTC, so texture_detail = auto (half) drops their top mip as before.
// Native compressed textures (e.g. ASTC on Intel Iris Xe with astc_ldr = true, or BC textures) stay full resolution under auto while
// memory is healthy, and drop their top mip when the user explicitly selects texture_detail = half or when pressure_detail fires (>90% budget).
inline bool should_drop_top_mip(bool transcoded, bool compressed, bool auto_half, bool explicit_half, bool pressure) {
    if (transcoded) return auto_half || explicit_half || pressure;
    if (compressed) return explicit_half || pressure;
    return false;
}

// [nvn] gpl_cold = auto: speculative background compilation of never-bound shader parts runs only when there are spare CPU threads
// and no integrated GPU sharing the package power envelope and memory bandwidth.
inline bool gpl_cold_auto_enabled(unsigned hw_threads, bool integrated_gpu) {
    return hw_threads > 8 && !integrated_gpu;
}

struct TextureReadbackRange {
    bool run = false;
    uint32_t first_level = 0;
    uint32_t end_level = 0;
};

// Selects which NVN mip levels download_texture() should copy back from a GPU image into CPU storage.
// When the GPU has not written to the image since the CPU filled it, CPU storage already holds full-resolution data.
// When top mips were omitted (drop > 0, e.g. texture_detail = half, pressure_detail, or residency demotion), only the
// present levels [drop, drop + min(img_levels, layout_levels - drop)) are read back so VkBufferImageCopy stays in bounds
// and omitted top levels in CPU storage remain intact.
inline TextureReadbackRange texture_readback_range(bool gpu_written, uint32_t layout_levels, uint32_t img_levels, uint32_t drop) {
    if (!gpu_written || !layout_levels || !img_levels || drop >= layout_levels) return {};
    const uint32_t rem = layout_levels - drop;
    const uint32_t count = img_levels < rem ? img_levels : rem;
    return {true, drop, drop + count};
}

}  // namespace nxrt::nvn
