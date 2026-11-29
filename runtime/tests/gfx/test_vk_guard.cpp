// SPDX-License-Identifier: GPL-3.0-or-later
// Memory guard discount of the Vulkan layer: which heap's usage is subtracted from the process commit (vk_gauges.h). No GPU needed.
#include <cstring>

#include "extras/ffx_device_proc.h"
#include "nxrt/gfx.h"
#include "test_framework.h"
#include "vk_gauges.h"
NXTEST_GROUP(gfx_guard)

namespace {

constexpr VkDeviceSize kGiB = 1ull << 30;

void heap(VkPhysicalDeviceMemoryProperties& mp, uint32_t i, VkDeviceSize size, bool device_local) {
    mp.memoryHeaps[i].size = size;
    mp.memoryHeaps[i].flags = device_local ? VK_MEMORY_HEAP_DEVICE_LOCAL_BIT : 0;
    if (i + 1 > mp.memoryHeapCount) mp.memoryHeapCount = i + 1;
}
void mtype(VkPhysicalDeviceMemoryProperties& mp, uint32_t i, uint32_t heap_index, VkMemoryPropertyFlags f) {
    mp.memoryTypes[i].heapIndex = heap_index;
    mp.memoryTypes[i].propertyFlags = f;
    if (i + 1 > mp.memoryTypeCount) mp.memoryTypeCount = i + 1;
}

}  // namespace

NXTEST(guard_discrete_gpu_discounts_the_largest_device_local_heap) {
    VkPhysicalDeviceMemoryProperties mp{};
    heap(mp, 0, 16 * kGiB, false);   // system RAM
    heap(mp, 1, 8 * kGiB, true);     // VRAM
    heap(mp, 2, 256ull << 20, true); // the host-visible VRAM window (small)
    mtype(mp, 0, 0, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    mtype(mp, 1, 1, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    mtype(mp, 2, 2, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    CHECK_EQ(nxrt::gfx::vk_guard_discount_heap(mp, VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU), 1);
}

NXTEST(guard_integrated_gpu_discounts_nothing) {
    // the one device-local heap is system RAM: every type on it is host-visible
    VkPhysicalDeviceMemoryProperties mp{};
    heap(mp, 0, 16 * kGiB, true);
    mtype(mp, 0, 0, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    CHECK_EQ(nxrt::gfx::vk_guard_discount_heap(mp, VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU), -1);
    CHECK_EQ(nxrt::gfx::vk_guard_discount_heap(mp, VK_PHYSICAL_DEVICE_TYPE_CPU), -1);
}

NXTEST(guard_non_discrete_gpu_with_a_private_device_local_heap) {
    VkPhysicalDeviceMemoryProperties mp{};
    heap(mp, 0, 16 * kGiB, true);
    heap(mp, 1, 2 * kGiB, true);
    mtype(mp, 0, 0, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    mtype(mp, 1, 1, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    CHECK_EQ(nxrt::gfx::vk_guard_discount_heap(mp, VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU), 1);
}

NXTEST(guard_no_device_local_heap) {
    VkPhysicalDeviceMemoryProperties mp{};
    heap(mp, 0, 16 * kGiB, false);
    CHECK_EQ(nxrt::gfx::vk_guard_discount_heap(mp, VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU), -1);
}

NXTEST(guard_device_coherent_memory_only_where_a_protected_type_is_last) {
    constexpr VkMemoryPropertyFlags kLocal = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    constexpr VkMemoryPropertyFlags kProtected = kLocal | VK_MEMORY_PROPERTY_PROTECTED_BIT;
    constexpr VkMemoryPropertyFlags kCoherent = kLocal | VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD | VK_MEMORY_PROPERTY_DEVICE_UNCACHED_BIT_AMD;
    constexpr VkMemoryPropertyFlags kVisible = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    // RADV PHOENIX (Ryzen Z1 Extreme): plain, protected, then coherent, with a host-visible coherent type after those
    VkPhysicalDeviceMemoryProperties mp{};
    heap(mp, 0, 10 * kGiB, true);
    mtype(mp, 0, 0, kLocal);
    mtype(mp, 1, 0, kProtected);
    mtype(mp, 2, 0, kCoherent);
    mtype(mp, 3, 0, kCoherent | kVisible);
    CHECK(nxrt::gfx::vk_needs_device_coherent_memory(mp));
    // no protected type: the last one is plain memory already, and the feature would move FSR to uncached memory
    mtype(mp, 1, 0, kLocal);
    CHECK(!nxrt::gfx::vk_needs_device_coherent_memory(mp));
    // a protected type and no coherent one to follow it: the feature would change nothing
    mtype(mp, 1, 0, kProtected);
    mp.memoryTypeCount = 2;
    CHECK(!nxrt::gfx::vk_needs_device_coherent_memory(mp));
}

NXTEST(guard_gpu_bytes_is_zero_without_an_allocator) {
    CHECK_EQ(nxrt::gfx::vk_guard_gpu_bytes(), 0ull);   // no device in this group: the null allocator reads as 0
    CHECK_EQ(nxrt::gfx::video_sysram_usage_percent(), -1);
}

NXTEST(ffx_memory_filter_hides_protected_and_uncached_types) {
    constexpr VkMemoryPropertyFlags kLocal = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    constexpr VkMemoryPropertyFlags kHost = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    constexpr VkMemoryPropertyFlags kProtected = kLocal | VK_MEMORY_PROPERTY_PROTECTED_BIT;
    constexpr VkMemoryPropertyFlags kUncached = kLocal | VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD | VK_MEMORY_PROPERTY_DEVICE_UNCACHED_BIT_AMD;

    // RADV PHOENIX layout: cached local (0, 1), cached host (2), protected (3), uncached local (4), uncached host (5)
    VkPhysicalDeviceMemoryProperties mp{};
    heap(mp, 0, 5 * kGiB, false);
    heap(mp, 1, 10 * kGiB, true);
    mtype(mp, 0, 1, kLocal);
    mtype(mp, 1, 1, kLocal);
    mtype(mp, 2, 0, kHost);
    mtype(mp, 3, 1, kProtected);
    mtype(mp, 4, 1, kUncached);
    mtype(mp, 5, 0, kUncached | kHost);

    const nxrt::extras::FfxMemFilter f = nxrt::extras::ffx_mem_filter_from_props(mp);
    CHECK_EQ(f.bad_mask, (1u << 3) | (1u << 4) | (1u << 5));
    CHECK_EQ(f.local_good, (1u << 0) | (1u << 1));
    CHECK_EQ(f.host_good, 1u << 2);

    // Normal image/buffer allowing all types: strips protected & uncached, leaving cached local (0, 1) and cached host (2)
    const uint32_t all = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 4) | (1u << 5);
    CHECK_EQ(nxrt::extras::ffx_filter_memory_type_bits(all, f), (1u << 0) | (1u << 1) | (1u << 2));

    // Protected-only resource: never strips to 0
    CHECK_EQ(nxrt::extras::ffx_filter_memory_type_bits(1u << 3, f), 1u << 3);

    // Resource allowing only uncached device-local + host: keeps original bits so device-local isn't lost
    const uint32_t uncached_local_and_host = (1u << 2) | (1u << 4);
    CHECK_EQ(nxrt::extras::ffx_filter_memory_type_bits(uncached_local_and_host, f), uncached_local_and_host);

    // GPU without protected/uncached types: bad_mask is 0, filter is a no-op
    VkPhysicalDeviceMemoryProperties plain{};
    heap(plain, 0, 8 * kGiB, true);
    mtype(plain, 0, 0, kLocal);
    mtype(plain, 1, 0, kHost);
    const nxrt::extras::FfxMemFilter fp = nxrt::extras::ffx_mem_filter_from_props(plain);
    CHECK_EQ(fp.bad_mask, 0u);
    CHECK_EQ(nxrt::extras::ffx_filter_memory_type_bits(0x3u, fp), 0x3u);
}

NXTEST(video_budget_heap_mask_combines_tiny_uma_carveout_on_igpu) {
    constexpr VkDeviceSize kMiB = 1ull << 20;
    // Discrete GPU (8 GB VRAM + 16 GB RAM + 256 MiB BAR): only the 8 GB VRAM heap.
    {
        VkPhysicalDeviceMemoryProperties mp{};
        heap(mp, 0, 16 * kGiB, false);
        heap(mp, 1, 8 * kGiB, true);
        heap(mp, 2, 256 * kMiB, true);
        CHECK_EQ(nxrt::gfx::vk_video_budget_heap_mask(mp, VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU), 1u << 1);
    }
    // Discrete GPU even with tiny VRAM (< 1 GiB): never folds system RAM into VRAM budget.
    {
        VkPhysicalDeviceMemoryProperties mp{};
        heap(mp, 0, 512 * kMiB, true);
        heap(mp, 1, 16 * kGiB, false);
        CHECK_EQ(nxrt::gfx::vk_video_budget_heap_mask(mp, VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU), 1u << 0);
    }
    // Windows AMD iGPU with 256 MiB BIOS UMA carveout (heap 0) + 7.41 GiB shared RAM (heap 1) + 256 MiB host-visible UMA (heap 2).
    {
        VkPhysicalDeviceMemoryProperties mp{};
        heap(mp, 0, 256 * kMiB, true);
        heap(mp, 1, 7588 * kMiB, false);
        heap(mp, 2, 256 * kMiB, true);
        CHECK_EQ(nxrt::gfx::vk_video_budget_heap_mask(mp, VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU), (1u << 0) | (1u << 1));
    }
    // Integrated GPU with >= 1 GiB device-local heap (Steam Deck / ROG Ally X / Intel iGPU): only the device-local heap.
    {
        VkPhysicalDeviceMemoryProperties mp{};
        heap(mp, 0, 8 * kGiB, true);
        heap(mp, 1, 8 * kGiB, false);
        CHECK_EQ(nxrt::gfx::vk_video_budget_heap_mask(mp, VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU), 1u << 0);
    }
    // Integrated GPU with 1 GiB carveout boundary: stays on device-local heap alone.
    {
        VkPhysicalDeviceMemoryProperties mp{};
        heap(mp, 0, 1 * kGiB, true);
        heap(mp, 1, 15 * kGiB, false);
        CHECK_EQ(nxrt::gfx::vk_video_budget_heap_mask(mp, VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU), 1u << 0);
    }
    // No device-local heap: falls back to the largest shared heap; empty properties -> 0.
    {
        VkPhysicalDeviceMemoryProperties mp{};
        heap(mp, 0, 8 * kGiB, false);
        CHECK_EQ(nxrt::gfx::vk_video_budget_heap_mask(mp, VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU), 1u << 0);
        VkPhysicalDeviceMemoryProperties empty{};
        CHECK_EQ(nxrt::gfx::vk_video_budget_heap_mask(empty, VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU), 0u);
    }
}
