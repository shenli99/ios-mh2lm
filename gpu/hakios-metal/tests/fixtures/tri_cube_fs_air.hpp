// tri_cube_fs_air: hakios::metal::Stage fixture, generated for Adreno 640 (chip id 0x06040001, a6xx_gen2).
// SPDX-License-Identifier: MIT
#pragma once

#include "hakios-metal/render.hpp"

namespace hakios::metal::kernels {

constexpr uint32_t tri_cube_fs_air_words[] = {
    0x00000010, 0x03820000, 0x0000000f, 0x02820000,
    0x00000010, 0x202cc000, 0x00000011, 0x202cc001,
    0x00000012, 0x202cc002, 0x00000000, 0x204cc003,
    0x00000000, 0x204cc004, 0x00000000, 0x204cc005,
    0x00000000, 0x204cc006, 0x00000000, 0x204cc007,
    0x00000000, 0x204cc008, 0x00000000, 0x204cc009,
    0x00000000, 0x00000500, 0x00000001, 0xa1811f0a,
    0x04800014, 0xd7060000, 0x00000000, 0x14021000,
    0x00000000, 0x282cc00e, 0x00000001, 0x202cc00f,
    0x00000002, 0x202cc010, 0x00000003, 0x202cc011,
    0x00000000, 0x03000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
};

constexpr Stage tri_cube_fs_air = {
    /* .k = */ {
        /* .words = */ tri_cube_fs_air_words,
        /* .numWords = */ 64,
        /* .instrlen = */ 2,
        /* .constlen = */ 8,
        /* .maxReg = */ 4,
        /* .maxHalfReg = */ -1,
        /* .doubleThreadsize = */ true,
        /* .mergedRegs = */ true,
        /* .earlyPreamble = */ false,
        /* .branchstackHw = */ 1,
        /* .sharedSize = */ 0,
        /* .pvtmemSize = */ 0,
        /* .pvtmemPerWave = */ false,
        /* .localSize = */ {0, 0, 0},
        /* .localSizeVariable = */ false,
        /* .localIdRegid = */ 0xfc,
        /* .workGroupIdRegid = */ 0xfc,
        /* .immediates = */ nullptr,
        /* .numImmediates = */ 0,
        /* .immediatesOffsetVec4 = */ 8,
        /* .driverParamsOffsetVec4 = */ -1,
        /* .numUbos = */ 0,
        /* .numSsbos = */ 0,
        /* .numIbos = */ 0,
        /* .numSamp = */ 1,
        /* .uboRanges = */ {{0, 4, 0, 16}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}},
        /* .numUboRanges = */ 1,
        /* .numBufs = */ 0,
        /* .bufs = */ {{0, 0xff}, {0, 0xff}, {0, 0xff}, {0, 0xff}},
        /* .numwgConstRegid = */ 0xff,
        /* .constantDataOffset = */ 0,
        /* .constantDataSize = */ 0,
        /* .name = */ "tri_cube_fs_air",
        /* .source = */ R"ir3(; tri_cube_fs, a fragment function that samples a cube along a direction from a constant buffer: the LLVM IR a Metal
; compiler would emit for
;
;     fragment float4 tri_cube_fs(constant float4 &dir [[buffer(0)]], texturecube<float> t [[texture(0)]],
;                                 sampler s [[sampler(0)]])
;     {
;       return t.sample(s, dir.xyz);
;     }
;
; Every pixel samples the one texel the direction points at; with each face of the cube one colour, the whole target is
; that face's colour, and the face is the direction's major axis (+X, -X, +Y, -Y, +Z, -Z: Metal's face order).
;
; Hand-written, ours, MIT: nothing in it comes from Apple; only the SHAPE of the metadata is Apple's convention.

source_filename = "tri_cube_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

declare { <4 x float>, i8 } @air.sample_texture_cube.v4f32(ptr addrspace(1), ptr addrspace(2), <3 x float>, i1, float, float, i32)

define <4 x float> @tri_cube_fs(ptr addrspace(2) %c, ptr addrspace(1) %t, ptr addrspace(2) %s) local_unnamed_addr {
  %d = load <4 x float>, ptr addrspace(2) %c, align 16
  %xyz = shufflevector <4 x float> %d, <4 x float> poison, <3 x i32> <i32 0, i32 1, i32 2>
  %r = tail call { <4 x float>, i8 } @air.sample_texture_cube.v4f32(ptr addrspace(1) %t, ptr addrspace(2) %s, <3 x float> %xyz, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %v = extractvalue { <4 x float>, i8 } %r, 0
  ret <4 x float> %v
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @tri_cube_fs, !3, !5}
!3 = !{!4}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!5 = !{!6, !7, !8}
!6 = !{i32 0, !"air.buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"c"}
!7 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texturecube<float, sample>", !"air.arg_name", !"t"}
!8 = !{i32 2, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"s"}
)ir3",
        /* .textures = */ {
            {1, 4, 0, 0, 0, 1, 0, 0, 0},
            {0, 0, 0, 0, 0, 0, 0, 0, 0},
            {0, 0, 0, 0, 0, 0, 0, 0, 0},
            {0, 0, 0, 0, 0, 0, 0, 0, 0},
            {0, 0, 0, 0, 0, 0, 0, 0, 0},
            {0, 0, 0, 0, 0, 0, 0, 0, 0},
            {0, 0, 0, 0, 0, 0, 0, 0, 0},
            {0, 0, 0, 0, 0, 0, 0, 0, 0},
            {0, 0, 0, 0, 0, 0, 0, 0, 0},
            {0, 0, 0, 0, 0, 0, 0, 0, 0},
            {0, 0, 0, 0, 0, 0, 0, 0, 0},
            {0, 0, 0, 0, 0, 0, 0, 0, 0},
            {0, 0, 0, 0, 0, 0, 0, 0, 0},
            {0, 0, 0, 0, 0, 0, 0, 0, 0},
            {0, 0, 0, 0, 0, 0, 0, 0, 0},
            {0, 0, 0, 0, 0, 0, 0, 0, 0},
        },
        /* .numTextureSlots = */ 1,
        /* .samplerMask = */ 0x1,
        /* .constantDataUbo = */ 0,
    },
    /* .kind = */ 1,
    /* .pad0 = */ {0, 0, 0},
    /* .inputs = */ {
        {56, 0xfc, 0x3, 0, 1, 0, 0, 0},
    },
    /* .numInputs = */ 1,
    /* .outputs = */ {
        {4, 0x0e, 0, 0},
    },
    /* .numOutputs = */ 1,
    /* .numAttributes = */ 0,
    /* .vertexIdRegid = */ 0xfc,
    /* .instanceIdRegid = */ 0xfc,
    /* .positionRegid = */ 0xfc,
    /* .pointSizeRegid = */ 0xfc,
    /* .clipMask = */ 0x0, /* .cullMask = */ 0x0, /* .writesLayer = */ 0, /* .writesViewport = */ 0,
    /* .totalIn = */ 0,
    /* .fragCoordRegid = */ 0xfc,
    /* .fragcoordCompmask = */ 0x0,
    /* .pad1 = */ {0, 0, 0},
    /* .ijRegid = */ {0xfc, 0xfc, 0xfc, 0xfc, 0xfc, 0xfc, 0xfc},
    /* .faceRegid = */ 0xfc,
    /* .sampleIdRegid = */ 0xfc, /* .sampleMaskInRegid = */ 0xfc,
    /* .colorRegid = */ {0x0e, 0xfc, 0xfc, 0xfc, 0xfc, 0xfc, 0xfc, 0xfc},
    /* .colorHalf = */ {0, 0, 0, 0, 0, 0, 0, 0},
    /* .numColorOutputs = */ 1,
    /* .depthRegid = */ 0xfc, /* .sampleMaskRegid = */ 0xfc, /* .stencilRefRegid = */ 0xfc,
    /* .writesPos = */ 0, /* .writesSmask = */ 0, /* .writesStencilref = */ 0, /* .dualSrcBlend = */ 0,
    /* .hasKill = */ 0, /* .perSamp = */ 0, /* .readsPrimid = */ 0, /* .fbRead = */ 0,
    /* .needPixlod = */ 1, /* .needFullQuad = */ 1,
    /* .pad2 = */ {0, 0},
    /* .numSamplerPrefetch = */ 0,
    /* .prefetch = */ {
        {0x00, 0, 0, 0x00, 0x0, 0, 0, 0},
        {0x00, 0, 0, 0x00, 0x0, 0, 0, 0},
        {0x00, 0, 0, 0x00, 0x0, 0, 0, 0},
        {0x00, 0, 0, 0x00, 0x0, 0, 0, 0},
    },
    /* .prefetchEndOfQuad = */ 1,
    /* .pad3 = */ {0, 0, 0},
};

} // namespace hakios::metal::kernels
