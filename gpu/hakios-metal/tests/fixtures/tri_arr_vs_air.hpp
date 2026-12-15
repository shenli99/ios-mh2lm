// tri_arr_vs_air: hakios::metal::Stage fixture, generated for Adreno 640 (chip id 0x06040001, a6xx_gen2).
// SPDX-License-Identifier: MIT
#pragma once

#include "hakios-metal/render.hpp"

namespace hakios::metal::kernels {

constexpr uint32_t tri_arr_vs_air_words[] = {
    0x20020000, 0x46d80800, 0x00000000, 0x200d0000,
    0x00000000, 0x00000200, 0x00000000, 0x201100f4,
    0x00000000, 0x00000500, 0x00000c00, 0x20044001,
    0x00000c01, 0x20044002, 0x00000c02, 0x20044003,
    0x00000c03, 0x20046004, 0x00000000, 0x03000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0xbf800000, 0xbf800000, 0x00000000, 0x3f800000,
    0x3f800000, 0xbf800000, 0x00000000, 0x3f800000,
    0xbf800000, 0x3f800000, 0x00000000, 0x3f800000,
    0x3f800000, 0xbf800000, 0x00000000, 0x3f800000,
    0x3f800000, 0x3f800000, 0x00000000, 0x3f800000,
    0xbf800000, 0x3f800000, 0x00000000, 0x3f800000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
};

constexpr Stage tri_arr_vs_air = {
    /* .k = */ {
        /* .words = */ tri_arr_vs_air_words,
        /* .numWords = */ 64,
        /* .instrlen = */ 1,
        /* .constlen = */ 8,
        /* .maxReg = */ 1,
        /* .maxHalfReg = */ -1,
        /* .doubleThreadsize = */ false,
        /* .mergedRegs = */ true,
        /* .earlyPreamble = */ false,
        /* .branchstackHw = */ 0,
        /* .sharedSize = */ 0,
        /* .pvtmemSize = */ 0,
        /* .pvtmemPerWave = */ false,
        /* .localSize = */ {0, 0, 0},
        /* .localSizeVariable = */ false,
        /* .localIdRegid = */ 0xfc,
        /* .workGroupIdRegid = */ 0xfc,
        /* .immediates = */ nullptr,
        /* .numImmediates = */ 0,
        /* .immediatesOffsetVec4 = */ 9,
        /* .driverParamsOffsetVec4 = */ -1,
        /* .numUbos = */ 0,
        /* .numSsbos = */ 0,
        /* .numIbos = */ 0,
        /* .numSamp = */ 0,
        /* .uboRanges = */ {{1, 0, 0, 32}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}},
        /* .numUboRanges = */ 1,
        /* .numBufs = */ 0,
        /* .bufs = */ {{0, 0xff}, {0, 0xff}, {0, 0xff}, {0, 0xff}},
        /* .numwgConstRegid = */ 0xff,
        /* .constantDataOffset = */ 128,
        /* .constantDataSize = */ 128,
        /* .name = */ "tri_arr_vs_air",
        /* .source = */ R"ir3(; tri_arr_vs, a vertex function that takes its corners from a constant array: the LLVM IR a Metal compiler would emit for
;
;     vertex float4 tri_arr_vs(uint vid [[vertex_id]])
;     {
;       constexpr constant float4 at[6] = { {-1,-1,0,1}, {1,-1,0,1}, {-1,1,0,1}, {1,-1,0,1}, {1,1,0,1}, {-1,1,0,1} };
;       return at[vid];
;     }
;
; tri_flat_vs's pair, with the positions in a module constant (address space 2) read at a run-time index, as sokol's
; bufferless triangle samples have them: drawn with tri_flat_fs, every pixel of the target is the flat colour.
;
; Hand-written, ours, MIT: nothing in it comes from Apple; only the SHAPE of the metadata is Apple's convention.

source_filename = "tri_arr_vs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

@at = internal addrspace(2) constant [6 x <4 x float>] [<4 x float> <float -1.0, float -1.0, float 0.0, float 1.0>, <4 x float> <float 1.0, float -1.0, float 0.0, float 1.0>, <4 x float> <float -1.0, float 1.0, float 0.0, float 1.0>, <4 x float> <float 1.0, float -1.0, float 0.0, float 1.0>, <4 x float> <float 1.0, float 1.0, float 0.0, float 1.0>, <4 x float> <float -1.0, float 1.0, float 0.0, float 1.0>], align 16

define <{ <4 x float> }> @tri_arr_vs(i32 %vid) local_unnamed_addr {
  %i = zext i32 %vid to i64
  %p = getelementptr inbounds [6 x <4 x float>], ptr addrspace(2) @at, i64 0, i64 %i
  %v = load <4 x float>, ptr addrspace(2) %p, align 16
  %r = insertvalue <{ <4 x float> }> undef, <4 x float> %v, 0
  ret <{ <4 x float> }> %r
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.vertex = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @tri_arr_vs, !3, !5}
!3 = !{!4}
!4 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!5 = !{!6}
!6 = !{i32 0, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"vid"}
)ir3",
        /* .textures = */ {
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
            {0, 0, 0, 0, 0, 0, 0, 0, 0},
        },
        /* .numTextureSlots = */ 0,
        /* .samplerMask = */ 0x0,
        /* .constantDataUbo = */ 2,
    },
    /* .kind = */ 0,
    /* .pad0 = */ {0, 0, 0},
    /* .inputs = */ {
        {9, 0x00, 0x1, 0, 1, 0, 0, 0},
    },
    /* .numInputs = */ 1,
    /* .outputs = */ {
        {0, 0x01, 0, 0},
    },
    /* .numOutputs = */ 1,
    /* .numAttributes = */ 0,
    /* .vertexIdRegid = */ 0x00,
    /* .instanceIdRegid = */ 0xfc,
    /* .positionRegid = */ 0x01,
    /* .pointSizeRegid = */ 0xfc,
    /* .clipMask = */ 0x0, /* .cullMask = */ 0x0, /* .writesLayer = */ 0, /* .writesViewport = */ 0,
    /* .totalIn = */ 1,
    /* .fragCoordRegid = */ 0xfc,
    /* .fragcoordCompmask = */ 0x0,
    /* .pad1 = */ {0, 0, 0},
    /* .ijRegid = */ {0xfc, 0xfc, 0xfc, 0xfc, 0xfc, 0xfc, 0xfc},
    /* .faceRegid = */ 0xfc,
    /* .sampleIdRegid = */ 0xfc, /* .sampleMaskInRegid = */ 0xfc,
    /* .colorRegid = */ {0xfc, 0xfc, 0xfc, 0xfc, 0xfc, 0xfc, 0xfc, 0xfc},
    /* .colorHalf = */ {0, 0, 0, 0, 0, 0, 0, 0},
    /* .numColorOutputs = */ 0,
    /* .depthRegid = */ 0xfc, /* .sampleMaskRegid = */ 0xfc, /* .stencilRefRegid = */ 0xfc,
    /* .writesPos = */ 1, /* .writesSmask = */ 0, /* .writesStencilref = */ 0, /* .dualSrcBlend = */ 0,
    /* .hasKill = */ 0, /* .perSamp = */ 0, /* .readsPrimid = */ 0, /* .fbRead = */ 0,
    /* .needPixlod = */ 0, /* .needFullQuad = */ 0,
    /* .pad2 = */ {0, 0},
    /* .numSamplerPrefetch = */ 0,
    /* .prefetch = */ {
        {0x00, 0, 0, 0x00, 0x0, 0, 0, 0},
        {0x00, 0, 0, 0x00, 0x0, 0, 0, 0},
        {0x00, 0, 0, 0x00, 0x0, 0, 0, 0},
        {0x00, 0, 0, 0x00, 0x0, 0, 0, 0},
    },
    /* .prefetchEndOfQuad = */ 0,
    /* .pad3 = */ {0, 0, 0},
};

} // namespace hakios::metal::kernels
