// SPDX-License-Identifier: GPL-3.0-or-later
// Unit tests for spirv_pool_feedback() bounds clamping and SPIR-V rewriting (src/gfx/nvn/nvn_residency.cpp).
#include <cstdint>
#include <initializer_list>
#include <unordered_map>
#include <vector>

#include "nvn_residency.h"
#include "nvn_shaders.h"
#include "test_framework.h"

NXTEST_GROUP(gfx_nvn_residency_spirv)

using nxrt::nvn::be::kPoolSet;
using nxrt::nvn::be::kPoolTex2D;
using nxrt::nvn::be::kPoolTexCube;
using nxrt::nvn::be::kPoolTextureCount;
using nxrt::nvn::be::gpu::kPoolFeedback;
using nxrt::nvn::be::gpu::spirv_pool_feedback;

namespace {

enum : uint32_t {
    OpMemoryModel = 14,
    OpEntryPoint = 15,
    OpExecutionMode = 16,
    OpCapability = 17,
    OpTypeVoid = 19,
    OpTypeBool = 20,
    OpTypeInt = 21,
    OpTypeFloat = 22,
    OpTypeImage = 25,
    OpTypeArray = 28,
    OpTypeRuntimeArray = 29,
    OpTypeStruct = 30,
    OpTypePointer = 32,
    OpTypeFunction = 33,
    OpConstant = 43,
    OpFunction = 54,
    OpFunctionEnd = 56,
    OpVariable = 59,
    OpStore = 62,
    OpAccessChain = 65,
    OpDecorate = 71,
    OpBitcast = 124,
    OpSelect = 169,
    OpULessThan = 176,
    OpLabel = 248,
    OpReturn = 253,
    DecBinding = 33,
    DecDescriptorSet = 34,
    StorageUniformConstant = 0,
    StorageStorageBuffer = 12,
    ModelFragment = 4,
    ModeEarlyFragmentTests = 9,
};

void push_ins(std::vector<uint32_t>& w, std::initializer_list<uint32_t> words) {
    w.push_back((static_cast<uint32_t>(words.size()) << 16) | *words.begin());
    w.insert(w.end(), words.begin() + 1, words.end());
}

// Builds a minimal SPIR-V fragment shader indexing a pool array in kPoolSet at `pool_binding`.
// Index type width/signedness and whether OpTypeBool / uint32 already exist are configurable.
std::vector<uint32_t> build_pool_shader(uint32_t version, uint32_t pool_binding, uint32_t idx_bits, uint32_t idx_signed,
                                        bool has_bool, bool has_uint32) {
    std::vector<uint32_t> w = {0x07230203u, version, 0u, 0u, 0u};
    const uint32_t id_main = 1;
    const uint32_t id_void = 2;
    const uint32_t id_fn_t = 3;
    const uint32_t id_f32 = 4;
    const uint32_t id_img = 5;
    const uint32_t id_u32_arr = 6;   // uint32 used for array length when has_uint32, else we use signed int
    const uint32_t id_arr_len = 7;
    const uint32_t id_arr = 8;
    const uint32_t id_ptr_arr = 9;
    const uint32_t id_ptr_img = 10;
    const uint32_t id_pool_var = 11;
    const uint32_t id_idx_t = 12;
    const uint32_t id_idx_val = 13;
    const uint32_t id_label = 14;
    const uint32_t id_ac = 15;
    const uint32_t id_bool = 16;
    const uint32_t bound = 17;
    w[3] = bound;

    push_ins(w, {OpCapability, 1});   // Shader
    push_ins(w, {OpMemoryModel, 0, 1});
    // OpEntryPoint Fragment %main "main"
    push_ins(w, {OpEntryPoint, ModelFragment, id_main, 0x6e69616du, 0u});
    push_ins(w, {OpDecorate, id_pool_var, DecDescriptorSet, kPoolSet});
    push_ins(w, {OpDecorate, id_pool_var, DecBinding, pool_binding});

    push_ins(w, {OpTypeVoid, id_void});
    push_ins(w, {OpTypeFunction, id_fn_t, id_void});
    if (has_bool) push_ins(w, {OpTypeBool, id_bool});
    push_ins(w, {OpTypeFloat, id_f32, 32});
    push_ins(w, {OpTypeImage, id_img, id_f32, 1, 0, 0, 0, 1, 0});
    if (has_uint32) {
        push_ins(w, {OpTypeInt, id_u32_arr, 32, 0});
        push_ins(w, {OpConstant, id_u32_arr, id_arr_len, kPoolTextureCount});
    } else {
        push_ins(w, {OpTypeInt, id_u32_arr, 32, 1});
        push_ins(w, {OpConstant, id_u32_arr, id_arr_len, kPoolTextureCount});
    }
    push_ins(w, {OpTypeArray, id_arr, id_img, id_arr_len});
    push_ins(w, {OpTypePointer, id_ptr_arr, StorageUniformConstant, id_arr});
    push_ins(w, {OpTypePointer, id_ptr_img, StorageUniformConstant, id_img});
    push_ins(w, {OpVariable, id_ptr_arr, id_pool_var, StorageUniformConstant});

    const uint32_t actual_idx_t = (idx_bits == 32 && ((idx_signed == 0) == has_uint32)) ? id_u32_arr : id_idx_t;
    if (actual_idx_t == id_idx_t) push_ins(w, {OpTypeInt, id_idx_t, idx_bits, idx_signed});
    push_ins(w, {OpConstant, actual_idx_t, id_idx_val, 70000u});   // deliberately > kPoolTextureCount

    push_ins(w, {OpFunction, id_void, id_main, 0, id_fn_t});
    push_ins(w, {OpLabel, id_label});
    push_ins(w, {OpAccessChain, id_ptr_img, id_ac, id_pool_var, id_idx_val});
    push_ins(w, {OpReturn});
    push_ins(w, {OpFunctionEnd});
    return w;
}

struct ScanSummary {
    int bitcasts = 0;
    int ulessthans = 0;
    int selects = 0;
    int stores = 0;
    int early_frag = 0;
    int bool_types = 0;
    int fb_binding_decs = 0;
    int limit_consts = 0;
    uint32_t fb_var_id = 0;
    bool fb_var_in_entry_interface = false;
    bool bound_valid = true;
};

ScanSummary inspect(const std::vector<uint32_t>& w) {
    ScanSummary s;
    std::unordered_map<uint32_t, uint32_t> set_of, binding_of;
    for (size_t i = 5; i < w.size();) {
        const uint32_t wc = w[i] >> 16, op = w[i] & 0xffff;
        if (op == OpDecorate && wc >= 4) {
            if (w[i + 2] == DecDescriptorSet) set_of[w[i + 1]] = w[i + 3];
            if (w[i + 2] == DecBinding) binding_of[w[i + 1]] = w[i + 3];
        }
        i += wc;
    }
    for (auto& [id, set] : set_of) {
        if (set == kPoolSet && binding_of[id] == kPoolFeedback) {
            s.fb_var_id = id;
            ++s.fb_binding_decs;
        }
    }
    for (size_t i = 5; i < w.size();) {
        const uint32_t wc = w[i] >> 16, op = w[i] & 0xffff;
        if (op == OpBitcast) ++s.bitcasts;
        if (op == OpULessThan) ++s.ulessthans;
        if (op == OpSelect) ++s.selects;
        if (op == OpStore) ++s.stores;
        if (op == OpExecutionMode && wc >= 3 && w[i + 2] == ModeEarlyFragmentTests) ++s.early_frag;
        if (op == OpTypeBool) ++s.bool_types;
        if (op == OpConstant && wc == 4 && w[i + 3] == kPoolTextureCount) ++s.limit_consts;
        if (op == OpEntryPoint && s.fb_var_id) {
            for (uint32_t k = 3; k < wc; ++k)
                if (w[i + k] == s.fb_var_id) s.fb_var_in_entry_interface = true;
        }
        // Check result IDs stay below w[3] (bound)
        if ((op == OpBitcast || op == OpULessThan || op == OpSelect || op == OpAccessChain || op == OpConstant || op == OpVariable) && wc >= 3) {
            if (w[i + 2] >= w[3]) s.bound_valid = false;
        }
        i += wc;
    }
    return s;
}

}  // namespace

NXTEST(signed_index_bitcasts_and_clamps_in_spirv13) {
    // No pre-existing OpTypeBool or uint32: patcher must synthesize both and bitcast signed int -> uint before clamping.
    auto w = build_pool_shader(0x10300u, kPoolTex2D, 32, 1, false, false);
    CHECK(spirv_pool_feedback(w));
    const ScanSummary s = inspect(w);
    CHECK(s.bound_valid);
    CHECK_EQ(s.fb_binding_decs, 1);
    CHECK_EQ(s.bool_types, 1);
    CHECK_EQ(s.bitcasts, 1);
    CHECK_EQ(s.ulessthans, 1);
    CHECK_EQ(s.selects, 1);
    CHECK_EQ(s.stores, 1);
    CHECK_EQ(s.early_frag, 1);
    CHECK(!s.fb_var_in_entry_interface);   // SPIR-V 1.3 does not list storage buffers in OpEntryPoint
}

NXTEST(unsigned_index_clamps_without_bitcast_in_spirv14) {
    // Existing OpTypeBool and uint32: no duplicate OpTypeBool, no OpBitcast, entry point interface gets fb var in 1.4.
    auto w = build_pool_shader(0x10400u, kPoolTexCube, 32, 0, true, true);
    CHECK(spirv_pool_feedback(w));
    const ScanSummary s = inspect(w);
    CHECK(s.bound_valid);
    CHECK_EQ(s.fb_binding_decs, 1);
    CHECK_EQ(s.bool_types, 1);
    CHECK_EQ(s.bitcasts, 0);
    CHECK_EQ(s.ulessthans, 1);
    CHECK_EQ(s.selects, 1);
    CHECK_EQ(s.stores, 1);
    CHECK_EQ(s.early_frag, 1);
    CHECK(s.fb_var_in_entry_interface);
}

NXTEST(non_32bit_index_is_rejected_without_mutating_module) {
    auto w = build_pool_shader(0x10300u, kPoolTex2D, 16, 0, true, true);
    const std::vector<uint32_t> orig = w;
    CHECK(!spirv_pool_feedback(w));
    CHECK(w == orig);
}

NXTEST(module_without_pool_arrays_passes_unchanged) {
    // Use binding 99 (not kPoolTex2D or kPoolTexCube).
    auto w = build_pool_shader(0x10300u, 99, 32, 1, false, false);
    const std::vector<uint32_t> orig = w;
    CHECK(spirv_pool_feedback(w));
    CHECK(w == orig);
}
