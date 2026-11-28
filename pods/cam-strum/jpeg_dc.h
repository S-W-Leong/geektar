/*
 * jpeg_dc.h - Ultra-fast freestanding baseline JPEG DC-only decoder for kube32 Wasm.
 *
 * Optimized for wasm3 interpreter speed on ESP32-S31:
 *   - Combined AC fast-skip lookup table (256 entries): packs (code_bits + val_bits)
 *     and (run + 1) into one uint16_t so ~92% of AC symbols skip in 2 operations
 *     with zero function calls in the hot inner loop!
 *   - Extracts exact 8x8 DC averages from baseline JPEG (4:2:2 / 4:2:0 / 4:4:4)
 *     directly into 48x32x3 signed int8 YCbCr ([-127, +127], channel order [Y, Cb, Cr]).
 */
#ifndef GEEKTAR_JPEG_DC_H
#define GEEKTAR_JPEG_DC_H

#include <stdint.h>

#define JDC_OUT_W      48u
#define JDC_OUT_H      32u
#define JDC_OUT_C      3u
#define JDC_FAST_BITS  8u
#define JDC_FAST_SIZE  (1u << JDC_FAST_BITS)

/* AC fast entry encoding (non-zero):
 *   bit 15     : 1 = EOB (bits 8..14 = code_bits)
 *   bit 15 == 0: bits 8..14 = total_bits_to_consume (code_bits + val_bits, 1..23)
 *                bits 0..7  = k_advance (run + 1, or 16 for ZRL 0xF0)
 *   0          : slow path (code > 8 bits)
 */
#define JDC_AC_EOB_FLAG 0x8000u

typedef struct {
    uint16_t fast[JDC_FAST_SIZE];
    uint16_t ac_fast[JDC_FAST_SIZE];
    uint8_t  counts[17];
    uint8_t  syms[256];
    uint16_t max_code[17];
    uint16_t val_offset[17];
    uint8_t  valid;
} jdc_huff_t;

typedef struct {
    jdc_huff_t dc_tab[2];
    jdc_huff_t ac_tab[2];
    int32_t    dqt_dc[4];
    int32_t    acc_y[JDC_OUT_W * JDC_OUT_H];
    int32_t    acc_cb[JDC_OUT_W * JDC_OUT_H];
    int32_t    acc_cr[JDC_OUT_W * JDC_OUT_H];
    uint16_t   cnt_y[JDC_OUT_W * JDC_OUT_H];
    uint16_t   cnt_c[JDC_OUT_W * JDC_OUT_H];
    /* Precomputed block->output index LUTs to avoid divisions in MCU loop */
    uint8_t    x_lut_y[160];
    uint8_t    y_lut_y[120];
    uint8_t    x_lut_c[160];
    uint8_t    y_lut_c[120];
} jdc_ctx_t;

static inline int32_t jdc_clamp(int32_t v, int32_t lo, int32_t hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static void jdc_build_huff(jdc_huff_t* t, const uint8_t counts[16], const uint8_t* syms, int is_ac) {
    for (uint32_t i = 0u; i < JDC_FAST_SIZE; i++) {
        t->fast[i] = 0u;
        t->ac_fast[i] = 0u;
    }
    t->counts[0] = 0u;
    uint32_t total = 0u;
    for (uint32_t bits = 1u; bits <= 16u; bits++) {
        t->counts[bits] = counts[bits - 1u];
        total += counts[bits - 1u];
    }
    if (total > 256u) total = 256u;
    for (uint32_t i = 0u; i < total; i++) t->syms[i] = syms[i];

    uint32_t code = 0u;
    uint32_t idx = 0u;
    for (uint32_t bits = 1u; bits <= 16u; bits++) {
        uint32_t cnt = t->counts[bits];
        t->val_offset[bits] = (uint16_t)(idx - code);
        for (uint32_t j = 0u; j < cnt; j++) {
            uint8_t sym = t->syms[idx++];
            if (bits <= JDC_FAST_BITS) {
                uint32_t shift = JDC_FAST_BITS - bits;
                uint32_t prefix = code << shift;
                uint32_t fill = 1u << shift;
                uint16_t entry = (uint16_t)((bits << 8u) | sym);
                uint16_t ac_entry = 0u;
                if (is_ac) {
                    if (sym == 0x00u) {
                        ac_entry = (uint16_t)(JDC_AC_EOB_FLAG | (bits << 8u));
                    } else if (sym == 0xF0u) {
                        ac_entry = (uint16_t)((bits << 8u) | 16u);
                    } else {
                        uint32_t run = (uint32_t)(sym >> 4u);
                        uint32_t sz  = (uint32_t)(sym & 0x0Fu);
                        uint32_t tot_bits = bits + sz;
                        if (tot_bits <= 24u) {
                            ac_entry = (uint16_t)((tot_bits << 8u) | (run + 1u));
                        }
                    }
                }
                for (uint32_t k = 0u; k < fill; k++) {
                    t->fast[prefix + k] = entry;
                    if (is_ac) t->ac_fast[prefix + k] = ac_entry;
                }
            }
            code++;
        }
        t->max_code[bits] = (cnt > 0u) ? (uint16_t)(code - 1u) : 0xFFFFu;
        code <<= 1u;
    }
    t->valid = 1u;
}

typedef struct {
    const uint8_t* data;
    uint32_t       len;
    uint32_t       pos;
    uint32_t       bit_buf;
    int32_t        bit_cnt;
} jdc_bits_t;

#define JDC_REFILL(bp, bbuf, bcnt, bdata, blen) do { \
    while ((bcnt) <= 24) { \
        if ((bp) >= (blen)) { (bbuf) <<= 8u; (bcnt) += 8; continue; } \
        uint8_t _by = (bdata)[(bp)++]; \
        if (_by == 0xFFu && (bp) < (blen)) { \
            if ((bdata)[(bp)] == 0x00u) { (bp)++; } \
            else { (bp)--; (bbuf) <<= 8u; (bcnt) += 8; continue; } \
        } \
        (bbuf) = ((bbuf) << 8u) | (uint32_t)_by; \
        (bcnt) += 8; \
    } \
} while (0)

static __attribute__((noinline)) int32_t jdc_decode_slow(jdc_bits_t* b, const jdc_huff_t* t, uint32_t code8) {
    uint32_t code = code8;
    for (uint32_t bits = 9u; bits <= 16u; bits++) {
        if (b->bit_cnt < 1) {
            JDC_REFILL(b->pos, b->bit_buf, b->bit_cnt, b->data, b->len);
        }
        b->bit_cnt -= 1;
        code = (code << 1u) | ((b->bit_buf >> (uint32_t)b->bit_cnt) & 1u);
        uint16_t mc = t->max_code[bits];
        if (mc != 0xFFFFu && code <= (uint32_t)mc) {
            uint32_t idx = (uint32_t)((uint16_t)(code + t->val_offset[bits]));
            return (int32_t)t->syms[idx & 0xFFu];
        }
    }
    return -1;
}

static inline int jdc_decode_block_dc(jdc_bits_t* b, const jdc_huff_t* dc_t,
                                      const jdc_huff_t* ac_t, int32_t* dc_pred) {
    const uint8_t* bdata = b->data;
    uint32_t blen = b->len;
    uint32_t bp = b->pos;
    uint32_t bbuf = b->bit_buf;
    int32_t  bcnt = b->bit_cnt;

    /* 1. Decode DC difference */
    if (bcnt < 16) JDC_REFILL(bp, bbuf, bcnt, bdata, blen);
    uint32_t peek = (bbuf >> (uint32_t)(bcnt - 8)) & 0xFFu;
    uint16_t fe = dc_t->fast[peek];
    int32_t s;
    if (fe != 0u) {
        bcnt -= (int32_t)(fe >> 8u);
        s = (int32_t)(fe & 0xFFu);
    } else {
        bcnt -= 8;
        b->pos = bp; b->bit_buf = bbuf; b->bit_cnt = bcnt;
        s = jdc_decode_slow(b, dc_t, peek);
        bp = b->pos; bbuf = b->bit_buf; bcnt = b->bit_cnt;
        if (s < 0) return 0;
    }
    if (s > 0) {
        if (bcnt < s) JDC_REFILL(bp, bbuf, bcnt, bdata, blen);
        bcnt -= s;
        uint32_t v = (bbuf >> (uint32_t)bcnt) & ((1u << (uint32_t)s) - 1u);
        uint32_t thresh = 1u << (uint32_t)(s - 1);
        *dc_pred += (v < thresh) ? ((int32_t)v - (int32_t)((1u << (uint32_t)s) - 1u)) : (int32_t)v;
    }

    /* 2. Ultra-fast AC skip loop (combined table, zero calls on fast path) */
    const uint16_t* ac_fast = ac_t->ac_fast;
    int32_t k = 1;
    while (k < 64) {
        if (bcnt < 24) JDC_REFILL(bp, bbuf, bcnt, bdata, blen);
        uint32_t p8 = (bbuf >> (uint32_t)(bcnt - 8)) & 0xFFu;
        uint16_t ae = ac_fast[p8];
        if (ae != 0u) {
            if (ae & JDC_AC_EOB_FLAG) {
                bcnt -= (int32_t)((ae >> 8u) & 0x7Fu);
                break;
            }
            bcnt -= (int32_t)(ae >> 8u);
            k += (int32_t)(ae & 0xFFu);
            continue;
        }
        /* Slow path (> 8-bit Huffman code) */
        bcnt -= 8;
        b->pos = bp; b->bit_buf = bbuf; b->bit_cnt = bcnt;
        int32_t rs = jdc_decode_slow(b, ac_t, p8);
        bp = b->pos; bbuf = b->bit_buf; bcnt = b->bit_cnt;
        if (rs < 0) return 0;
        if (rs == 0) break;
        if (rs == 0xF0) { k += 16; continue; }
        int32_t sz = rs & 0x0F;
        k += (rs >> 4) + 1;
        if (sz > 0) {
            if (bcnt < sz) JDC_REFILL(bp, bbuf, bcnt, bdata, blen);
            bcnt -= sz;
        }
    }

    b->pos = bp;
    b->bit_buf = bbuf;
    b->bit_cnt = bcnt;
    return 1;
}

static inline void jdc_map_rot(uint32_t ox, uint32_t oy, uint32_t rot_deg,
                               uint32_t* rx, uint32_t* ry) {
    if (rot_deg == 90u) {
        *rx = (JDC_OUT_W - 1u) - (oy * JDC_OUT_W) / JDC_OUT_H;
        *ry = (ox * JDC_OUT_H) / JDC_OUT_W;
    } else if (rot_deg == 180u) {
        *rx = (JDC_OUT_W - 1u) - ox;
        *ry = (JDC_OUT_H - 1u) - oy;
    } else if (rot_deg == 270u) {
        *rx = (oy * JDC_OUT_W) / JDC_OUT_H;
        *ry = (JDC_OUT_H - 1u) - (ox * JDC_OUT_H) / JDC_OUT_W;
    } else {
        *rx = ox;
        *ry = oy;
    }
}

static int32_t jdc_decode_to_ycbcr48x32(jdc_ctx_t* ctx, const uint8_t* jpg, uint32_t jpg_len,
                                        uint32_t rot_deg, int8_t* out_hwc,
                                        uint32_t* out_img_w, uint32_t* out_img_h) {
    if (!ctx || !jpg || jpg_len < 16u || !out_hwc) return -1;
    if (jpg[0] != 0xFFu || jpg[1] != 0xD8u) return -2;

    ctx->dc_tab[0].valid = 0u;
    ctx->dc_tab[1].valid = 0u;
    ctx->ac_tab[0].valid = 0u;
    ctx->ac_tab[1].valid = 0u;
    for (uint32_t i = 0u; i < 4u; i++) ctx->dqt_dc[i] = 16;

    uint32_t img_w = 0u, img_h = 0u;
    uint8_t comp_h[3] = {1, 1, 1};
    uint8_t comp_v[3] = {1, 1, 1};
    uint8_t comp_q[3] = {0, 1, 1};
    uint8_t comp_id[3] = {1, 2, 3};
    uint8_t comp_dc[3] = {0, 1, 1};
    uint8_t comp_ac[3] = {0, 1, 1};
    uint32_t restart_interval = 0u;
    uint32_t scan_off = 0u;

    uint32_t p = 2u;
    while (p + 4u <= jpg_len) {
        if (jpg[p] != 0xFFu) { p++; continue; }
        while (p < jpg_len && jpg[p] == 0xFFu) p++;
        if (p >= jpg_len) break;
        uint8_t marker = jpg[p++];
        if (marker == 0xD9u) break;
        if (marker == 0xD8u || (marker >= 0xD0u && marker <= 0xD7u)) continue;
        if (p + 2u > jpg_len) break;
        uint32_t mlen = ((uint32_t)jpg[p] << 8u) | (uint32_t)jpg[p + 1u];
        if (mlen < 2u || p + mlen > jpg_len) return -3;
        const uint8_t* seg = jpg + p + 2u;
        uint32_t slen = mlen - 2u;

        if (marker == 0xDBu) {
            uint32_t off = 0u;
            while (off < slen) {
                uint8_t pq_tq = seg[off++];
                uint32_t prec = pq_tq >> 4u;
                uint32_t tq = pq_tq & 0x0Fu;
                uint32_t need = prec ? 128u : 64u;
                if (off + need > slen) break;
                if (tq < 4u) {
                    ctx->dqt_dc[tq] = prec ? (int32_t)(((uint32_t)seg[off] << 8u) | seg[off + 1u])
                                           : (int32_t)seg[off];
                }
                off += need;
            }
        } else if (marker == 0xC0u) {
            if (slen < 15u) return -4;
            img_h = ((uint32_t)seg[1] << 8u) | seg[2];
            img_w = ((uint32_t)seg[3] << 8u) | seg[4];
            if (seg[5] != 3u) return -5;
            for (uint32_t c = 0u; c < 3u; c++) {
                comp_id[c] = seg[6u + 3u * c];
                comp_h[c]  = (uint8_t)(seg[7u + 3u * c] >> 4u);
                comp_v[c]  = (uint8_t)(seg[7u + 3u * c] & 0x0Fu);
                comp_q[c]  = (uint8_t)(seg[8u + 3u * c] & 0x03u);
            }
        } else if (marker == 0xC4u) {
            uint32_t off = 0u;
            while (off + 17u <= slen) {
                uint8_t tc_th = seg[off++];
                uint32_t tc = tc_th >> 4u;
                uint32_t th = tc_th & 0x0Fu;
                const uint8_t* counts = seg + off;
                off += 16u;
                uint32_t total = 0u;
                for (uint32_t k = 0u; k < 16u; k++) total += counts[k];
                if (off + total > slen) break;
                if (th < 2u) {
                    if (tc == 0u) jdc_build_huff(&ctx->dc_tab[th], counts, seg + off, 0);
                    else          jdc_build_huff(&ctx->ac_tab[th], counts, seg + off, 1);
                }
                off += total;
            }
        } else if (marker == 0xDDu && slen >= 2u) {
            restart_interval = ((uint32_t)seg[0] << 8u) | seg[1];
        } else if (marker == 0xDAu) {
            if (slen < 7u || seg[0] != 3u) return -6;
            for (uint32_t sc = 0u; sc < 3u; sc++) {
                uint8_t cs = seg[1u + 2u * sc];
                uint8_t td_ta = seg[2u + 2u * sc];
                for (uint32_t c = 0u; c < 3u; c++) {
                    if (comp_id[c] == cs) {
                        comp_dc[c] = (uint8_t)((td_ta >> 4u) & 1u);
                        comp_ac[c] = (uint8_t)(td_ta & 1u);
                    }
                }
            }
            scan_off = p + mlen;
            break;
        }
        p += mlen;
    }

    if (img_w == 0u || img_h == 0u || scan_off == 0u) return -7;
    if (!ctx->dc_tab[0].valid || !ctx->ac_tab[0].valid) return -8;
    if (comp_h[0] == 0u || comp_v[0] == 0u || comp_h[0] > 2u || comp_v[0] > 2u) return -9;
    if (comp_h[1] != 1u || comp_v[1] != 1u || comp_h[2] != 1u || comp_v[2] != 1u) return -10;

    if (out_img_w) *out_img_w = img_w;
    if (out_img_h) *out_img_h = img_h;

    uint32_t total_px = JDC_OUT_W * JDC_OUT_H;
    for (uint32_t i = 0u; i < total_px; i++) {
        ctx->acc_y[i] = 0;
        ctx->acc_cb[i] = 0;
        ctx->acc_cr[i] = 0;
        ctx->cnt_y[i] = 0u;
        ctx->cnt_c[i] = 0u;
    }

    uint32_t h0 = comp_h[0], v0 = comp_v[0];
    uint32_t mcus_x = (img_w + h0 * 8u - 1u) / (h0 * 8u);
    uint32_t mcus_y = (img_h + v0 * 8u - 1u) / (v0 * 8u);
    uint32_t y_blks_x = mcus_x * h0;
    uint32_t y_blks_y = mcus_y * v0;
    if (y_blks_x > 160u || y_blks_y > 120u) return -11;

    for (uint32_t i = 0u; i < y_blks_x; i++) ctx->x_lut_y[i] = (uint8_t)((i * JDC_OUT_W) / y_blks_x);
    for (uint32_t i = 0u; i < y_blks_y; i++) ctx->y_lut_y[i] = (uint8_t)((i * JDC_OUT_H) / y_blks_y);
    for (uint32_t i = 0u; i < mcus_x; i++)   ctx->x_lut_c[i] = (uint8_t)((i * JDC_OUT_W) / mcus_x);
    for (uint32_t i = 0u; i < mcus_y; i++)   ctx->y_lut_c[i] = (uint8_t)((i * JDC_OUT_H) / mcus_y);

    int32_t qy  = ctx->dqt_dc[comp_q[0]];
    int32_t qcb = ctx->dqt_dc[comp_q[1]];
    int32_t qcr = ctx->dqt_dc[comp_q[2]];

    jdc_bits_t bs;
    bs.data = jpg + scan_off;
    bs.len = jpg_len - scan_off;
    bs.pos = 0u;
    bs.bit_buf = 0u;
    bs.bit_cnt = 0;

    int32_t dc_pred[3] = {0, 0, 0};
    uint32_t mcu_idx = 0u;

    const jdc_huff_t* y_dc  = &ctx->dc_tab[comp_dc[0]];
    const jdc_huff_t* y_ac  = &ctx->ac_tab[comp_ac[0]];
    const jdc_huff_t* cb_dc = &ctx->dc_tab[comp_dc[1]];
    const jdc_huff_t* cb_ac = &ctx->ac_tab[comp_ac[1]];
    const jdc_huff_t* cr_dc = &ctx->dc_tab[comp_dc[2]];
    const jdc_huff_t* cr_ac = &ctx->ac_tab[comp_ac[2]];

    for (uint32_t my = 0u; my < mcus_y; my++) {
        uint32_t c_row = (uint32_t)ctx->y_lut_c[my] * JDC_OUT_W;
        for (uint32_t mx = 0u; mx < mcus_x; mx++) {
            if (restart_interval > 0u && mcu_idx > 0u && (mcu_idx % restart_interval) == 0u) {
                bs.bit_cnt = 0;
                bs.bit_buf = 0u;
                while (bs.pos + 1u < bs.len) {
                    if (bs.data[bs.pos] == 0xFFu && bs.data[bs.pos + 1u] >= 0xD0u && bs.data[bs.pos + 1u] <= 0xD7u) {
                        bs.pos += 2u;
                        break;
                    }
                    bs.pos++;
                }
                dc_pred[0] = dc_pred[1] = dc_pred[2] = 0;
            }
            mcu_idx++;

            for (uint32_t bv = 0u; bv < v0; bv++) {
                uint32_t y_row = (uint32_t)ctx->y_lut_y[my * v0 + bv] * JDC_OUT_W;
                uint32_t bx0 = mx * h0;
                for (uint32_t bh = 0u; bh < h0; bh++) {
                    if (!jdc_decode_block_dc(&bs, y_dc, y_ac, &dc_pred[0])) goto done_scan;
                    uint32_t idx = y_row + (uint32_t)ctx->x_lut_y[bx0 + bh];
                    ctx->acc_y[idx] += dc_pred[0];
                    ctx->cnt_y[idx]++;
                }
            }

            if (!jdc_decode_block_dc(&bs, cb_dc, cb_ac, &dc_pred[1])) goto done_scan;
            if (!jdc_decode_block_dc(&bs, cr_dc, cr_ac, &dc_pred[2])) goto done_scan;

            uint32_t cidx = c_row + (uint32_t)ctx->x_lut_c[mx];
            ctx->acc_cb[cidx] += dc_pred[1];
            ctx->acc_cr[cidx] += dc_pred[2];
            ctx->cnt_c[cidx]++;
        }
    }

done_scan:
    for (uint32_t oy = 0u; oy < JDC_OUT_H; oy++) {
        for (uint32_t ox = 0u; ox < JDC_OUT_W; ox++) {
            uint32_t idx = oy * JDC_OUT_W + ox;
            int32_t yv  = ctx->cnt_y[idx] ? ((ctx->acc_y[idx]  * qy)  / ((int32_t)ctx->cnt_y[idx] * 8)) : 0;
            int32_t cbv = ctx->cnt_c[idx] ? ((ctx->acc_cb[idx] * qcb) / ((int32_t)ctx->cnt_c[idx] * 8)) : 0;
            int32_t crv = ctx->cnt_c[idx] ? ((ctx->acc_cr[idx] * qcr) / ((int32_t)ctx->cnt_c[idx] * 8)) : 0;

            uint32_t rx = ox, ry = oy;
            if (rot_deg != 0u) jdc_map_rot(ox, oy, rot_deg, &rx, &ry);
            uint32_t oidx = (ry * JDC_OUT_W + rx) * 3u;
            out_hwc[oidx + 0u] = (int8_t)jdc_clamp(yv,  -127, 127);
            out_hwc[oidx + 1u] = (int8_t)jdc_clamp(cbv, -127, 127);
            out_hwc[oidx + 2u] = (int8_t)jdc_clamp(crv, -127, 127);
        }
    }
    return 0;
}

#endif /* GEEKTAR_JPEG_DC_H */
