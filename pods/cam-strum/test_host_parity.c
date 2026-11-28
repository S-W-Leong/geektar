/*
 * test_host_parity.c - Host verification for jpeg_dc.h and tiny_yolo.h.
 *
 * Implements exact bit-accurate host shims of kube32's k32_conv3x3_i8 and
 * k32_quantize_i8, then verifies:
 *   1. tiny_yolo.h on parity_fixture.json matches Python ref_infer_int8() (< 1e-4)
 *   2. jpeg_dc.h decodes a real ESP-Mosaico hardware JPEG cleanly into 48x32x3
 *      and outputs the decoded tensor for comparison against OpenCV.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define K32_OK 0

static inline float k32_expf(float x) { return expf(x); }

static int8_t quant_val(float v) {
    if (v != v) return 0;
    int32_t r = (v >= 0.0f) ? (int32_t)(v + 0.5f) : (int32_t)(v - 0.5f);
    if (r > 127) r = 127;
    if (r < -127) r = -127;
    return (int8_t)r;
}

static int32_t k32_quantize_i8(int8_t* q, float* scale, const float* x, uint32_t n, uint32_t count) {
    for (uint32_t v = 0; v < count; v++) {
        const float* xv = x + (size_t)v * n;
        int8_t* qv = q + (size_t)v * n;
        float mx = 0.0f;
        for (uint32_t i = 0; i < n; i++) {
            float a = fabsf(xv[i]);
            if (a > mx) mx = a;
        }
        if (mx == 0.0f) {
            memset(qv, 0, n);
            scale[v] = 0.0f;
        } else {
            float inv = 127.0f / mx;
            scale[v] = mx / 127.0f;
            for (uint32_t i = 0; i < n; i++) qv[i] = quant_val(xv[i] * inv);
        }
    }
    return K32_OK;
}

static int32_t k32_conv3x3_i8(float* out, const int8_t* w, const float* w_scale, const float* bias,
                              const int8_t* in, float in_scale, uint32_t cin, uint32_t cout,
                              uint32_t h, uint32_t wd, uint32_t stride, uint32_t up,
                              uint32_t n, uint32_t y0, uint32_t y1) {
    (void)up;
    (void)n;
    uint32_t wo = (wd + stride - 1u) / stride;
    uint32_t cols = 9u * cin;
    for (uint32_t y = y0; y < y1; y++) {
        for (uint32_t x = 0; x < wo; x++) {
            float* op = out + ((size_t)(y - y0) * wo + x) * cout;
            for (uint32_t o = 0; o < cout; o++) {
                const int8_t* wr = w + (size_t)o * cols;
                int32_t sum = 0;
                uint32_t wi = 0;
                for (uint32_t ky = 0; ky < 3; ky++) {
                    int32_t iy = (int32_t)(stride * y + ky) - 1;
                    for (uint32_t kx = 0; kx < 3; kx++) {
                        int32_t ix = (int32_t)(stride * x + kx) - 1;
                        if (iy < 0 || iy >= (int32_t)h || ix < 0 || ix >= (int32_t)wd) {
                            wi += cin;
                            continue;
                        }
                        const int8_t* px = in + ((size_t)iy * wd + (size_t)ix) * cin;
                        for (uint32_t c = 0; c < cin; c++) {
                            sum += (int32_t)wr[wi++] * (int32_t)px[c];
                        }
                    }
                }
                op[o] = (float)sum * (w_scale[o] * in_scale) + (bias ? bias[o] : 0.0f);
            }
        }
    }
    return K32_OK;
}

#include "jpeg_dc.h"
#include "tiny_yolo.h"
#include "fist_yolo_weights.h"

int main(int argc, char** argv) {
    static ty_model_t model;
    static jdc_ctx_t jdc;
    static uint8_t aligned_w[FIST_YOLO_WEIGHTS_BYTES] __attribute__((aligned(4)));
    memcpy(aligned_w, FIST_YOLO_EMBEDDED_WEIGHTS, FIST_YOLO_WEIGHTS_BYTES);
    int32_t rc = ty_load_weights(&model, aligned_w, FIST_YOLO_WEIGHTS_BYTES);
    if (rc != 0) {
        fprintf(stderr, "ty_load_weights failed: %d\n", rc);
        return 1;
    }

    if (argc >= 3 && strcmp(argv[1], "infer") == 0) {
        FILE* f = fopen(argv[2], "rb");
        if (!f) { perror("open input_i8"); return 2; }
        int8_t in_buf[TY_IN_W * TY_IN_H * 3];
        if (fread(in_buf, 1, sizeof(in_buf), f) != sizeof(in_buf)) {
            fprintf(stderr, "short read input_i8\n");
            fclose(f);
            return 2;
        }
        fclose(f);
        ty_det_t det;
        float grid[TY_GRID_H * TY_GRID_W * 5];
        rc = ty_infer(&model, in_buf, &det, grid);
        if (rc != 0) { fprintf(stderr, "ty_infer failed: %d\n", rc); return 3; }
        printf("DET %.6f %.6f %.6f %.6f %.6f\n", det.cx, det.cy, det.w, det.h, det.conf);
        for (int i = 0; i < 120; i++) printf("%.6f%c", grid[i], (i == 119) ? '\n' : ' ');
        return 0;
    }

    if (argc >= 4 && strcmp(argv[1], "jpeg") == 0) {
        FILE* f = fopen(argv[2], "rb");
        if (!f) { perror("open jpg"); return 2; }
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        uint8_t* jpg = (uint8_t*)malloc((size_t)sz);
        if (fread(jpg, 1, (size_t)sz, f) != (size_t)sz) { fclose(f); return 2; }
        fclose(f);
        int8_t out_i8[TY_IN_W * TY_IN_H * 3];
        uint32_t iw = 0, ih = 0;
        rc = jdc_decode_to_ycbcr48x32(&jdc, jpg, (uint32_t)sz, 0, out_i8, &iw, &ih);
        free(jpg);
        if (rc != 0) { fprintf(stderr, "jdc_decode failed: %d\n", rc); return 4; }
        FILE* fo = fopen(argv[3], "wb");
        fwrite(out_i8, 1, sizeof(out_i8), fo);
        fclose(fo);
        ty_det_t det;
        rc = ty_infer(&model, out_i8, &det, 0);
        printf("JPEG %ux%u -> rc=%d det=(cx=%.3f cy=%.3f w=%.3f h=%.3f conf=%.3f)\n",
               iw, ih, rc, det.cx, det.cy, det.w, det.h, det.conf);
        return 0;
    }

    fprintf(stderr, "usage: %s infer <in.bin> | jpeg <in.jpg> <out_i8.bin>\n", argv[0]);
    return 1;
}
