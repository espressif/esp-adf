/**
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

/*
 * True 128-bit RISC-V PIE SIMD RGB565 span blender (.iram1) for ESP32-P4.
 *
 * Processes 8 RGB565 pixels (16 bytes) per iteration:
 *   1. Aligns dst to 16 bytes (peels 0..7 leading pixels).
 *   2. Fast 8-pixel alpha test via two 32-bit loads:
 *      - all 0x00: skip 8 pixels in 3 cycles (ZERO PSRAM read/write!)
 *      - all 0xFF: 1-cycle 128-bit burst store esp.vst.128.ip (ZERO PSRAM read!)
 *   3. Mixed 8-pixel edge chunk: TRUE 128-bit PIE SIMD parallel R5/G6/B5 blend
 *      with SAR=0, bit-exact match to C 5-bit alpha blend ((a+4)>>3).
 */
#include "soc/soc_caps.h"

#if SOC_CPU_HAS_PIE

    .section .rodata
    .align  4
pie_rgb565_consts:
    .hword  4, 4, 4, 4, 4, 4, 4, 4              /* +0:  c4   */
    .hword  3, 3, 3, 3, 3, 3, 3, 3              /* +16: c3   */
    .hword  5, 5, 5, 5, 5, 5, 5, 5              /* +32: c5   */
    .hword  11, 11, 11, 11, 11, 11, 11, 11      /* +48: c11  */
    .hword  31, 31, 31, 31, 31, 31, 31, 31      /* +64: c31  */
    .hword  63, 63, 63, 63, 63, 63, 63, 63      /* +80: c63  */
    .hword  2048, 2048, 2048, 2048, 2048, 2048, 2048, 2048 /* +96: c2048 */
    .hword  32, 32, 32, 32, 32, 32, 32, 32      /* +112: c32 */

    .section .iram1, "ax"
    .align  4

/*
 * void esp_cf_blend_rgb565_asm(uint16_t *row, int x, const uint8_t *alpha,
 *                             int w, uint16_t color)
 *   a0 = row (uint16_t *)
 *   a1 = x
 *   a2 = alpha (const uint8_t *)
 *   a3 = w
 *   a4 = color (uint16_t)
 */
    .type   esp_cf_blend_rgb565_asm, @function
    .global esp_cf_blend_rgb565_asm
esp_cf_blend_rgb565_asm:
    blez    a3, .Ldone
    slli    t0, a1, 1
    add     a0, a0, t0          /* a0 = dst = row + x */

    /* Hoist scalar blend constants once per row:
     *   a5 = 0x07E0F81F
     *   a6 = fg2  = color | (color << 16)
     *   a7 = fg32 = fg2 & 0x07E0F81F
     *   t6 = -1   = 0xFFFFFFFF
     */
    li      a5, 0x07E0F81F
    slli    t0, a4, 16
    or      a6, a4, t0
    and     a7, a6, a5
    li      t6, -1

    /* If w < 8, go straight to scalar loop */
    li      t0, 8
    blt     a3, t0, .Ltail_loop

    /* Peel 0..7 leading pixels until dst (a0) is 16-byte aligned */
.Lalign_loop:
    andi    t0, a0, 15
    beqz    t0, .Lpie_setup
    lbu     t2, 0(a2)
    beqz    t2, .Lalign_next
    addi    t2, t2, 4
    srli    t2, t2, 3
    beqz    t2, .Lalign_next
    li      t3, 32
    bge     t2, t3, .Lalign_opaque
    lhu     t4, 0(a0)
    slli    t5, t4, 16
    or      t4, t4, t5
    and     t4, t4, a5
    sub     t3, t3, t2
    mul     t2, a7, t2
    mul     t4, t4, t3
    add     t2, t2, t4
    srli    t2, t2, 5
    and     t2, t2, a5
    srli    t4, t2, 16
    or      t2, t2, t4
    sh      t2, 0(a0)
    j       .Lalign_next
.Lalign_opaque:
    sh      a4, 0(a0)
.Lalign_next:
    addi    a0, a0, 2
    addi    a2, a2, 1
    addi    a3, a3, -1
    li      t0, 8
    blt     a3, t0, .Ltail_check
    j       .Lalign_loop

.Lpie_setup:
    /* Allocate 64-byte 16B-aligned stack frame for alpha scratch + fg channel vectors */
    addi    sp, sp, -64
    li      a1, 0
    esp.movx.w.sar a1           /* SAR = 0 for entire PIE loop */

    /* Broadcast color -> q6 (opaque burst), fr5 -> 16(sp), fg6 -> 32(sp), fb5 -> 48(sp) */
    sh      a4, 8(sp)
    addi    t4, sp, 8
    esp.vldbc.16.ip q6, t4, 0   /* q6 = [color] x 8 */

    srli    t0, a4, 11
    sh      t0, 8(sp)
    esp.vldbc.16.ip q0, t4, 0
    addi    t5, sp, 16
    esp.vst.128.ip  q0, t5, 16  /* 16(sp) = [fr5] x 8 */

    srli    t0, a4, 5
    andi    t0, t0, 63
    sh      t0, 8(sp)
    esp.vldbc.16.ip q0, t4, 0
    esp.vst.128.ip  q0, t5, 16  /* 32(sp) = [fg6] x 8 */

    andi    t0, a4, 31
    sh      t0, 8(sp)
    esp.vldbc.16.ip q0, t4, 0
    esp.vst.128.ip  q0, t5, 0   /* 48(sp) = [fb5] x 8 */

    la      a1, pie_rgb565_consts
    addi    t4, a1, 112
    esp.vld.128.ip  q5, t4, 0   /* q5 = [32] x 8 */

.Lpie8_loop:
    lw      t0, 0(a2)
    lw      t1, 4(a2)
    or      t2, t0, t1
    beqz    t2, .Lpie8_skip     /* 8x transparent: ZERO PSRAM touch! */
    and     t2, t0, t1
    beq     t2, t6, .Lpie8_solid /* 8x opaque: 1-cycle 128-bit burst store! */

    /* Mixed 8-pixel edge chunk: 128-bit PIE SIMD parallel RGB565 blend */
    sw      t0, 0(sp)
    sw      t1, 4(sp)
    mv      t4, sp
    esp.vld.l.64.ip q0, t4, 0   /* q0.u8[0..7] = alpha[0..7] */
    esp.zero.q      q1
    esp.vzip.8      q0, q1      /* q0.u16[0..7] = alpha[0..7] */

    mv      t4, a1              /* pie_rgb565_consts */
    esp.vld.128.ip  q2, t4, 16  /* q2 = [4]x8 */
    esp.vadd.u16    q0, q0, q2  /* a + 4 */
    esp.vld.128.ip  q2, t4, 16  /* q2 = [3]x8 */
    esp.vsrd.16     q0, q0, q2  /* q0 = a5 = (a + 4) >> 3 in 0..32 */
    esp.vsub.u16    q1, q5, q0  /* q1 = ia5 = 32 - a5 in 0..32 */

    /* Load 8 RGB565 destination pixels (16B aligned) */
    mv      t5, a0
    esp.vld.128.ip  q2, t5, 0   /* q2 = dst[0..7] */

    /* B5 channel -> q3 */
    addi    t4, a1, 64
    esp.vld.128.ip  q4, t4, 0   /* q4 = [31]x8 */
    esp.andq        q3, q2, q4  /* db5 */
    esp.vmul.u16    q3, q3, q1  /* db5 * ia5 */
    addi    t4, sp, 48
    esp.vld.128.ip  q4, t4, 0   /* fb5 */
    esp.vmul.u16    q4, q4, q0  /* fb5 * a5 */
    esp.vadd.u16    q3, q3, q4
    addi    t4, a1, 32
    esp.vld.128.ip  q7, t4, 0   /* q7 = [5]x8 */
    esp.vsrd.16     q3, q3, q7  /* q3 = out_b5 */

    /* G6 channel -> q4, OR into q3 */
    esp.vsrd.16     q4, q2, q7  /* dst >> 5 */
    addi    t4, a1, 80
    esp.vld.128.ip  q7, t4, 0   /* q7 = [63]x8 */
    esp.andq        q4, q4, q7  /* dg6 */
    esp.vmul.u16    q4, q4, q1  /* dg6 * ia5 */
    addi    t4, sp, 32
    esp.vld.128.ip  q7, t4, 0   /* fg6 */
    esp.vmul.u16    q7, q7, q0  /* fg6 * a5 */
    esp.vadd.u16    q4, q4, q7
    addi    t4, a1, 32
    esp.vld.128.ip  q7, t4, 0   /* q7 = [5]x8 */
    esp.vsrd.16     q4, q4, q7  /* out_g6 */
    esp.vmul.u16    q4, q4, q5  /* out_g6 << 5 */
    esp.orq         q3, q3, q4  /* q3 = (out_g6 << 5) | out_b5 */

    /* R5 channel -> q2, OR into q3 */
    addi    t4, a1, 48
    esp.vld.128.ip  q4, t4, 0   /* q4 = [11]x8 */
    esp.vsrd.16     q2, q2, q4  /* arithmetic shift right by 11 */
    addi    t4, a1, 64
    esp.vld.128.ip  q4, t4, 0   /* q4 = [31]x8 */
    esp.andq        q2, q2, q4  /* mask off sign-extension bits -> dr5 in 0..31 */
    esp.vmul.u16    q2, q2, q1  /* dr5 * ia5 */
    addi    t4, sp, 16
    esp.vld.128.ip  q4, t4, 0   /* fr5 */
    esp.vmul.u16    q4, q4, q0  /* fr5 * a5 */
    esp.vadd.u16    q2, q2, q4
    esp.vsrd.16     q2, q2, q7  /* out_r5 (q7 still = [5]x8) */
    addi    t4, a1, 96
    esp.vld.128.ip  q4, t4, 0   /* q4 = [2048]x8 */
    esp.vmul.u16    q2, q2, q4  /* out_r5 << 11 */
    esp.orq         q3, q3, q2  /* q3 = final 8x RGB565 */

    esp.vst.128.ip  q3, a0, 16  /* Store 8 pixels (16B aligned), a0 += 16 */
    addi    a2, a2, 8
    addi    a3, a3, -8
    li      t0, 8
    bge     a3, t0, .Lpie8_loop
    j       .Lpie_exit

.Lpie8_solid:
    esp.vst.128.ip  q6, a0, 16
    addi    a2, a2, 8
    addi    a3, a3, -8
    li      t0, 8
    bge     a3, t0, .Lpie8_loop
    j       .Lpie_exit

.Lpie8_skip:
    addi    a0, a0, 16
    addi    a2, a2, 8
    addi    a3, a3, -8
    li      t0, 8
    bge     a3, t0, .Lpie8_loop

.Lpie_exit:
    addi    sp, sp, 64

.Ltail_check:
    blez    a3, .Ldone
.Ltail_loop:
    lbu     t2, 0(a2)
    beqz    t2, .Ltail_next
    addi    t2, t2, 4
    srli    t2, t2, 3
    beqz    t2, .Ltail_next
    li      t3, 32
    bge     t2, t3, .Ltail_opaque
    lhu     t4, 0(a0)
    slli    t5, t4, 16
    or      t4, t4, t5
    and     t4, t4, a5
    sub     t3, t3, t2
    mul     t2, a7, t2
    mul     t4, t4, t3
    add     t2, t2, t4
    srli    t2, t2, 5
    and     t2, t2, a5
    srli    t4, t2, 16
    or      t2, t2, t4
    sh      t2, 0(a0)
    j       .Ltail_next
.Ltail_opaque:
    sh      a4, 0(a0)
.Ltail_next:
    addi    a0, a0, 2
    addi    a2, a2, 1
    addi    a3, a3, -1
    bgtz    a3, .Ltail_loop

.Ldone:
    ret
    .size   esp_cf_blend_rgb565_asm, .-esp_cf_blend_rgb565_asm

#endif /* SOC_CPU_HAS_PIE */
