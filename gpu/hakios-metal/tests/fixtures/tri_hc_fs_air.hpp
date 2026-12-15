// tri_hc_fs_air: hakios::metal::Stage fixture, generated for Adreno 640 (chip id 0x06040001, a6xx_gen2).
// SPDX-License-Identifier: MIT
#pragma once

#include "hakios-metal/render.hpp"

namespace hakios::metal::kernels {

constexpr uint32_t tri_hc_fs_air_words[] = {
    0x00000008, 0x03820000, 0x00000007, 0x02820000,
    0x00000010, 0x202c8004, 0x00000000, 0x00000200,
    0x00000004, 0x20804003, 0x00000000, 0x00000500,
    0x01800006, 0xc7060000, 0x00000000, 0x14021000,
    0x00002000, 0x4f308000, 0x00000000, 0x204cc006,
    0x00000000, 0x204cc007, 0x3f800000, 0x204cc008,
    0x00000000, 0x20840000, 0x00000000, 0x00000200,
    0x10000000, 0x40680800, 0x00000000, 0x20804004,
    0x00000000, 0x00000200, 0x280b0004, 0x40700005,
    0x00000000, 0x03000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
};

constexpr Stage tri_hc_fs_air = {
    /* .k = */ {
        /* .words = */ tri_hc_fs_air_words,
        /* .numWords = */ 64,
        /* .instrlen = */ 2,
        /* .constlen = */ 8,
        /* .maxReg = */ 2,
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
        /* .numSamp = */ 0,
        /* .uboRanges = */ {{0, 4, 0, 16}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}},
        /* .numUboRanges = */ 1,
        /* .numBufs = */ 0,
        /* .bufs = */ {{0, 0xff}, {0, 0xff}, {0, 0xff}, {0, 0xff}},
        /* .numwgConstRegid = */ 0xff,
        /* .constantDataOffset = */ 0,
        /* .constantDataSize = */ 0,
        /* .name = */ "tri_hc_fs_air",
        /* .source = */ R"ir3(; tri_hc_fs, a fragment function whose half arithmetic reads a constant buffer's
; half straight from the const file: the LLVM IR a Metal compiler would emit for
;
;     fragment float4 tri_hc_fs(float4 color [[stage_in]], constant half& s [[buffer(0)]])
;     {
;       return float4(float(half(color.r) * s) * 4, 0, 0, 1);
;     }
;
; which is the shape of CoreAnimation's noise dither (noise_scale, a half in a
; buffer of its own). ir3 pushes the half, its preamble widens it to f32 into a
; const register, and the main code reads it as a half operand (hc): right only
; when the SP demotes a const read at half precision (SP_MODE_CONTROL's
; CONSTANT_DEMOTION_ENABLE). With s = 0.25 the red is tri_color's red again; the
; f32 bits' low half read as a half would be 0 for 0.25.
;
; Hand-written, ours, MIT: nothing in it comes from Apple; only the SHAPE of the
; metadata is Apple's convention.

source_filename = "tri_hc_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define <4 x float> @tri_hc_fs(<4 x float> %color, ptr addrspace(2) %s) local_unnamed_addr {
  %u = extractelement <4 x float> %color, i32 0
  %uh = fptrunc float %u to half
  %sh = load half, ptr addrspace(2) %s, align 2
  %m = fmul fast half %uh, %sh
  %mf = fpext half %m to float
  %r = fmul fast float %mf, 4.000000e+00
  %c = insertelement <4 x float> <float 0.000000e+00, float 0.000000e+00, float 0.000000e+00, float 1.000000e+00>, float %r, i32 0
  ret <4 x float> %c
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @tri_hc_fs, !3, !5}
!3 = !{!4}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!5 = !{!6, !7}
!6 = !{i32 0, !"air.fragment_input", !"generated(5colorDv4_f)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!7 = !{i32 1, !"air.buffer", !"air.buffer_size", i32 2, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 2, !"air.arg_type_align_size", i32 2, !"air.arg_type_name", !"half", !"air.arg_name", !"s"}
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
    /* .kind = */ 1,
    /* .pad0 = */ {0, 0, 0},
    /* .inputs = */ {
        {32, 0xfc, 0xf, 0, 0, 1, 0, 0},
        {56, 0x00, 0x3, 0, 1, 0, 0, 0},
    },
    /* .numInputs = */ 2,
    /* .outputs = */ {
        {4, 0x05, 0, 0},
    },
    /* .numOutputs = */ 1,
    /* .numAttributes = */ 0,
    /* .vertexIdRegid = */ 0xfc,
    /* .instanceIdRegid = */ 0xfc,
    /* .positionRegid = */ 0xfc,
    /* .pointSizeRegid = */ 0xfc,
    /* .clipMask = */ 0x0, /* .cullMask = */ 0x0, /* .writesLayer = */ 0, /* .writesViewport = */ 0,
    /* .totalIn = */ 1,
    /* .fragCoordRegid = */ 0xfc,
    /* .fragcoordCompmask = */ 0x0,
    /* .pad1 = */ {0, 0, 0},
    /* .ijRegid = */ {0x00, 0xfc, 0xfc, 0xfc, 0xfc, 0xfc, 0xfc},
    /* .faceRegid = */ 0xfc,
    /* .sampleIdRegid = */ 0xfc, /* .sampleMaskInRegid = */ 0xfc,
    /* .colorRegid = */ {0x05, 0xfc, 0xfc, 0xfc, 0xfc, 0xfc, 0xfc, 0xfc},
    /* .colorHalf = */ {0, 0, 0, 0, 0, 0, 0, 0},
    /* .numColorOutputs = */ 1,
    /* .depthRegid = */ 0xfc, /* .sampleMaskRegid = */ 0xfc, /* .stencilRefRegid = */ 0xfc,
    /* .writesPos = */ 0, /* .writesSmask = */ 0, /* .writesStencilref = */ 0, /* .dualSrcBlend = */ 0,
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
