// tri_color_vs_air: hakios::metal::Stage fixture, generated for Adreno 640 (chip id 0x06040001, a6xx_gen2).
// SPDX-License-Identifier: MIT
#pragma once

#include "hakios-metal/render.hpp"

namespace hakios::metal::kernels {

constexpr uint32_t tri_color_vs_air_words[] = {
    0x20040000, 0x42b44002, 0x20030000, 0x42b44003,
    0x20020000, 0x42b44004, 0x20010000, 0x42b44005,
    0x20000000, 0x42b44006, 0x00002001, 0x4293400b,
    0x00000002, 0x20884004, 0x00020003, 0x43a00007,
    0x00042001, 0x4240000a, 0x00030004, 0x43a04006,
    0x00000003, 0x2088400c, 0x00040005, 0x43a04007,
    0x00000005, 0x2008c00a, 0x00062001, 0x42400006,
    0x00052007, 0x66050010, 0x00041006, 0x64830006,
    0x000b2007, 0x66050007, 0x000b2003, 0x6605400b,
    0x000c1006, 0x64838007, 0x00060010, 0x43804009,
    0x00061004, 0x6485000a, 0x00072001, 0x42400007,
    0x00000000, 0x204cc00f, 0x3f800000, 0x204cc010,
    0x3f800000, 0x204cc014, 0x10041005, 0x6485800e,
    0x10040007, 0x64800011, 0x10051004, 0x6484800d,
    0x1006000a, 0x64800012, 0x00000007, 0x20884013,
    0x00000000, 0x03000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
};

constexpr uint32_t tri_color_vs_air_immediates[] = {
    0x3f800000, 0xbf800000, 0x00000000,
};

constexpr Stage tri_color_vs_air = {
    /* .k = */ {
        /* .words = */ tri_color_vs_air_words,
        /* .numWords = */ 96,
        /* .instrlen = */ 2,
        /* .constlen = */ 8,
        /* .maxReg = */ 5,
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
        /* .immediates = */ tri_color_vs_air_immediates,
        /* .numImmediates = */ 3,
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
        /* .name = */ "tri_color_vs_air",
        /* .source = */ R"ir3(; tri_color_vs, the AIR side of the per-vertex-colour vertex function: the LLVM
; IR a Metal compiler would emit for
;
;     struct Vary { float4 position [[position]]; float4 color; };
;     vertex Vary tri_color_vs(uint vid [[vertex_id]])
;     {
;       Vary v;                        // the six positions of tri_flat_vs ...
;       switch (vid) {
;         case 0:  v.position = float4(-1, -1, 0, 1); v.color = float4(1, 0, 0, 1); break;   // red
;         case 1:  v.position = float4( 1, -1, 0, 1); v.color = float4(0, 1, 0, 1); break;   // green
;         case 2:  v.position = float4(-1,  1, 0, 1); v.color = float4(0, 0, 1, 1); break;   // blue
;         case 3:  v.position = float4( 1, -1, 0, 1); v.color = float4(1, 0, 0, 1); break;   // red
;         case 4:  v.position = float4( 1,  1, 0, 1); v.color = float4(0, 1, 0, 1); break;   // green
;         default: v.position = float4(-1,  1, 0, 1); v.color = float4(0, 0, 1, 1); break;   // blue: vertex 5, and every vid past it
;       }
;       return v;                      // ... and a colour varying beside each
;     }
;
; Hand-written, ours, MIT: nothing in it comes from Apple. Only the SHAPE is
; Apple's convention: the returned struct is spelled packed (<{ }>) and its
; fields carry one output node each, air.position for the first and
; air.vertex_output with the mangled varying name for the second, as
; QuartzCore's std_vert0_lpf spells them. The varying's name
; "generated(5colorDv4_f)" is what a by-name link would match to the fragment
; side; the slot is the order of appearance (VARYING_SLOT_VAR0 here,
; air_to_nir.c translate_output), and with one varying both sides land on VAR0
; without a link step.
;
; No buffer in either stage (the contract's first decision): both the position
; and the colour are literals chosen by icmp eq + select on the vertex id, the
; shape of tri_flat_vs. Red at 0 and 3, green at 1 and 4, blue at 2 and 5, so
; that a pixel's colour is its barycentric weights in the triangle that painted
; it: (bary_A, bary_B, bary_C, 1) for either triangle.
;
;   llvm-as tri_color_vs.ll -o tri_color_vs.bc
;   air2nir tri_color_vs.bc
;   air2nir --interface tri_color_vs.bc
;   ir3_compiler --chip-id 0x06030500 tri_color_vs.bc

source_filename = "tri_color_vs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define <{ <4 x float>, <4 x float> }> @tri_color_vs(i32 %vid) local_unnamed_addr {
  %c4 = icmp eq i32 %vid, 4
  %c3 = icmp eq i32 %vid, 3
  %c2 = icmp eq i32 %vid, 2
  %c1 = icmp eq i32 %vid, 1
  %c0 = icmp eq i32 %vid, 0
  ; the position, from vertex 4 down to vertex 0 over vertex 5's default
  %p4 = select i1 %c4, <4 x float> <float 1.000000e+00, float 1.000000e+00, float 0.000000e+00, float 1.000000e+00>, <4 x float> <float -1.000000e+00, float 1.000000e+00, float 0.000000e+00, float 1.000000e+00>
  %p3 = select i1 %c3, <4 x float> <float 1.000000e+00, float -1.000000e+00, float 0.000000e+00, float 1.000000e+00>, <4 x float> %p4
  %p2 = select i1 %c2, <4 x float> <float -1.000000e+00, float 1.000000e+00, float 0.000000e+00, float 1.000000e+00>, <4 x float> %p3
  %p1 = select i1 %c1, <4 x float> <float 1.000000e+00, float -1.000000e+00, float 0.000000e+00, float 1.000000e+00>, <4 x float> %p2
  %p0 = select i1 %c0, <4 x float> <float -1.000000e+00, float -1.000000e+00, float 0.000000e+00, float 1.000000e+00>, <4 x float> %p1
  ; the colour, the same way: green at 4, red at 3, blue at 2, green at 1, red at 0, blue by default
  %k4 = select i1 %c4, <4 x float> <float 0.000000e+00, float 1.000000e+00, float 0.000000e+00, float 1.000000e+00>, <4 x float> <float 0.000000e+00, float 0.000000e+00, float 1.000000e+00, float 1.000000e+00>
  %k3 = select i1 %c3, <4 x float> <float 1.000000e+00, float 0.000000e+00, float 0.000000e+00, float 1.000000e+00>, <4 x float> %k4
  %k2 = select i1 %c2, <4 x float> <float 0.000000e+00, float 0.000000e+00, float 1.000000e+00, float 1.000000e+00>, <4 x float> %k3
  %k1 = select i1 %c1, <4 x float> <float 0.000000e+00, float 1.000000e+00, float 0.000000e+00, float 1.000000e+00>, <4 x float> %k2
  %k0 = select i1 %c0, <4 x float> <float 1.000000e+00, float 0.000000e+00, float 0.000000e+00, float 1.000000e+00>, <4 x float> %k1
  %r0 = insertvalue <{ <4 x float>, <4 x float> }> undef, <4 x float> %p0, 0
  %r1 = insertvalue <{ <4 x float>, <4 x float> }> %r0, <4 x float> %k0, 1
  ret <{ <4 x float>, <4 x float> }> %r1
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.vertex = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @tri_color_vs, !3, !6}
!3 = !{!4, !5}
!4 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!5 = !{!"air.vertex_output", !"generated(5colorDv4_f)", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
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
        {0, 0x0d, 0, 0},
        {32, 0x11, 0, 0},
    },
    /* .numOutputs = */ 2,
    /* .numAttributes = */ 0,
    /* .vertexIdRegid = */ 0x00,
    /* .instanceIdRegid = */ 0xfc,
    /* .positionRegid = */ 0x0d,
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
