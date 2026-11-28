/*
 * tiny_yolo.h - On-device quantized Tiny-YOLO-Fist-Int8 inference engine
 * powered by kube32 native k32_conv3x3_i8 + k32_quantize_i8 host kernels.
 *
 * Architecture (matching ml/fist-yolo/train_tiny_mosaico.py bit-for-bit):
 *   Input : 48x32x3  int8 YCbCr ([-127..+127], in_scale = 1/127)
 *   L1    : Conv3x3(3  -> 12, s=2, p=1) + ReLU -> 24x16x12
 *   L2    : Conv3x3(12 -> 24, s=2, p=1) + ReLU -> 12x8x24
 *   L3    : Conv3x3(24 -> 32, s=2, p=1) + ReLU -> 6x4x32
 *   L4    : Conv3x3(32 -> 32, s=1, p=1) + ReLU -> 6x4x32
 *   L5    : Conv3x3(32 -> 5,  s=1, p=1)        -> 6x4x5 [obj, tx, ty, tw, th]
 */
#ifndef GEEKTAR_TINY_YOLO_H
#define GEEKTAR_TINY_YOLO_H

#include <stdint.h>

#define TY_MAGIC       0x31594647u  /* "GFY1" */
#define TY_IN_W        48u
#define TY_IN_H        32u
#define TY_GRID_W      6u
#define TY_GRID_H      4u
#define TY_NUM_LAYERS  5u

/* Layer tensor dimensions */
#define TY_L1_CIN      3u
#define TY_L1_COUT     12u
#define TY_L2_CIN      12u
#define TY_L2_COUT     24u
#define TY_L3_CIN      24u
#define TY_L3_COUT     24u
#define TY_L4_CIN      24u
#define TY_L4_COUT     24u
#define TY_L5_CIN      24u
#define TY_L5_COUT     5u

/* Peak intermediate sizes:
 * L1 out: 24*16*12 = 4608 floats (18,432 B) / 4608 int8
 * L2 out: 12*8*24  = 2304 floats
 * L3 out: 6*4*32   = 768  floats
 * L4 out: 6*4*32   = 768  floats
 * L5 out: 6*4*5    = 120  floats
 */
#define TY_MAX_F32_ELEMS  4608u
#define TY_MAX_I8_ELEMS   4608u

typedef struct {
    const int8_t* w;
    const float*  w_scale;
    const float*  bias;
    uint32_t      cin;
    uint32_t      cout;
    uint32_t      in_h;
    uint32_t      in_w;
    uint32_t      stride;
    uint32_t      out_h;
    uint32_t      out_w;
} ty_layer_t;

typedef struct {
    ty_layer_t layers[TY_NUM_LAYERS];
    uint8_t    loaded;
    /* Reusable ping-pong activation buffers (~28 KiB total) */
    float      f_buf[TY_MAX_F32_ELEMS];
    int8_t     q_buf_a[TY_MAX_I8_ELEMS];
    int8_t     q_buf_b[TY_MAX_I8_ELEMS];
} ty_model_t;

typedef struct {
    float cx;
    float cy;
    float w;
    float h;
    float conf;
    float obj_logit;
    uint8_t gx;
    uint8_t gy;
} ty_det_t;

static inline uint32_t ty_rd_u32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8u) |
           ((uint32_t)p[2] << 16u) | ((uint32_t)p[3] << 24u);
}

static inline uint16_t ty_rd_u16(const uint8_t* p) {
    return (uint16_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8u));
}

static inline float ty_sigmoid(float x) {
    if (x < -20.0f) x = -20.0f;
    if (x > 20.0f)  x = 20.0f;
    return 1.0f / (1.0f + k32_expf(-x));
}

/* Bind weights from an aligned binary buffer (embedded or loaded from flash blob).
 * Returns 0 on success, negative on invalid header/size. */
static int32_t ty_load_weights(ty_model_t* m, const uint8_t* blob, uint32_t len) {
    static const uint32_t kSpec[TY_NUM_LAYERS][6] = {
        /* cin, cout, in_h, in_w, stride, out_h */
        {TY_L1_CIN, TY_L1_COUT, 32u, 48u, 2u, 16u},
        {TY_L2_CIN, TY_L2_COUT, 16u, 24u, 2u,  8u},
        {TY_L3_CIN, TY_L3_COUT,  8u, 12u, 2u,  4u},
        {TY_L4_CIN, TY_L4_COUT,  4u,  6u, 1u,  4u},
        {TY_L5_CIN, TY_L5_COUT,  4u,  6u, 1u,  4u},
    };
    if (!m || !blob || len < 16u) return -1;
    if (ty_rd_u32(blob + 0u) != TY_MAGIC) return -2;
    if (ty_rd_u32(blob + 4u) != 1u) return -3;
    if (ty_rd_u16(blob + 8u) != TY_IN_W || ty_rd_u16(blob + 10u) != TY_IN_H) return -4;
    if (ty_rd_u16(blob + 12u) != TY_GRID_W || ty_rd_u16(blob + 14u) != TY_GRID_H) return -5;

    uint32_t off = 16u;
    for (uint32_t i = 0u; i < TY_NUM_LAYERS; i++) {
        uint32_t cin    = kSpec[i][0];
        uint32_t cout   = kSpec[i][1];
        uint32_t in_h   = kSpec[i][2];
        uint32_t in_w   = kSpec[i][3];
        uint32_t stride = kSpec[i][4];
        uint32_t out_h  = kSpec[i][5];
        uint32_t out_w  = (in_w + stride - 1u) / stride;
        uint32_t w_bytes = cout * 9u * cin;
        uint32_t s_bytes = cout * 4u;
        uint32_t b_bytes = cout * 4u;
        if (off + w_bytes + s_bytes + b_bytes > len) return -6;

        ty_layer_t* L = &m->layers[i];
        L->w       = (const int8_t*)(blob + off);
        off += w_bytes;
        L->w_scale = (const float*)(blob + off);
        off += s_bytes;
        L->bias    = (const float*)(blob + off);
        off += b_bytes;
        L->cin     = cin;
        L->cout    = cout;
        L->in_h    = in_h;
        L->in_w    = in_w;
        L->stride  = stride;
        L->out_h   = out_h;
        L->out_w   = out_w;
    }
    m->loaded = 1u;
    return 0;
}

/* Run full 5-layer quantized Tiny-YOLO forward pass on 48x32x3 int8 YCbCr input.
 * Returns 0 on success and populates *out_det (and optional out_grid[120]). */
static int32_t ty_infer(ty_model_t* m, const int8_t* in_48x32x3, ty_det_t* out_det, float* out_grid) {
    if (!m || !m->loaded || !in_48x32x3 || !out_det) return -1;

    const int8_t* cur_in = in_48x32x3;
    float cur_scale = 1.0f / 127.0f;

    for (uint32_t i = 0u; i < TY_NUM_LAYERS; i++) {
        const ty_layer_t* L = &m->layers[i];
        int32_t rc = k32_conv3x3_i8(
            m->f_buf,
            L->w,
            L->w_scale,
            L->bias,
            cur_in,
            cur_scale,
            L->cin,
            L->cout,
            L->in_h,
            L->in_w,
            L->stride,
            0u,  /* up = 0 */
            1u,  /* n = 1 */
            0u,
            L->out_h
        );
        if (rc != K32_OK) return rc;

        uint32_t n_elems = L->out_h * L->out_w * L->cout;
        if (i + 1u < TY_NUM_LAYERS) {
            /* In-place ReLU */
            for (uint32_t k = 0u; k < n_elems; k++) {
                if (m->f_buf[k] < 0.0f) m->f_buf[k] = 0.0f;
            }
            /* Native int8 quantization for next conv layer */
            int8_t* dst_q = (i & 1u) ? m->q_buf_b : m->q_buf_a;
            float next_scale = 0.0f;
            rc = k32_quantize_i8(dst_q, &next_scale, m->f_buf, n_elems, 1u);
            if (rc != K32_OK) return rc;
            cur_in = dst_q;
            cur_scale = next_scale;
        }
    }

    if (out_grid) {
        for (uint32_t k = 0u; k < TY_GRID_H * TY_GRID_W * 5u; k++) {
            out_grid[k] = m->f_buf[k];
        }
    }

    /* Decode best grid cell from 4x6x5 output */
    uint32_t best_gx = 0u, best_gy = 0u;
    float best_obj = -1e9f;
    for (uint32_t gy = 0u; gy < TY_GRID_H; gy++) {
        for (uint32_t gx = 0u; gx < TY_GRID_W; gx++) {
            uint32_t base = (gy * TY_GRID_W + gx) * 5u;
            float obj = m->f_buf[base];
            if (obj > best_obj) {
                best_obj = obj;
                best_gx = gx;
                best_gy = gy;
            }
        }
    }

    uint32_t base = (best_gy * TY_GRID_W + best_gx) * 5u;
    out_det->gx        = (uint8_t)best_gx;
    out_det->gy        = (uint8_t)best_gy;
    out_det->obj_logit = best_obj;
    out_det->conf      = ty_sigmoid(best_obj);
    out_det->cx        = ((float)best_gx + ty_sigmoid(m->f_buf[base + 1u])) / (float)TY_GRID_W;
    out_det->cy        = ((float)best_gy + ty_sigmoid(m->f_buf[base + 2u])) / (float)TY_GRID_H;
    out_det->w         = ty_sigmoid(m->f_buf[base + 3u]);
    out_det->h         = ty_sigmoid(m->f_buf[base + 4u]);
    return 0;
}

#endif /* GEEKTAR_TINY_YOLO_H */
