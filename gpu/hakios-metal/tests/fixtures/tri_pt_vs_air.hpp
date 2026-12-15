// tri_pt_vs_air: hakios::metal::Stage fixture, generated for Adreno 640 (chip id 0x06040001, a6xx_gen2).
// SPDX-License-Identifier: MIT
#pragma once

#include "hakios-metal/render.hpp"

namespace hakios::metal::kernels {

constexpr uint32_t tri_pt_vs_air_words[] = {
    0x20020000, 0x42b44002, 0x20000000, 0x42b44003,
    0x20010000, 0x42b54004, 0x00002001, 0x42930000,
    0x41000000, 0x204cc004, 0x00000000, 0x204cc007,
    0x00032002, 0x66024003, 0x3f800000, 0x204cc008,
    0x10041005, 0x64800806, 0x10051004, 0x64818005,
    0x00000000, 0x03000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
};

constexpr uint32_t tri_pt_vs_air_immediates[] = {
    0xbf000000, 0x3f000000,
};

constexpr Stage tri_pt_vs_air = {
    /* .k = */ {
        /* .words = */ tri_pt_vs_air_words,
        /* .numWords = */ 32,
        /* .instrlen = */ 1,
        /* .constlen = */ 8,
        /* .maxReg = */ 2,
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
        /* .immediates = */ tri_pt_vs_air_immediates,
        /* .numImmediates = */ 2,
        /* .immediatesOffsetVec4 = */ 1,
        /* .driverParamsOffsetVec4 = */ -1,
        /* .numUbos = */ 0,
        /* .numSsbos = */ 0,
        /* .numIbos = */ 0,
        /* .numSamp = */ 0,
        /* .uboRanges = */ {{0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}},
        /* .numUboRanges = */ 0,
        /* .numBufs = */ 0,
        /* .bufs = */ {{0, 0xff}, {0, 0xff}, {0, 0xff}, {0, 0xff}},
        /* .numwgConstRegid = */ 0xff,
        /* .constantDataOffset = */ 0,
        /* .constantDataSize = */ 0,
        /* .name = */ "tri_pt_vs_air",
        /* .source = */ R"ir3(; tri_pt_vs, a vertex function for points: the LLVM IR a Metal compiler would emit for
;
;     struct P { float4 position [[position]]; float size [[point_size]]; };
;     vertex P tri_pt_vs(uint vid [[vertex_id]])
;     {
;       const float2 at[4] = { float2(-0.5, 0.5), float2(0.5, 0.5), float2(-0.5, -0.5), float2(0.5, -0.5) };
;       return P{ float4(at[vid], 0, 1), 8.0 };
;     }
;
; Four points at the centres of a 64x64 target's quarters -- pixels (16, 16), (48, 16), (16, 48), (48, 48), Metal's y
; up -- each 8 pixels across: drawn as points, 4 squares of 8x8 and nothing else.
;
; Hand-written, ours, MIT: nothing in it comes from Apple; only the SHAPE of the metadata is Apple's convention.

source_filename = "tri_pt_vs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define <{ <4 x float>, float }> @tri_pt_vs(i32 %vid) local_unnamed_addr {
  %c2 = icmp eq i32 %vid, 2
  %c1 = icmp eq i32 %vid, 1
  %c0 = icmp eq i32 %vid, 0
  %p2 = select i1 %c2, <4 x float> <float -5.000000e-01, float -5.000000e-01, float 0.000000e+00, float 1.000000e+00>, <4 x float> <float 5.000000e-01, float -5.000000e-01, float 0.000000e+00, float 1.000000e+00>
  %p1 = select i1 %c1, <4 x float> <float 5.000000e-01, float 5.000000e-01, float 0.000000e+00, float 1.000000e+00>, <4 x float> %p2
  %p0 = select i1 %c0, <4 x float> <float -5.000000e-01, float 5.000000e-01, float 0.000000e+00, float 1.000000e+00>, <4 x float> %p1
  %r0 = insertvalue <{ <4 x float>, float }> undef, <4 x float> %p0, 0
  %r1 = insertvalue <{ <4 x float>, float }> %r0, float 8.000000e+00, 1
  ret <{ <4 x float>, float }> %r1
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.vertex = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @tri_pt_vs, !3, !6}
!3 = !{!4, !5}
!4 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!5 = !{!"air.point_size", !"air.arg_type_name", !"float", !"air.arg_name", !"size"}
!6 = !{!7}
!7 = !{i32 0, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"vid"}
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
        /* .constantDataUbo = */ 0,
    },
    /* .kind = */ 0,
    /* .pad0 = */ {0, 0, 0},
    /* .inputs = */ {
        {9, 0x00, 0x1, 0, 1, 0, 0, 0},
    },
    /* .numInputs = */ 1,
    /* .outputs = */ {
        {0, 0x05, 0, 0},
        {12, 0x04, 0, 0},
    },
    /* .numOutputs = */ 2,
    /* .numAttributes = */ 0,
    /* .vertexIdRegid = */ 0x00,
    /* .instanceIdRegid = */ 0xfc,
    /* .positionRegid = */ 0x05,
    /* .pointSizeRegid = */ 0x04,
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
