// SPDX-License-Identifier: GPL-3.0-or-later
// The device function resolver FFX's Vulkan backend is handed (ffx_api_vk.h's vkDeviceProcAddr).
// 1) FFX asks for KHR aliases of core functions (vkGetBufferMemoryRequirements2KHR) and calls them unchecked; on a Vulkan 1.3 device
//    without the old extensions those names are null, so the first evaluation jumps to 0x0. Fall back to the core name, as a 1.3 loader
//    does for the game's own calls.
// 2) AMD's FidelityFX Vulkan backend picks the *last* matching memory type in memoryTypeBits (FidelityFX-SDK #211). On RADV with
//    protected and/or VK_AMD_device_coherent_memory types, that puts every internal FSR 3 upscaler and frame-generation image into
//    protected memory (solid white) or DEVICE_UNCACHED_AMD memory (bypassing GPU L2 cache, ~3-5x slower). Mask those types out of
//    memoryTypeBits in vkGet{Image,Buffer}MemoryRequirements[2[KHR]] whenever normal cached types are also allowed.
#pragma once

#include <volk.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>

#include "nxrt/log.h"

namespace nxrt::extras {

struct FfxMemFilter {
    uint32_t bad_mask = 0;    // PROTECTED | DEVICE_COHERENT_AMD | DEVICE_UNCACHED_AMD
    uint32_t local_any = 0;   // DEVICE_LOCAL & !HOST_VISIBLE
    uint32_t local_good = 0;  // local_any & ~bad_mask
    uint32_t host_any = 0;    // HOST_VISIBLE
    uint32_t host_good = 0;   // host_any & ~bad_mask
};

inline FfxMemFilter ffx_mem_filter_from_props(const VkPhysicalDeviceMemoryProperties& mp) {
    constexpr VkMemoryPropertyFlags kBad = VK_MEMORY_PROPERTY_PROTECTED_BIT |
                                           VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD |
                                           VK_MEMORY_PROPERTY_DEVICE_UNCACHED_BIT_AMD;
    FfxMemFilter f{};
    const uint32_t n = mp.memoryTypeCount < VK_MAX_MEMORY_TYPES ? mp.memoryTypeCount : VK_MAX_MEMORY_TYPES;
    for (uint32_t t = 0; t < n; ++t) {
        const uint32_t bit = 1u << t;
        const VkMemoryPropertyFlags p = mp.memoryTypes[t].propertyFlags;
        const bool bad = (p & kBad) != 0;
        if (bad) f.bad_mask |= bit;
        if ((p & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) && !(p & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
            f.local_any |= bit;
            if (!bad) f.local_good |= bit;
        }
        if (p & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
            f.host_any |= bit;
            if (!bad) f.host_good |= bit;
        }
    }
    return f;
}

inline uint32_t ffx_filter_memory_type_bits(uint32_t bits, const FfxMemFilter& f) {
    if (!f.bad_mask) return bits;
    const uint32_t filtered = bits & ~f.bad_mask;
    if (!filtered) return bits;
    if ((bits & f.local_any) && !(filtered & f.local_good)) return bits;
    if ((bits & f.host_any) && !(filtered & f.host_good)) return bits;
    return filtered;
}

namespace detail {

struct FfxProcState {
    std::mutex mu;
    VkDevice dev = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties mp{};
    FfxMemFilter filter{};
    PFN_vkGetImageMemoryRequirements get_img = nullptr;
    PFN_vkGetImageMemoryRequirements2 get_img2 = nullptr;
    PFN_vkGetBufferMemoryRequirements get_buf = nullptr;
    PFN_vkGetBufferMemoryRequirements2 get_buf2 = nullptr;
    PFN_vkAllocateMemory alloc_mem = nullptr;
    std::atomic<uint32_t> logged_types{0};
};

inline FfxProcState& ffx_proc_state() {
    static FfxProcState s;
    return s;
}

inline VKAPI_ATTR void VKAPI_CALL hook_get_img_mem_req(VkDevice d, VkImage img, VkMemoryRequirements* req) {
    FfxProcState& s = ffx_proc_state();
    s.get_img(d, img, req);
    if (req && d == s.dev) req->memoryTypeBits = ffx_filter_memory_type_bits(req->memoryTypeBits, s.filter);
}

inline VKAPI_ATTR void VKAPI_CALL hook_get_img_mem_req2(VkDevice d, const VkImageMemoryRequirementsInfo2* info, VkMemoryRequirements2* req) {
    FfxProcState& s = ffx_proc_state();
    s.get_img2(d, info, req);
    if (req && d == s.dev) req->memoryRequirements.memoryTypeBits = ffx_filter_memory_type_bits(req->memoryRequirements.memoryTypeBits, s.filter);
}

inline VKAPI_ATTR void VKAPI_CALL hook_get_buf_mem_req(VkDevice d, VkBuffer buf, VkMemoryRequirements* req) {
    FfxProcState& s = ffx_proc_state();
    s.get_buf(d, buf, req);
    if (req && d == s.dev) req->memoryTypeBits = ffx_filter_memory_type_bits(req->memoryTypeBits, s.filter);
}

inline VKAPI_ATTR void VKAPI_CALL hook_get_buf_mem_req2(VkDevice d, const VkBufferMemoryRequirementsInfo2* info, VkMemoryRequirements2* req) {
    FfxProcState& s = ffx_proc_state();
    s.get_buf2(d, info, req);
    if (req && d == s.dev) req->memoryRequirements.memoryTypeBits = ffx_filter_memory_type_bits(req->memoryRequirements.memoryTypeBits, s.filter);
}

inline VKAPI_ATTR VkResult VKAPI_CALL hook_alloc_mem(VkDevice d, const VkMemoryAllocateInfo* info, const VkAllocationCallbacks* alloc, VkDeviceMemory* mem) {
    FfxProcState& s = ffx_proc_state();
    const VkResult r = s.alloc_mem(d, info, alloc, mem);
    if (r == VK_SUCCESS && info && d == s.dev && info->memoryTypeIndex < s.mp.memoryTypeCount && info->memoryTypeIndex < 32) {
        const uint32_t bit = 1u << info->memoryTypeIndex;
        if ((s.logged_types.fetch_or(bit, std::memory_order_relaxed) & bit) == 0) {
            const VkMemoryType& mt = s.mp.memoryTypes[info->memoryTypeIndex];
            NXLOG_I("fsr3", "FFX memory allocation: using type %u (flags 0x%x, heap %u)",
                    info->memoryTypeIndex, static_cast<unsigned>(mt.propertyFlags), mt.heapIndex);
        }
    }
    return r;
}

}  // namespace detail

inline void ffx_device_proc_init(VkDevice d, VkPhysicalDevice phys) {
    if (!d || !phys) return;
    detail::FfxProcState& s = detail::ffx_proc_state();
    std::lock_guard<std::mutex> lk(s.mu);
    if (s.dev == d) return;
    s.dev = d;
    s.mp = {};
    vkGetPhysicalDeviceMemoryProperties(phys, &s.mp);
    s.filter = ffx_mem_filter_from_props(s.mp);
    s.get_img = reinterpret_cast<PFN_vkGetImageMemoryRequirements>(vkGetDeviceProcAddr(d, "vkGetImageMemoryRequirements"));
    s.get_img2 = reinterpret_cast<PFN_vkGetImageMemoryRequirements2>(vkGetDeviceProcAddr(d, "vkGetImageMemoryRequirements2"));
    if (!s.get_img2) s.get_img2 = reinterpret_cast<PFN_vkGetImageMemoryRequirements2>(vkGetDeviceProcAddr(d, "vkGetImageMemoryRequirements2KHR"));
    s.get_buf = reinterpret_cast<PFN_vkGetBufferMemoryRequirements>(vkGetDeviceProcAddr(d, "vkGetBufferMemoryRequirements"));
    s.get_buf2 = reinterpret_cast<PFN_vkGetBufferMemoryRequirements2>(vkGetDeviceProcAddr(d, "vkGetBufferMemoryRequirements2"));
    if (!s.get_buf2) s.get_buf2 = reinterpret_cast<PFN_vkGetBufferMemoryRequirements2>(vkGetDeviceProcAddr(d, "vkGetBufferMemoryRequirements2KHR"));
    s.alloc_mem = reinterpret_cast<PFN_vkAllocateMemory>(vkGetDeviceProcAddr(d, "vkAllocateMemory"));
    s.logged_types.store(0, std::memory_order_relaxed);
    if (s.filter.bad_mask) {
        NXLOG_I("fsr3", "FFX memory filter: hiding protected/uncached memory types (mask 0x%x, cached local 0x%x) so FSR 3 uses cached device-local memory",
                s.filter.bad_mask, s.filter.local_good);
    }
}

inline VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL ffx_device_proc(VkDevice d, const char* name, const char* tag) {
    if (name) {
        detail::FfxProcState& s = detail::ffx_proc_state();
        if (d == s.dev && s.filter.bad_mask) {
            if (std::strcmp(name, "vkGetImageMemoryRequirements") == 0 && s.get_img)
                return reinterpret_cast<PFN_vkVoidFunction>(&detail::hook_get_img_mem_req);
            if ((std::strcmp(name, "vkGetImageMemoryRequirements2") == 0 || std::strcmp(name, "vkGetImageMemoryRequirements2KHR") == 0) && s.get_img2)
                return reinterpret_cast<PFN_vkVoidFunction>(&detail::hook_get_img_mem_req2);
            if (std::strcmp(name, "vkGetBufferMemoryRequirements") == 0 && s.get_buf)
                return reinterpret_cast<PFN_vkVoidFunction>(&detail::hook_get_buf_mem_req);
            if ((std::strcmp(name, "vkGetBufferMemoryRequirements2") == 0 || std::strcmp(name, "vkGetBufferMemoryRequirements2KHR") == 0) && s.get_buf2)
                return reinterpret_cast<PFN_vkVoidFunction>(&detail::hook_get_buf_mem_req2);
            if (std::strcmp(name, "vkAllocateMemory") == 0 && s.alloc_mem)
                return reinterpret_cast<PFN_vkVoidFunction>(&detail::hook_alloc_mem);
        }
    }
    if (PFN_vkVoidFunction f = vkGetDeviceProcAddr(d, name)) return f;
    const size_t n = name ? std::strlen(name) : 0;
    if (n > 3 && std::strcmp(name + n - 3, "KHR") == 0) return vkGetDeviceProcAddr(d, std::string(name, n - 3).c_str());
    if (tag) NXLOG_W(tag, "FFX asked for %s: the device has no such function", name ? name : "(null)");
    return nullptr;
}

}  // namespace nxrt::extras
