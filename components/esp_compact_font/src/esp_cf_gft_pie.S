/**
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

/*
 * RISC-V PIE 128-bit SIMD & IRAM-accelerated GFT1 tile-codebook decoder.
 *
 * Register safety note for ESP32-P4 PIE instructions:
 *   PIE instructions (esp.vld.128.ip, esp.vst.128.ip, esp.movi.32.a, esp.zero.q)
 *   only accept GPR operands in {s0, s1, a0..a5, s8..s11, t3..t6}.
 */
#include "soc/soc_caps.h"

#if SOC_CPU_HAS_PIE

    .section .iram1, "ax"
    .align  4

/* Pure RV32I signed min helper (avoids requiring Zbb extension on older toolchains) */
.macro min_s rd, rs1, rs2
    ble     \rs1, \rs2, 91f
    mv      \rd, \rs2
    j       92f
91:
    mv      \rd, \rs1
92:
.endm

/*
 * void esp_cf_gft_zero_a8_pie(uint8_t *dst, size_t n)
 * 4x-unrolled 128-bit PIE zeroing (64 bytes/iteration) for glyph A8 buffer.
 */
    .type   esp_cf_gft_zero_a8_pie, @function
    .global esp_cf_gft_zero_a8_pie
esp_cf_gft_zero_a8_pie:
    beqz    a1, .Lz_done
    li      t0, 16
    bltu    a1, t0, .Lz_tail_bytes
.Lz_align:
    andi    t1, a0, 15
    beqz    t1, .Lz_aligned
    sb      zero, 0(a0)
    addi    a0, a0, 1
    addi    a1, a1, -1
    bnez    a1, .Lz_align
    ret
.Lz_aligned:
    esp.zero.q  q7
    srli    t2, a1, 6               /* count of 64-byte chunks */
    beqz    t2, .Lz_16_check
.Lz_64_loop:
    esp.vst.128.ip  q7, a0, 16
    esp.vst.128.ip  q7, a0, 16
    esp.vst.128.ip  q7, a0, 16
    esp.vst.128.ip  q7, a0, 16
    addi    t2, t2, -1
    bnez    t2, .Lz_64_loop
    andi    a1, a1, 63
.Lz_16_check:
    srli    t2, a1, 4               /* remaining 16-byte chunks */
    beqz    t2, .Lz_rem_words
.Lz_16_loop:
    esp.vst.128.ip  q7, a0, 16
    addi    t2, t2, -1
    bnez    t2, .Lz_16_loop
    andi    a1, a1, 15
.Lz_rem_words:
    li      t0, 4
    bltu    a1, t0, .Lz_tail_bytes
.Lz_word_loop:
    sw      zero, 0(a0)
    addi    a0, a0, 4
    addi    a1, a1, -4
    bgeu    a1, t0, .Lz_word_loop
.Lz_tail_bytes:
    beqz    a1, .Lz_done
.Lz_byte_loop:
    sb      zero, 0(a0)
    addi    a0, a0, 1
    addi    a1, a1, -1
    bnez    a1, .Lz_byte_loop
.Lz_done:
    ret
    .size   esp_cf_gft_zero_a8_pie, .-esp_cf_gft_zero_a8_pie


/*
 * int esp_cf_gft_decode_4x4_pie(const gft_pie_ctx_t *ctx)
 *
 * Returns 0 on success, or -1 if a 13..15-bit Huffman code fails to match.
 *
 * Full IRAM + PIE 128-bit vector decoder for 4x4 tile GFT1 glyphs (1/2/4-bpp):
 *   - 4x-unrolled PIE 128-bit zeroing (64 B/iter)
 *   - Register-pinned 12-bit Huffman LUT + 32-bit LSB bitbuffer (zero stack spills!)
 *   - PIE 128-bit single-cycle tile load (esp.vld.128.ip q0) + interleaved lane stores
 *   - Inline zero-call, zero-spill ABOVE_RLE copy (16B PIE vector + 16B/4B word paths)
 *
 * gft_pie_ctx_t layout (32-bit RISC-V):
 *   0:  const uint8_t *src
 *   4:  uint8_t *dst
 *   8:  int w
 *   12: int h
 *   16: const gft_tile_a8_t *cb (16-byte aligned)
 *   20: const uint16_t *lut
 *   24: uint32_t K
 *   28: const uint16_t *first_code
 *   32: const uint16_t *first_sym
 *   36: const uint16_t *len_count
 *   40: const uint16_t *sym_sorted
 *   44: const uint32_t *pair_lut
 */
    .type   esp_cf_gft_decode_4x4_pie, @function
    .global esp_cf_gft_decode_4x4_pie
esp_cf_gft_decode_4x4_pie:
    addi    sp, sp, -64
    sw      ra, 60(sp)
    sw      s0, 56(sp)
    sw      s1, 52(sp)
    sw      s2, 48(sp)
    sw      s3, 44(sp)
    sw      s4, 40(sp)
    sw      s5, 36(sp)
    sw      s6, 32(sp)
    sw      s7, 28(sp)
    sw      s8, 24(sp)
    sw      s9, 20(sp)
    sw      s10, 16(sp)
    sw      s11, 12(sp)

    mv      s11, a0                 /* s11 = ctx */

    /* 1. Inlined 4x-unrolled PIE 128-bit zeroing of dst (w * h bytes, zero call overhead!) */
    lw      a0, 4(s11)              /* dst */
    lw      s6, 8(s11)              /* s6 = w */
    lw      s9, 12(s11)             /* s9 = h (rem_h) */
    mul     a1, s6, s9              /* need = w * h */
    sw      a0, 8(sp)               /* save dst base for ty==0 check */
    mv      s8, a0                  /* s8 = row_base = dst */
    esp.zero.q  q7
    li      t0, 16
    bltu    a1, t0, .Liz_tail_b
.Liz_align:
    andi    t1, a0, 15
    beqz    t1, .Liz_aligned
    sb      zero, 0(a0)
    addi    a0, a0, 1
    addi    a1, a1, -1
    bnez    a1, .Liz_align
    j       .Liz_done
.Liz_aligned:
    srli    t2, a1, 6
    beqz    t2, .Liz_16_chk
.Liz_64:
    esp.vst.128.ip  q7, a0, 16
    esp.vst.128.ip  q7, a0, 16
    esp.vst.128.ip  q7, a0, 16
    esp.vst.128.ip  q7, a0, 16
    addi    t2, t2, -1
    bnez    t2, .Liz_64
    andi    a1, a1, 63
.Liz_16_chk:
    srli    t2, a1, 4
    beqz    t2, .Liz_w4_chk
.Liz_16:
    esp.vst.128.ip  q7, a0, 16
    addi    t2, t2, -1
    bnez    t2, .Liz_16
    andi    a1, a1, 15
.Liz_w4_chk:
    li      t0, 4
    bltu    a1, t0, .Liz_tail_b
.Liz_w4:
    sw      zero, 0(a0)
    addi    a0, a0, 4
    addi    a1, a1, -4
    bgeu    a1, t0, .Liz_w4
.Liz_tail_b:
    beqz    a1, .Liz_done
.Liz_b:
    sb      zero, 0(a0)
    addi    a0, a0, 1
    addi    a1, a1, -1
    bnez    a1, .Liz_b
.Liz_done:

    /* 2. Load hot decoder state into pinned registers */
    lw      s0, 0(s11)              /* s0 = src */
    lw      s4, 16(s11)             /* s4 = cb (16B aligned) */
    lw      s3, 20(s11)             /* s3 = lut */
    lw      s5, 24(s11)             /* s5 = K */
    addi    t6, s5, 8               /* t6 = K + 8 */
    addi    s7, s6, 3
    srli    s7, s7, 2               /* s7 = bw = (w + 3) >> 2 */

    /* Prime 32-bit LSB bitbuffer (unaligned-safe on ESP32-P4) */
    lw      s1, 0(s0)               /* s1 = bitbuf */
    addi    s0, s0, 4
    li      s2, 32                  /* s2 = bitcnt */

    /* Band loop: while (rem_h > 0) */
.Lband_loop:
    li      s10, 0                  /* s10 = tx = 0 */

.Ltile_loop:
    /* Refill 16 bits when bitcnt < 16 */
    li      t0, 16
    bge     s2, t0, .Ldec_lut
    lhu     t1, 0(s0)
    addi    s0, s0, 2
    sll     t1, t1, s2
    or      s1, s1, t1
    addi    s2, s2, 16

.Ldec_lut:
    slli    a0, s1, 20              /* isolate bottom 12 bits */
    srli    a0, a0, 19              /* * 2 bytes for uint16_t */
    add     a0, a0, s3
    lhu     a1, 0(a0)               /* entry = lut[bitbuf & 0xFFF] */
    /* Hide lhu load-use latency by precomputing x0, rem_w, p0 in parallel! */
    slli    a3, s10, 2              /* x0 = tx << 2 */
    sub     t0, s6, a3              /* rem_w = w - x0 */
    add     a4, s8, a3              /* p0 = row_base + x0 */
    beqz    a1, .Lslow_huff
    andi    t1, a1, 15              /* len */
    srl     s1, s1, t1              /* bitbuf >>= len */
    sub     s2, s2, t1              /* bitcnt -= len */
    srli    a1, a1, 4               /* sym */

.Lhave_sym:
    bgeu    a1, s5, .Lrle_branch

    /* ---- Literal 4x4 tile (sym < K) ---- */
    slli    a2, a1, 4               /* sym * 16 */
    add     a2, a2, s4              /* a2 = &cb[sym] (16B aligned, PIE-valid!) */
    li      t1, 4
    blt     t0, t1, .Ltile_partial
    blt     s9, t1, .Ltile_partial

    /* Fast full 4x4 tile: 1x PIE 128-bit load + interleaved lane extract & 4x sw! */
    esp.vld.128.ip  q0, a2, 0
    add     a5, a4, s6              /* p1 = p0 + w */
    add     a0, a5, s6              /* p2 = p1 + w */
    esp.movi.32.a   q0, t3, 0       /* row 0 */
    esp.movi.32.a   q0, t4, 1       /* row 1 */
    add     a1, a0, s6              /* p3 = p2 + w */
    esp.movi.32.a   q0, t5, 2       /* row 2 */
    esp.movi.32.a   q0, a3, 3       /* row 3 */
    sw      t3, 0(a4)
    sw      t4, 0(a5)
    sw      t5, 0(a0)
    sw      a3, 0(a1)
    addi    s10, s10, 1
    blt     s10, s7, .Ltile_loop
    j       .Lnext_band

.Ltile_partial:
    /* Partial right/bottom edge tile: cw = min(rem_w, 4), ch = min(rem_h, 4) */
    min_s   t0, t0, t1              /* cw */
    min_s   t2, s9, t1              /* ch */
    add     a4, s8, a3              /* dst row ptr */
.Ltp_row:
    mv      a0, a4
    mv      a1, a2
    mv      t3, t0
.Ltp_col:
    lbu     t4, 0(a1)
    sb      t4, 0(a0)
    addi    a1, a1, 1
    addi    a0, a0, 1
    addi    t3, t3, -1
    bnez    t3, .Ltp_col
    addi    a2, a2, 4
    add     a4, a4, s6
    addi    t2, t2, -1
    bnez    t2, .Ltp_row
    addi    s10, s10, 1
    blt     s10, s7, .Ltile_loop
    j       .Lnext_band

    /* ---- ZERO_RLE (K <= sym < K+8) & ABOVE_RLE (sym >= K+8) ---- */
.Lrle_branch:
    bgeu    a1, t6, .Labove_rle
    /* ZERO_RLE: dst is already zeroed, just advance tx! */
    sub     a1, a1, s5
    addi    a1, a1, 1
    add     s10, s10, a1
    blt     s10, s7, .Ltile_loop
    j       .Lnext_band

.Labove_rle:
    addi    t1, t6, 8               /* K + 16 */
    bgeu    a1, t1, .Lpair_tile
    sub     a1, a1, t6
    addi    a1, a1, 1               /* run = sym - (K + 8) + 1 */
    sub     t0, s7, s10             /* bw - tx */
    min_s   a1, a1, t0              /* clamp run */
    lw      t1, 8(sp)               /* dst base */
    beq     s8, t1, .Labove_done    /* ty == 0 -> nothing above */
    blez    a1, .Labove_done

    slli    a3, s10, 2              /* x0 = tx << 2 */
    slli    t0, a1, 2               /* copy_w = run << 2 */
    sub     t1, s6, a3              /* w - x0 */
    min_s   t0, t0, t1              /* copy_w = min(run*4, w - x0) */
    blez    t0, .Labove_done

    add     a4, s8, a3              /* dst_p = row_base + x0 */
    slli    t2, s6, 2               /* 4 * w */
    sub     a5, a4, t2              /* src_p = dst_p - 4 * w */

    li      t1, 4
    blt     s9, t1, .Labove_gen     /* bottom partial band -> general ch loop */

    /* Fast full 4-row ABOVE_RLE paths! */
    beq     t0, t1, .Labove_w4
    li      t2, 8
    beq     t0, t2, .Labove_w8

.Labove_gen:
    min_s   t2, s9, t1              /* ch = min(rem_h, 4) */
.Labove_row_loop:
    mv      a0, a4                  /* d */
    mv      a2, a5                  /* s */
    mv      t3, t0                  /* rem bytes */
    li      t1, 16
    blt     t3, t1, .Lab_w4_check
    /* If both s and d are 16-byte aligned, use PIE 128-bit vector copy! */
    or      t4, a0, a2
    andi    t4, t4, 15
    bnez    t4, .Lab_unaligned_16
.Lab_pie_16:
    esp.vld.128.ip  q0, a2, 16
    esp.vst.128.ip  q0, a0, 16
    addi    t3, t3, -16
    bge     t3, t1, .Lab_pie_16
    j       .Lab_w4_check
.Lab_unaligned_16:
    lw      t4, 0(a2)
    lw      t5, 4(a2)
    lw      a3, 8(a2)
    lw      a6, 12(a2)
    sw      t4, 0(a0)
    sw      t5, 4(a0)
    sw      a3, 8(a0)
    sw      a6, 12(a0)
    addi    a2, a2, 16
    addi    a0, a0, 16
    addi    t3, t3, -16
    bge     t3, t1, .Lab_unaligned_16
.Lab_w4_check:
    li      t1, 4
    blt     t3, t1, .Lab_bytes
.Lab_w4_loop:
    lw      t4, 0(a2)
    sw      t4, 0(a0)
    addi    a2, a2, 4
    addi    a0, a0, 4
    addi    t3, t3, -4
    bge     t3, t1, .Lab_w4_loop
.Lab_bytes:
    beqz    t3, .Lab_row_next
.Lab_b_loop:
    lbu     t4, 0(a2)
    sb      t4, 0(a0)
    addi    a2, a2, 1
    addi    a0, a0, 1
    addi    t3, t3, -1
    bnez    t3, .Lab_b_loop
.Lab_row_next:
    add     a4, a4, s6
    add     a5, a5, s6
    addi    t2, t2, -1
    bnez    t2, .Labove_row_loop
    j       .Labove_done

.Labove_w4:
    /* Ultra-fast 4x4 single-tile ABOVE copy (8 cycles!) */
    add     a0, a5, s6
    add     a2, a4, s6
    lw      t3, 0(a5)
    lw      t4, 0(a0)
    add     a5, a0, s6
    add     a3, a2, s6
    sw      t3, 0(a4)
    sw      t4, 0(a2)
    lw      t5, 0(a5)
    add     a5, a5, s6
    add     a4, a3, s6
    lw      t3, 0(a5)
    sw      t5, 0(a3)
    sw      t3, 0(a4)
    j       .Labove_done

.Labove_w8:
    /* Ultra-fast 8x4 two-tile ABOVE copy (16 cycles!) */
    lw      t3, 0(a5)
    lw      t4, 4(a5)
    add     a0, a5, s6
    add     a2, a4, s6
    sw      t3, 0(a4)
    sw      t4, 4(a4)
    lw      t3, 0(a0)
    lw      t4, 4(a0)
    add     a5, a0, s6
    add     a3, a2, s6
    sw      t3, 0(a2)
    sw      t4, 4(a2)
    lw      t3, 0(a5)
    lw      t4, 4(a5)
    add     a5, a5, s6
    add     a4, a3, s6
    sw      t3, 0(a3)
    sw      t4, 4(a3)
    lw      t3, 0(a5)
    lw      t4, 4(a5)
    sw      t3, 0(a4)
    sw      t4, 4(a4)

.Labove_done:
    add     s10, s10, a1
    blt     s10, s7, .Ltile_loop
    j       .Lnext_band

    /* ---- Horizontal 4x4 Tile Pair Super-Symbol (sym >= K + 16, lossless 8x4!) ---- */
.Lpair_tile:
    sub     a1, a1, t1              /* pair_idx = sym - (K + 16) */
    lw      a2, 44(s11)             /* pair_lut */
    slli    a1, a1, 2
    add     a2, a2, a1
    lw      a1, 0(a2)               /* lr = left | (right << 16) */
    srli    t2, a1, 16              /* right_tid */
    slli    a1, a1, 16
    srli    a1, a1, 16              /* left_tid (zero-extended 16-bit) */
    slli    a2, a1, 4
    add     a2, a2, s4              /* left_ptr (16B aligned, PIE-valid!) */
    slli    t5, t2, 4
    add     t5, t5, s4              /* right_ptr (16B aligned, PIE-valid!) */
    /* t0 = rem_w = w - x0, a4 = row_base + x0 already precomputed! */
    li      t1, 8
    blt     t0, t1, .Lpair_partial
    li      t1, 4
    blt     s9, t1, .Lpair_partial

    /* Fast full 8x4 pair: 2x PIE 128-bit tile loads -> 32 pixels from ONE Huffman symbol! */
    esp.vld.128.ip  q0, a2, 0       /* left 4x4 tile */
    esp.vld.128.ip  q1, t5, 0       /* right 4x4 tile */
    add     a5, a4, s6              /* p1 */
    add     a0, a5, s6              /* p2 */
    add     a1, a0, s6              /* p3 */
    esp.movi.32.a   q0, t3, 0
    esp.movi.32.a   q1, t4, 0
    sw      t3, 0(a4)
    sw      t4, 4(a4)
    esp.movi.32.a   q0, t3, 1
    esp.movi.32.a   q1, t4, 1
    sw      t3, 0(a5)
    sw      t4, 4(a5)
    esp.movi.32.a   q0, t3, 2
    esp.movi.32.a   q1, t4, 2
    sw      t3, 0(a0)
    sw      t4, 4(a0)
    esp.movi.32.a   q0, t3, 3
    esp.movi.32.a   q1, t4, 3
    sw      t3, 0(a1)
    sw      t4, 4(a1)
    addi    s10, s10, 2
    blt     s10, s7, .Ltile_loop
    j       .Lnext_band

.Lpair_partial:
    /* Partial edge 8x4 pair: copy left min(rem_w,4) and right min(rem_w-4,4) x min(rem_h,4) */
    li      t1, 4
    min_s   t2, s9, t1              /* ch = min(rem_h, 4) */
    min_s   a3, t0, t1              /* cwL = min(rem_w, 4) */
    addi    a5, t0, -4              /* rem_w - 4 */
    min_s   a5, a5, t1              /* cwR = min(rem_w - 4, 4) */
.Lpp_row:
    mv      a0, a4
    mv      a1, a2
    mv      t3, a3
.Lpp_colL:
    lbu     t4, 0(a1)
    sb      t4, 0(a0)
    addi    a1, a1, 1
    addi    a0, a0, 1
    addi    t3, t3, -1
    bnez    t3, .Lpp_colL
    blez    a5, .Lpp_next
    addi    a0, a4, 4
    mv      a1, t5
    mv      t3, a5
.Lpp_colR:
    lbu     t4, 0(a1)
    sb      t4, 0(a0)
    addi    a1, a1, 1
    addi    a0, a0, 1
    addi    t3, t3, -1
    bnez    t3, .Lpp_colR
.Lpp_next:
    addi    a2, a2, 4
    addi    t5, t5, 4
    add     a4, a4, s6
    addi    t2, t2, -1
    bnez    t2, .Lpp_row
    addi    s10, s10, 2
    blt     s10, s7, .Ltile_loop

.Lnext_band:
    addi    s9, s9, -4
    blez    s9, .Lexit
    slli    t0, s6, 2               /* 4 * w */
    add     s8, s8, t0              /* row_base += 4 * w */
    j       .Lband_loop

    /* ---- Cold canonical slow Huffman fallback for 13..15-bit codes ---- */
.Lslow_huff:
    li      t0, 0                   /* c = 0 */
    li      t1, 1                   /* l = 1 */
    lw      a2, 28(s11)             /* first_code */
    lw      a3, 36(s11)             /* len_count */
    li      t5, 12
    li      a6, 15
.Lslow_loop:
    andi    t2, s1, 1
    slli    t0, t0, 1
    or      t0, t0, t2
    srli    s1, s1, 1
    addi    s2, s2, -1
    ble     t1, t5, .Lslow_next
    slli    t3, t1, 1               /* l * 2 */
    add     t4, a2, t3
    lhu     a4, 0(t4)               /* fc = first_code[l] */
    add     t4, a3, t3
    lhu     a5, 0(t4)               /* cnt = len_count[l] */
    bltu    t0, a4, .Lslow_next
    sub     t4, t0, a4              /* c - fc */
    bgeu    t4, a5, .Lslow_next
    lw      a0, 32(s11)             /* first_sym */
    add     a0, a0, t3
    lhu     a0, 0(a0)               /* first_sym[l] */
    add     a0, a0, t4
    slli    a0, a0, 1
    lw      a1, 40(s11)             /* sym_sorted */
    add     a1, a1, a0
    lhu     a1, 0(a1)               /* sym */
    j       .Lslow_done
.Lslow_next:
    addi    t1, t1, 1
    ble     t1, a6, .Lslow_loop
    li      a0, -1                  /* unmatched 13..15-bit code */
    j       .Lrestore
.Lslow_done:
    slli    a3, s10, 2              /* restore x0, rem_w, p0 after slow path */
    sub     t0, s6, a3
    add     a4, s8, a3
    j       .Lhave_sym

.Lexit:
    li      a0, 0
.Lrestore:
    lw      ra, 60(sp)
    lw      s0, 56(sp)
    lw      s1, 52(sp)
    lw      s2, 48(sp)
    lw      s3, 44(sp)
    lw      s4, 40(sp)
    lw      s5, 36(sp)
    lw      s6, 32(sp)
    lw      s7, 28(sp)
    lw      s8, 24(sp)
    lw      s9, 20(sp)
    lw      s10, 16(sp)
    lw      s11, 12(sp)
    addi    sp, sp, 64
    ret
    .size   esp_cf_gft_decode_4x4_pie, .-esp_cf_gft_decode_4x4_pie

#endif /* SOC_CPU_HAS_PIE */
