#!/usr/bin/env python3
"""Build a GFT1 tile-codebook font atlas (1/2/4-bpp, 4x4 or 2x4 tiles, RLE + Huffman).

Usage:
  python3 components/esp_compact_font/tools/mk_gft.py --font cut.otf --cps cps.txt --px 36 --bpp 2 -o gft_2bpp.gft
"""
from __future__ import annotations

import argparse
import heapq
import struct
import subprocess
import sys
import tempfile
from collections import Counter
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from raster import EXTRA, ensure_raster, gb2312_codepoints, parse_ra8  # noqa: E402

GFT_MAGIC = 0x31544647  # 'GFT1'
GFT_FLAG_2X4 = 2
GFT_FLAG_PAIRS = 4
GFT_FLAG_BLK_LEFT = 8


def build_limited_huffman_lens(counts: dict[int, int], num_syms: int, max_len: int = 15) -> list[int]:
    """Build canonical Huffman code lengths bounded to <= max_len bits."""
    active = [(freq, sym) for sym, freq in counts.items() if freq > 0]
    lens = [0] * num_syms
    if not active:
        lens[0] = 1
        return lens
    if len(active) == 1:
        lens[active[0][1]] = 1
        return lens

    # Standard Huffman tree, then clamp & Kraft-rebalance if depth > max_len
    heap = [[freq, sym, None, None] for freq, sym in active]
    heapq.heapify(heap)
    next_id = num_syms
    while len(heap) > 1:
        a = heapq.heappop(heap)
        b = heapq.heappop(heap)
        heapq.heappush(heap, [a[0] + b[0], next_id, a, b])
        next_id += 1

    raw_lens: dict[int, int] = {}

    def walk(node, depth: int) -> None:
        if node[2] is None and node[3] is None:
            raw_lens[node[1]] = max(1, depth)
            return
        walk(node[2], depth + 1)
        walk(node[3], depth + 1)

    walk(heap[0], 0)

    if max(raw_lens.values()) <= max_len:
        for sym, l in raw_lens.items():
            lens[sym] = l
        return lens

    # Clamp lengths > max_len and rebalance Kraft sum <= (1 << max_len)
    syms_by_freq = sorted(active, key=lambda x: (-x[0], x[1]))
    cur_lens = {sym: min(max_len, raw_lens[sym]) for _, sym in syms_by_freq}
    target = 1 << max_len
    kraft = sum(1 << (max_len - l) for l in cur_lens.values())

    # Increase lengths of least-frequent symbols with l < max_len until kraft <= target
    while kraft > target:
        for _, sym in reversed(syms_by_freq):
            if cur_lens[sym] < max_len:
                old_l = cur_lens[sym]
                cur_lens[sym] = old_l + 1
                kraft -= 1 << (max_len - old_l - 1)
                if kraft <= target:
                    break

    # Tighten lengths of most-frequent symbols if slack remains
    for _, sym in syms_by_freq:
        while cur_lens[sym] > 1:
            l = cur_lens[sym]
            add = 1 << (max_len - l)
            if kraft + add <= target:
                cur_lens[sym] = l - 1
                kraft += add
            else:
                break

    for sym, l in cur_lens.items():
        lens[sym] = l
    return lens


def assign_lsb_codes(lens: list[int]) -> dict[int, tuple[int, int]]:
    """Assign LSB-first bit-reversed canonical Huffman codes matching esp_cf_gft.c."""
    len_count = [0] * 16
    for l in lens:
        if 0 < l <= 15:
            len_count[l] += 1
    first_code = [0] * 16
    code = 0
    for l in range(1, 16):
        first_code[l] = code
        code = (code + len_count[l]) << 1

    next_code = list(first_code)
    codes: dict[int, tuple[int, int]] = {}
    for sym, l in enumerate(lens):
        if 0 < l <= 15:
            c = next_code[l]
            next_code[l] += 1
            rc = 0
            for b in range(l):
                if (c >> (l - 1 - b)) & 1:
                    rc |= 1 << b
            codes[sym] = (rc, l)
    return codes


def write_gft(out_path: Path, px: int, ents: list, bpp: int = 2,
              K: int = 512, tile_2x4: bool = False, kmeans_iters: int = 8,
              max_pairs: int = 512) -> None:
    if bpp not in (1, 2, 4):
        raise ValueError(f'Unsupported bpp: {bpp}')
    if K < 16 or K > 1040:
        raise ValueError(f'K must be in 16..1040, got {K}')

    ents = sorted(ents, key=lambda e: e[0])
    maxv = (1 << bpp) - 1
    tw = 2 if (tile_2x4 and bpp == 4) else 4
    th = 4
    dim = tw * th

    ascent = 0
    descent = 0
    min_left = 127
    max_top = -128
    any_ink = False

    for _cp, _adv, left, top, w, h, _alpha in ents:
        if w > 0 and h > 0:
            if not any_ink or top > ascent:
                ascent = top
            if not any_ink or (top - h) < descent:
                descent = top - h
            if left < min_left:
                min_left = left
            if top > max_top:
                max_top = top
            any_ink = True

    if not any_ink:
        min_left = 0
        max_top = 0

    # Extract quantized tiles per glyph
    glyph_grids = []
    unique_counter: Counter[bytes] = Counter()

    for cp, adv, left, top, w, h, alpha in ents:
        if w == 0 or h == 0:
            glyph_grids.append((cp, adv, left, top, 0, 0, None))
            continue
        arr = np.frombuffer(alpha, dtype=np.uint8).reshape((h, w))
        q = np.minimum((arr.astype(np.uint16) * (1 << bpp)) >> 8, maxv).astype(np.uint8)
        bw = (w + tw - 1) // tw
        bh = (h + th - 1) // th
        pw, ph = bw * tw, bh * th
        if pw != w or ph != h:
            pad = np.zeros((ph, pw), dtype=np.uint8)
            pad[:h, :w] = q
            q = pad
        tiles = q.reshape(bh, th, bw, tw).transpose(0, 2, 1, 3).reshape(bh, bw, dim)
        glyph_grids.append((cp, adv, left, top, w, h, tiles))

        zero_bytes = b'\x00' * dim
        for ty in range(bh):
            for tx in range(bw):
                tb = tiles[ty, tx].tobytes()
                if tb == zero_bytes:
                    continue
                if ty > 0 and tb == tiles[ty - 1, tx].tobytes():
                    continue
                unique_counter[tb] += 1

    # Build codebook of size <= K using weighted k-means on unique non-zero tiles
    most_common = unique_counter.most_common()
    if len(most_common) == 0:
        codebook = np.zeros((16, dim), dtype=np.uint8)
        K_actual = 16
        tile_to_idx = {}
    elif len(most_common) <= K:
        K_actual = len(most_common)
        codebook = np.array([ np.frombuffer(tb, dtype=np.uint8) for tb, _ in most_common ], dtype=np.uint8)
        tile_to_idx = {tb: i for i, (tb, _) in enumerate(most_common)}
    else:
        K_actual = K
        uniq_arr = np.array([np.frombuffer(tb, dtype=np.uint8) for tb, _ in most_common], dtype=np.float32)
        weights = np.array([cnt for _, cnt in most_common], dtype=np.float32)
        # Initialize centroids with top K/2 frequent + strided coverage of tail
        half = K // 2
        tail_idx = np.linspace(half, len(uniq_arr) - 1, K - half, dtype=np.int32)
        init_idx = np.concatenate([np.arange(half, dtype=np.int32), tail_idx])
        centroids = uniq_arr[init_idx].copy()

        # Mini-batched / chunked exact L2 nearest neighbor in numpy
        chunk = 4096
        labels = np.zeros(len(uniq_arr), dtype=np.int32)
        for _it in range(kmeans_iters):
            c_norm2 = np.sum(centroids * centroids, axis=1)  # (K,)
            for s in range(0, len(uniq_arr), chunk):
                u_sub = uniq_arr[s:s + chunk]
                # dist2 = ||u||^2 + ||c||^2 - 2 u.c^T
                dots = u_sub @ centroids.T
                d2 = c_norm2[None, :] - 2.0 * dots
                labels[s:s + chunk] = np.argmin(d2, axis=1)

            # Update centroids with frequency weights
            new_c = np.zeros_like(centroids)
            w_sum = np.bincount(labels, weights=weights, minlength=K).astype(np.float32)
            for d in range(dim):
                new_c[:, d] = np.bincount(labels, weights=weights * uniq_arr[:, d], minlength=K)
            non_empty = w_sum > 0
            centroids[non_empty] = new_c[non_empty] / w_sum[non_empty, None]

        codebook = np.clip(np.round(centroids), 0, maxv).astype(np.uint8)
        # Final assignment against quantized integer codebook
        cb_f = codebook.astype(np.float32)
        c_norm2 = np.sum(cb_f * cb_f, axis=1)
        for s in range(0, len(uniq_arr), chunk):
            u_sub = uniq_arr[s:s + chunk]
            d2 = c_norm2[None, :] - 2.0 * (u_sub @ cb_f.T)
            labels[s:s + chunk] = np.argmin(d2, axis=1)
        tile_to_idx = {most_common[i][0]: int(labels[i]) for i in range(len(most_common))}

    zero_bytes = b'\x00' * dim

    # Encode each glyph row-by-row into tile RLE + codebook symbols
    glyph_row_syms: list[list[list[int]]] = []
    pair_counts: Counter[tuple[int, int]] = Counter()

    for _cp, _adv, _left, _top, w, h, tiles in glyph_grids:
        if tiles is None:
            glyph_row_syms.append([])
            continue
        bh, bw, _ = tiles.shape
        rows_out: list[list[int]] = []
        # Reconstruct decoded tiles row-by-row so ABOVE RLE compares against actual decoded above row!
        prev_row_idx = [-1] * bw
        for ty in range(bh):
            cur_row_idx = [0] * bw
            for tx in range(bw):
                tb = tiles[ty, tx].tobytes()
                if tb == zero_bytes:
                    cur_row_idx[tx] = -2  # zero tile
                elif ty > 0 and tb == tiles[ty - 1, tx].tobytes():
                    cur_row_idx[tx] = prev_row_idx[tx]
                else:
                    cur_row_idx[tx] = tile_to_idx[tb]

            rsyms: list[int] = []
            tx = 0
            while tx < bw:
                if ty > 0 and cur_row_idx[tx] == prev_row_idx[tx]:
                    run = 1
                    while tx + run < bw and run < 8 and cur_row_idx[tx + run] == prev_row_idx[tx + run]:
                        run += 1
                    all_zero = all(cur_row_idx[tx + k] == -2 for k in range(run))
                    if all_zero:
                        zrun = run
                        while tx + zrun < bw and zrun < 8 and cur_row_idx[tx + zrun] == -2:
                            zrun += 1
                        rsyms.append(K_actual + (zrun - 1))
                        tx += zrun
                    else:
                        rsyms.append(K_actual + 8 + (run - 1))
                        tx += run
                elif cur_row_idx[tx] == -2:
                    zrun = 1
                    while tx + zrun < bw and zrun < 8 and cur_row_idx[tx + zrun] == -2:
                        zrun += 1
                    rsyms.append(K_actual + (zrun - 1))
                    tx += zrun
                else:
                    rsyms.append(cur_row_idx[tx])
                    tx += 1
            rows_out.append(rsyms)
            # Count non-overlapping adjacent horizontal literal pairs within this row
            if not (tile_2x4 and bpp == 4) and max_pairs > 0:
                ri = 0
                while ri + 1 < len(rsyms):
                    if rsyms[ri] < K_actual and rsyms[ri + 1] < K_actual:
                        pair_counts[(rsyms[ri], rsyms[ri + 1])] += 1
                        ri += 2
                    else:
                        ri += 1
            prev_row_idx = cur_row_idx
        glyph_row_syms.append(rows_out)

    # Select top horizontal 4x4 tile-pair super-symbols (lossless 8x4 bigrams!)
    use_pairs = (not (tile_2x4 and bpp == 4)) and max_pairs > 0
    chosen_pairs: list[tuple[int, int]] = []
    if use_pairs:
        chosen_pairs = [p for p, cnt in pair_counts.most_common(min(max_pairs, 512)) if cnt >= 6]
    pair_map = {p: K_actual + 16 + i for i, p in enumerate(chosen_pairs)}
    num_syms = K_actual + 16 + len(chosen_pairs)

    glyph_syms: list[list[int]] = []
    sym_counts: Counter[int] = Counter()
    pair_hits = 0
    for rows_out in glyph_row_syms:
        if not rows_out:
            glyph_syms.append([])
            continue
        syms: list[int] = []
        for rsyms in rows_out:
            ri = 0
            n_r = len(rsyms)
            while ri < n_r:
                if (pair_map and ri + 1 < n_r and
                        rsyms[ri] < K_actual and rsyms[ri + 1] < K_actual):
                    ps = pair_map.get((rsyms[ri], rsyms[ri + 1]))
                    if ps is not None:
                        syms.append(ps)
                        sym_counts[ps] += 1
                        pair_hits += 1
                        ri += 2
                        continue
                s = rsyms[ri]
                syms.append(s)
                sym_counts[s] += 1
                ri += 1
        glyph_syms.append(syms)

    lens = build_limited_huffman_lens(sym_counts, num_syms, max_len=15)
    codes = assign_lsb_codes(lens)

    # Pack bitstream per glyph
    stream = bytearray()
    glyph_offs: list[int] = []
    for syms in glyph_syms:
        glyph_offs.append(len(stream))
        if not syms:
            continue
        bitbuf = 0
        bitcnt = 0
        for s in syms:
            rc, l = codes[s]
            bitbuf |= rc << bitcnt
            bitcnt += l
            while bitcnt >= 8:
                stream.append(bitbuf & 0xFF)
                bitbuf >>= 8
                bitcnt -= 8
        if bitcnt > 0:
            stream.append(bitbuf & 0xFF)
    stream.extend(b'\x00' * 8)

    # Pack 4-bit Huffman lengths
    hlen_bytes = bytearray()
    for i in range(0, num_syms, 2):
        lo = lens[i] & 0xF
        hi = (lens[i + 1] & 0xF) if (i + 1 < num_syms) else 0
        hlen_bytes.append(lo | (hi << 4))

    # Pack codebook
    cb_bytes = bytearray()
    if bpp == 1:
        for k in range(K_actual):
            m = 0
            for i in range(16):
                if codebook[k, i]:
                    m |= 1 << i
            cb_bytes.extend(struct.pack('<H', m))
    elif bpp == 2:
        for k in range(K_actual):
            m = 0
            for i in range(16):
                m |= (int(codebook[k, i]) & 3) << (2 * i)
            cb_bytes.extend(struct.pack('<I', m))
    else:
        for k in range(K_actual):
            for i in range(0, dim, 2):
                b = (int(codebook[k, i]) & 0xF) | ((int(codebook[k, i + 1]) & 0xF) << 4)
                cb_bytes.append(b)

    # Pack blocks (<= 32 glyphs per block, ensuring cp_delta <= 0xFFFF, rel_off < 0xFFFF,
    # and per-block left span <= 31 via GFT_FLAG_BLK_LEFT)
    blocks_bytes = bytearray()
    entries_bytes = bytearray()
    num_blocks = 0
    n = len(glyph_grids)
    gi = 0
    while gi < n:
        base_cp = glyph_grids[gi][0]
        base_off = glyph_offs[gi]
        first_gi = gi
        cnt = 0
        blk_min_l = None
        blk_max_l = None
        while gi < n and cnt < 32:
            cp, adv, left, top, w, h, tiles = glyph_grids[gi]
            cp_d = cp - base_cp
            rel_o = glyph_offs[gi] - base_off
            if cnt > 0 and (cp_d > 0xFFFF or rel_o >= 0xFFFF):
                break
            if tiles is not None:
                nl = left if blk_min_l is None else min(blk_min_l, left)
                xl = left if blk_max_l is None else max(blk_max_l, left)
                if cnt > 0 and (xl - nl > 31):
                    break
                blk_min_l, blk_max_l = nl, xl
            gi += 1
            cnt += 1
        if blk_min_l is None:
            blk_min_l = min_left
        blk_min_l = max(-128, min(127, blk_min_l))
        for k in range(first_gi, first_gi + cnt):
            cp, adv, left, top, w, h, tiles = glyph_grids[k]
            cp_d = cp - base_cp
            rel_o = glyph_offs[k] - base_off
            rel_field = 0xFFFF if tiles is None else rel_o
            left_d = 0 if tiles is None else (left - blk_min_l)
            top_d = 0 if tiles is None else (max_top - top)
            if not (0 <= w <= 127 and 0 <= h <= 127):
                raise ValueError(f'U+{cp:04X}: size {w}x{h} out of range 0..127')
            if not (0 <= adv <= 127):
                raise ValueError(f'U+{cp:04X}: advance={adv} out of range 0..127')
            if tiles is not None:
                if not (0 <= left_d <= 31):
                    raise ValueError(f'U+{cp:04X}: left_d={left_d} (left={left}, blk_min_l={blk_min_l}) out of range 0..31')
                if not (0 <= top_d <= 63):
                    raise ValueError(f'U+{cp:04X}: top_d={top_d} (max_top={max_top}, top={top}) out of range 0..63')
            m32 = (w |
                   (h << 7) |
                   (adv << 14) |
                   (left_d << 21) |
                   (top_d << 26))
            entries_bytes.extend(struct.pack('<HHI', cp_d, rel_field, m32))
        blocks_bytes.extend(struct.pack('<IIIHH', base_cp, base_off, first_gi, cnt, blk_min_l & 0xFF))
        num_blocks += 1

    pair_bytes = bytearray()
    for lt, rt in chosen_pairs:
        pair_bytes.extend(struct.pack('<HH', lt, rt))

    flags = ((GFT_FLAG_2X4 if (tile_2x4 and bpp == 4) else 0) |
             (GFT_FLAG_PAIRS if chosen_pairs else 0) |
             GFT_FLAG_BLK_LEFT)
    hdr = struct.pack(
        '<I2B4b3H3I',
        GFT_MAGIC,
        bpp,
        px,
        max(-128, min(127, ascent)),
        max(-128, min(127, descent)),
        max(-128, min(127, min_left)),
        max(-128, min(127, max_top)),
        num_syms,
        K_actual,
        flags,
        n,
        num_blocks,
        len(stream),
    )

    blob = hdr + blocks_bytes + entries_bytes + hlen_bytes + cb_bytes + pair_bytes + stream
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(blob)
    print(
        f'wrote {out_path.name}: {n} glyphs, {px}px, {bpp}-bit (K={K_actual}, pairs={len(chosen_pairs)}/{pair_hits}hits), '
        f'file {len(blob) / 1024:.1f} KB '
        f'[idx={(len(blocks_bytes) + len(entries_bytes)) / 1024:.1f}KB, '
        f'cb={(len(cb_bytes) + len(pair_bytes)) / 1024:.1f}KB, stream={len(stream) / 1024:.1f}KB]',
        flush=True,
    )


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--font', type=Path, required=True, help='Input TTF/OTF/TTC font')
    ap.add_argument('--cps', type=Path, default=None, help='Codepoint list file (0xHEX per line)')
    ap.add_argument('--px', type=int, default=36, help='Pixel size (default: 36)')
    ap.add_argument('--bpp', type=int, choices=[1, 2, 4], default=2, help='Bits per pixel')
    ap.add_argument('--codebook', type=int, default=512, help='Codebook tile count K (16..1040)')
    ap.add_argument('--tile-2x4', action='store_true', help='Use 2x4 tiles in 4-bpp mode')
    ap.add_argument('-o', '--out', type=Path, required=True, help='Output .gft file')
    args = ap.parse_args()

    tools_dir = Path(__file__).resolve().parent
    raster_bin = ensure_raster(tools_dir)

    with tempfile.TemporaryDirectory() as td:
        td_p = Path(td)
        if args.cps and args.cps.is_file():
            cps_path = args.cps
        else:
            cps = sorted(set(EXTRA) | set(gb2312_codepoints()))
            cps_path = td_p / 'cps.txt'
            cps_path.write_text('\n'.join(f'0x{c:X}' for c in cps))
        ra8_path = td_p / 'dump.ra8'
        subprocess.check_call([str(raster_bin), str(args.font), str(args.px), str(ra8_path), str(cps_path)])
        got_px, ents = parse_ra8(ra8_path.read_bytes())
        write_gft(args.out, got_px, ents, bpp=args.bpp, K=args.codebook, tile_2x4=args.tile_2x4)


if __name__ == '__main__':
    main()
