/*
 * QEMU ATI SVGA emulation
 * Software rendering of the Radeon (R100) 3D engine
 *
 * Only what 2D desktops draw with the 3D engine is covered: primitives
 * with immediate vertex data, one texture unit with its combiner and
 * alpha blending into the colour buffer.  There is no depth buffer, no
 * transform and lighting and no fog.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "ati_int.h"
#include "ati_regs.h"
#include "trace.h"

#include <math.h>

/* Registers of the 3D engine, relative to RADEON_3D_REG_BASE */
#define R3D(s, reg)             ((s)->regs3d[((reg) - RADEON_3D_REG_BASE) / 4])

#define PP_CNTL                 0x1c38
#define  PP_TEX_0_ENABLE        (1u << 4)
#define  PP_TEX_BLEND_0_ENABLE  (1u << 12)
#define RB3D_BLENDCNTL          0x1c20
#define RB3D_CNTL               0x1c3c
#define  RB3D_ALPHA_BLEND_ENABLE (1u << 0)
#define  RB3D_COLORFORMAT_SHIFT 10
#define RB3D_COLOROFFSET        0x1c40
#define RE_WIDTH_HEIGHT         0x1c44
#define RB3D_COLORPITCH         0x1c48
#define PP_TXFILTER_0           0x1c54
#define PP_TXFORMAT_0           0x1c58
#define PP_TXOFFSET_0           0x1c5c
#define PP_TXCBLEND_0           0x1c60
#define PP_TXABLEND_0           0x1c64
#define PP_TFACTOR_0            0x1c68
#define RB3D_PLANEMASK          0x1d84
#define PP_TEX_SIZE_0           0x1d04
#define PP_TEX_PITCH_0          0x1d08
#define RE_TOP_LEFT             0x26c0

/* Colour buffer and texture formats */
enum {
    FMT_I8 = 0,
    FMT_AI88 = 1,
    FMT_RGB332 = 2,
    FMT_ARGB1555 = 3,
    FMT_RGB565 = 4,
    FMT_ARGB4444 = 5,
    FMT_ARGB8888 = 6,
    FMT_RGBA8888 = 7,
};

/* Vertex format of SE_VTX_FMT and of 3D_DRAW_IMMD */
#define VTX_W0                  (1u << 0)
#define VTX_FPCOLOR             (1u << 1)
#define VTX_FPALPHA             (1u << 2)
#define VTX_PKCOLOR             (1u << 3)
#define VTX_FPSPEC              (1u << 4)
#define VTX_FPFOG               (1u << 5)
#define VTX_PKSPEC              (1u << 6)
#define VTX_ST0                 (1u << 7)
#define VTX_ST1                 (1u << 8)
#define VTX_Q1                  (1u << 9)
#define VTX_ST2                 (1u << 10)
#define VTX_Q2                  (1u << 11)
#define VTX_ST3                 (1u << 12)
#define VTX_Q3                  (1u << 13)
#define VTX_Q0                  (1u << 14)
#define VTX_N0                  (1u << 18)
#define VTX_Z                   (1u << 31)
#define VTX_SUPPORTED           (VTX_W0 | VTX_FPCOLOR | VTX_FPALPHA | \
                                 VTX_PKCOLOR | VTX_FPSPEC | VTX_FPFOG | \
                                 VTX_PKSPEC | VTX_ST0 | VTX_ST1 | VTX_Q1 | \
                                 VTX_ST2 | VTX_Q2 | VTX_ST3 | VTX_Q3 | \
                                 VTX_Q0 | VTX_Z)

/* Primitive types of VF_CNTL */
enum {
    PRIM_TRI_LIST = 4,
    PRIM_TRI_FAN = 5,
    PRIM_TRI_STRIP = 6,
    PRIM_RECT_LIST = 8,
};
#define VF_PRIM_WALK_RING       (3u << 4)
#define VF_PRIM_WALK_MASK       (3u << 4)

#define CP_PACKET3_3D_DRAW_IMMD 0x29

typedef struct ATIVertex {
    float x, y;
    float c[4];                 /* r, g, b, a */
    float s, t;
} ATIVertex;

typedef struct ATITexture {
    const uint8_t *bits;
    uint32_t format;
    int width, height, pitch;
    int clamp_s, clamp_t;
    bool linear;
} ATITexture;

typedef struct ATI3DCtx {
    ATIVGAState *s;
    uint8_t *dst;
    uint32_t dst_offset;
    int dst_format, dst_bypp, dst_pitch;
    int clip_x0, clip_y0, clip_x1, clip_y1;     /* inclusive */
    bool texture, combine, blend;
    ATITexture tex;
    uint32_t cblend, ablend;
    float tfactor[4];
    uint32_t blendcntl, planemask;
    int dirty_y0, dirty_y1;
} ATI3DCtx;

static inline float u32_to_float(uint32_t v)
{
    union { uint32_t u; float f; } c = { .u = v };

    return c.f;
}

static inline uint32_t ati_vram_ld(ATIVGAState *s, const uint8_t *p, int bypp)
{
    switch (bypp) {
    case 1:
        return *p;
    case 2:
        return s->vga.big_endian_fb ? lduw_be_p(p) : lduw_le_p(p);
    default:
        return s->vga.big_endian_fb ? ldl_be_p(p) : ldl_le_p(p);
    }
}

static inline void ati_vram_st(ATIVGAState *s, uint8_t *p, int bypp,
                               uint32_t v)
{
    switch (bypp) {
    case 1:
        *p = v;
        break;
    case 2:
        if (s->vga.big_endian_fb) {
            stw_be_p(p, v);
        } else {
            stw_le_p(p, v);
        }
        break;
    default:
        if (s->vga.big_endian_fb) {
            stl_be_p(p, v);
        } else {
            stl_le_p(p, v);
        }
        break;
    }
}

static int ati_3d_format_bypp(uint32_t format)
{
    switch (format) {
    case FMT_I8:
    case FMT_RGB332:
        return 1;
    case FMT_AI88:
    case FMT_ARGB1555:
    case FMT_RGB565:
    case FMT_ARGB4444:
        return 2;
    case FMT_ARGB8888:
    case FMT_RGBA8888:
        return 4;
    default:
        return 0;
    }
}

static inline float expand(uint32_t v, int bits)
{
    return (float)v / (float)((1u << bits) - 1);
}

/* Convert a texel or colour buffer pixel to r, g, b, a in [0, 1] */
static void ati_3d_unpack(uint32_t format, uint32_t v, float c[4])
{
    switch (format) {
    case FMT_I8:
        c[0] = c[1] = c[2] = c[3] = expand(v & 0xff, 8);
        break;
    case FMT_AI88:
        c[0] = c[1] = c[2] = expand(v & 0xff, 8);
        c[3] = expand(v >> 8, 8);
        break;
    case FMT_RGB332:
        c[0] = expand((v >> 5) & 7, 3);
        c[1] = expand((v >> 2) & 7, 3);
        c[2] = expand(v & 3, 2);
        c[3] = 1.0f;
        break;
    case FMT_ARGB1555:
        c[0] = expand((v >> 10) & 0x1f, 5);
        c[1] = expand((v >> 5) & 0x1f, 5);
        c[2] = expand(v & 0x1f, 5);
        c[3] = (v & 0x8000) ? 1.0f : 0.0f;
        break;
    case FMT_RGB565:
        c[0] = expand((v >> 11) & 0x1f, 5);
        c[1] = expand((v >> 5) & 0x3f, 6);
        c[2] = expand(v & 0x1f, 5);
        c[3] = 1.0f;
        break;
    case FMT_ARGB4444:
        c[0] = expand((v >> 8) & 0xf, 4);
        c[1] = expand((v >> 4) & 0xf, 4);
        c[2] = expand(v & 0xf, 4);
        c[3] = expand(v >> 12, 4);
        break;
    case FMT_RGBA8888:
        c[0] = expand(v >> 24, 8);
        c[1] = expand((v >> 16) & 0xff, 8);
        c[2] = expand((v >> 8) & 0xff, 8);
        c[3] = expand(v & 0xff, 8);
        break;
    case FMT_ARGB8888:
    default:
        c[0] = expand((v >> 16) & 0xff, 8);
        c[1] = expand((v >> 8) & 0xff, 8);
        c[2] = expand(v & 0xff, 8);
        c[3] = expand(v >> 24, 8);
        break;
    }
}

static inline uint32_t quant(float v, int bits)
{
    float max = (float)((1u << bits) - 1);

    v = v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
    return (uint32_t)(v * max + 0.5f);
}

static uint32_t ati_3d_pack(uint32_t format, const float c[4])
{
    switch (format) {
    case FMT_ARGB1555:
        return (c[3] >= 0.5f ? 0x8000 : 0) | quant(c[0], 5) << 10 |
               quant(c[1], 5) << 5 | quant(c[2], 5);
    case FMT_RGB565:
        return quant(c[0], 5) << 11 | quant(c[1], 6) << 5 | quant(c[2], 5);
    case FMT_ARGB8888:
    default:
        return quant(c[3], 8) << 24 | quant(c[0], 8) << 16 |
               quant(c[1], 8) << 8 | quant(c[2], 8);
    }
}

static void ati_3d_unpack_argb(uint32_t argb, float c[4])
{
    ati_3d_unpack(FMT_ARGB8888, argb, c);
}

/* Texture coordinate wrapping of PP_TXFILTER */
static int ati_3d_wrap(int i, int size, int mode)
{
    switch (mode) {
    case 0:                     /* wrap */
        i %= size;
        return i < 0 ? i + size : i;
    case 1: {                   /* mirror */
        int period = 2 * size;

        i %= period;
        if (i < 0) {
            i += period;
        }
        return i < size ? i : period - 1 - i;
    }
    default:                    /* clamp to the edge or border */
        return i < 0 ? 0 : (i >= size ? size - 1 : i);
    }
}

/*
 * The engines read video memory in little endian byte order.  Drivers
 * running on big endian hosts store textures in that order, while they
 * store the framebuffer in host order and let the aperture swap it, which
 * this model does not do.
 */
static inline uint32_t ati_tex_ld(const uint8_t *p, int bypp)
{
    switch (bypp) {
    case 1:
        return *p;
    case 2:
        return lduw_le_p(p);
    default:
        return ldl_le_p(p);
    }
}

static void ati_3d_texel(ATITexture *tex, int x, int y, ATIVGAState *s,
                         float c[4])
{
    int bypp = ati_3d_format_bypp(tex->format);
    const uint8_t *p;
    const uint8_t *vram_end = s->vga.vram_ptr + s->vga.vram_size;

    x = ati_3d_wrap(x, tex->width, tex->clamp_s);
    y = ati_3d_wrap(y, tex->height, tex->clamp_t);
    p = tex->bits + y * tex->pitch + x * bypp;
    if (p < s->vga.vram_ptr || p + bypp > vram_end) {
        c[0] = c[1] = c[2] = c[3] = 0.0f;
        return;
    }
    ati_3d_unpack(tex->format, ati_tex_ld(p, bypp), c);
}

static void ati_3d_sample(ATI3DCtx *ctx, float s, float t, float c[4])
{
    ATITexture *tex = &ctx->tex;
    float u = s * tex->width, v = t * tex->height;

    if (!tex->linear) {
        ati_3d_texel(tex, (int)floorf(u), (int)floorf(v), ctx->s, c);
        return;
    }

    u -= 0.5f;
    v -= 0.5f;
    {
        int x0 = (int)floorf(u), y0 = (int)floorf(v);
        float fx = u - x0, fy = v - y0;
        float c00[4], c10[4], c01[4], c11[4];

        ati_3d_texel(tex, x0, y0, ctx->s, c00);
        ati_3d_texel(tex, x0 + 1, y0, ctx->s, c10);
        ati_3d_texel(tex, x0, y0 + 1, ctx->s, c01);
        ati_3d_texel(tex, x0 + 1, y0 + 1, ctx->s, c11);
        for (int i = 0; i < 4; i++) {
            float a = c00[i] + (c10[i] - c00[i]) * fx;
            float b = c01[i] + (c11[i] - c01[i]) * fx;

            c[i] = a + (b - a) * fy;
        }
    }
}

/* Inputs of the texture combiner */
static float ati_3d_color_arg(ATI3DCtx *ctx, uint32_t arg, int i,
                              const float diffuse[4], const float texel[4])
{
    switch (arg) {
    case 2:                     /* current colour, the diffuse in stage 0 */
    case 4:
        return diffuse[i];
    case 3:
    case 5:
        return diffuse[3];
    case 8:
        return ctx->tfactor[i];
    case 9:
        return ctx->tfactor[3];
    case 10:
        return texel[i];
    case 11:
        return texel[3];
    default:                    /* zero, specular, other textures */
        return 0.0f;
    }
}

static float ati_3d_alpha_arg(ATI3DCtx *ctx, uint32_t arg,
                              const float diffuse[4], const float texel[4])
{
    switch (arg) {
    case 1:                     /* current alpha, the diffuse in stage 0 */
    case 2:
        return diffuse[3];
    case 4:
        return ctx->tfactor[3];
    case 5:
        return texel[3];
    default:
        return 0.0f;
    }
}

static float ati_3d_combine(uint32_t cntl, float a, float b, float c)
{
    static const float scale[] = { 1.0f, 2.0f, 4.0f, 1.0f };
    float r;

    if (cntl & (1u << 15)) {
        a = 1.0f - a;
    }
    if (cntl & (1u << 16)) {
        b = 1.0f - b;
    }
    if (cntl & (1u << 17)) {
        c = 1.0f - c;
    }
    switch ((cntl >> 18) & 7) {
    case 1:                     /* subtract */
        r = a * b - c;
        break;
    case 2:                     /* add signed */
        r = a * b + c - 0.5f;
        break;
    case 3:                     /* blend */
        r = a * b + c * (1.0f - b);
        break;
    default:                    /* add */
        r = a * b + c;
        break;
    }
    r *= scale[(cntl >> 21) & 3];
    return r < 0.0f ? 0.0f : (r > 1.0f ? 1.0f : r);
}

static void ati_3d_shade(ATI3DCtx *ctx, const float diffuse[4], float s,
                         float t, float out[4])
{
    float texel[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    uint32_t cb = ctx->cblend, ab = ctx->ablend;

    if (!ctx->texture) {
        memcpy(out, diffuse, sizeof(float) * 4);
        return;
    }
    ati_3d_sample(ctx, s, t, texel);
    if (!ctx->combine) {
        memcpy(out, texel, sizeof(float) * 4);
        return;
    }
    for (int i = 0; i < 3; i++) {
        out[i] = ati_3d_combine(cb,
            ati_3d_color_arg(ctx, cb & 0x1f, i, diffuse, texel),
            ati_3d_color_arg(ctx, (cb >> 5) & 0x1f, i, diffuse, texel),
            ati_3d_color_arg(ctx, (cb >> 10) & 0x1f, i, diffuse, texel));
    }
    out[3] = ati_3d_combine(ab,
        ati_3d_alpha_arg(ctx, ab & 0xf, diffuse, texel),
        ati_3d_alpha_arg(ctx, (ab >> 4) & 0xf, diffuse, texel),
        ati_3d_alpha_arg(ctx, (ab >> 8) & 0xf, diffuse, texel));
}

/* Blend factors of RB3D_BLENDCNTL */
static void ati_3d_factor(uint32_t f, const float src[4], const float dst[4],
                          float out[4])
{
    for (int i = 0; i < 4; i++) {
        switch (f) {
        case 32:
            out[i] = 0.0f;
            break;
        case 34:
            out[i] = src[i];
            break;
        case 35:
            out[i] = 1.0f - src[i];
            break;
        case 36:
            out[i] = dst[i];
            break;
        case 37:
            out[i] = 1.0f - dst[i];
            break;
        case 38:
            out[i] = src[3];
            break;
        case 39:
            out[i] = 1.0f - src[3];
            break;
        case 40:
            out[i] = dst[3];
            break;
        case 41:
            out[i] = 1.0f - dst[3];
            break;
        case 42:
            out[i] = i == 3 ? 1.0f : MIN(src[3], 1.0f - dst[3]);
            break;
        case 33:
        default:
            out[i] = 1.0f;
            break;
        }
    }
}

static void ati_3d_plot(ATI3DCtx *ctx, int x, int y, const float src[4])
{
    ATIVGAState *s = ctx->s;
    uint8_t *p = ctx->dst + y * ctx->dst_pitch + x * ctx->dst_bypp;
    uint32_t old, v;

    if (p < s->vga.vram_ptr ||
        p + ctx->dst_bypp > s->vga.vram_ptr + s->vga.vram_size) {
        return;
    }

    old = ati_vram_ld(s, p, ctx->dst_bypp);
    if (ctx->blend) {
        float dst[4], sf[4], df[4], out[4];
        uint32_t fcn = (ctx->blendcntl >> 12) & 3;

        ati_3d_unpack(ctx->dst_format, old, dst);
        ati_3d_factor((ctx->blendcntl >> 16) & 0x3f, src, dst, sf);
        ati_3d_factor((ctx->blendcntl >> 24) & 0x3f, src, dst, df);
        for (int i = 0; i < 4; i++) {
            out[i] = fcn >= 2 ? src[i] * sf[i] - dst[i] * df[i]
                              : src[i] * sf[i] + dst[i] * df[i];
        }
        v = ati_3d_pack(ctx->dst_format, out);
    } else {
        v = ati_3d_pack(ctx->dst_format, src);
    }
    v = (v & ctx->planemask) | (old & ~ctx->planemask);
    ati_vram_st(s, p, ctx->dst_bypp, v);

    ctx->dirty_y0 = MIN(ctx->dirty_y0, y);
    ctx->dirty_y1 = MAX(ctx->dirty_y1, y);
}

static inline float edge(const ATIVertex *a, const ATIVertex *b, float x,
                         float y)
{
    return (b->x - a->x) * (y - a->y) - (b->y - a->y) * (x - a->x);
}

/* Whether an edge is a top or left edge, which owns its pixels */
static inline bool top_left(const ATIVertex *a, const ATIVertex *b)
{
    float dx = b->x - a->x, dy = b->y - a->y;

    return dy < 0.0f || (dy == 0.0f && dx > 0.0f);
}

static void ati_3d_triangle(ATI3DCtx *ctx, const ATIVertex *v0,
                            const ATIVertex *v1, const ATIVertex *v2)
{
    float area = edge(v0, v1, v2->x, v2->y);
    int x0, y0, x1, y1;
    bool tl0, tl1, tl2;

    if (area == 0.0f) {
        return;
    }
    if (area < 0.0f) {
        const ATIVertex *t = v1;

        v1 = v2;
        v2 = t;
        area = -area;
    }
    tl0 = top_left(v1, v2);
    tl1 = top_left(v2, v0);
    tl2 = top_left(v0, v1);

    x0 = MAX((int)floorf(MIN(MIN(v0->x, v1->x), v2->x)), ctx->clip_x0);
    y0 = MAX((int)floorf(MIN(MIN(v0->y, v1->y), v2->y)), ctx->clip_y0);
    x1 = MIN((int)ceilf(MAX(MAX(v0->x, v1->x), v2->x)), ctx->clip_x1);
    y1 = MIN((int)ceilf(MAX(MAX(v0->y, v1->y), v2->y)), ctx->clip_y1);

    for (int y = y0; y <= y1; y++) {
        float py = y + 0.5f;

        for (int x = x0; x <= x1; x++) {
            float px = x + 0.5f;
            float w0 = edge(v1, v2, px, py);
            float w1 = edge(v2, v0, px, py);
            float w2 = edge(v0, v1, px, py);
            float diffuse[4], out[4], s, t;

            if (w0 < 0.0f || w1 < 0.0f || w2 < 0.0f ||
                (w0 == 0.0f && !tl0) || (w1 == 0.0f && !tl1) ||
                (w2 == 0.0f && !tl2)) {
                continue;
            }
            w0 /= area;
            w1 /= area;
            w2 /= area;
            for (int i = 0; i < 4; i++) {
                diffuse[i] = w0 * v0->c[i] + w1 * v1->c[i] + w2 * v2->c[i];
            }
            s = w0 * v0->s + w1 * v1->s + w2 * v2->s;
            t = w0 * v0->t + w1 * v1->t + w2 * v2->t;
            ati_3d_shade(ctx, diffuse, s, t, out);
            ati_3d_plot(ctx, x, y, out);
        }
    }
}

static bool ati_3d_setup(ATIVGAState *s, ATI3DCtx *ctx)
{
    uint32_t rb3d_cntl = R3D(s, RB3D_CNTL);
    uint32_t pp_cntl = R3D(s, PP_CNTL);
    uint32_t top_left = R3D(s, RE_TOP_LEFT);
    uint32_t width_height = R3D(s, RE_WIDTH_HEIGHT);

    memset(ctx, 0, sizeof(*ctx));
    ctx->s = s;
    ctx->dst_format = (rb3d_cntl >> RB3D_COLORFORMAT_SHIFT) & 0xf;
    switch (ctx->dst_format) {
    case FMT_ARGB1555:
    case FMT_RGB565:
        ctx->dst_bypp = 2;
        break;
    case FMT_ARGB8888:
        ctx->dst_bypp = 4;
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "ati: 3D colour format %d\n",
                      ctx->dst_format);
        return false;
    }
    ctx->dst_offset = ati_mc_to_vram(s, R3D(s, RB3D_COLOROFFSET) & ~0x1f);
    ctx->dst = s->vga.vram_ptr + ctx->dst_offset;
    ctx->dst_pitch = (R3D(s, RB3D_COLORPITCH) & 0x3ff8) * ctx->dst_bypp;
    ctx->clip_x0 = top_left & 0x7ff;
    ctx->clip_y0 = (top_left >> 16) & 0x7ff;
    ctx->clip_x1 = width_height & 0x7ff;
    ctx->clip_y1 = (width_height >> 16) & 0x7ff;
    ctx->blend = rb3d_cntl & RB3D_ALPHA_BLEND_ENABLE;
    ctx->blendcntl = R3D(s, RB3D_BLENDCNTL);
    ctx->planemask = R3D(s, RB3D_PLANEMASK);
    if (ctx->dst_bypp == 2) {
        ctx->planemask &= 0xffff;
    }
    ctx->dirty_y0 = INT_MAX;
    ctx->dirty_y1 = -1;

    ctx->texture = pp_cntl & PP_TEX_0_ENABLE;
    ctx->combine = pp_cntl & PP_TEX_BLEND_0_ENABLE;
    ctx->cblend = R3D(s, PP_TXCBLEND_0);
    ctx->ablend = R3D(s, PP_TXABLEND_0);
    ati_3d_unpack_argb(R3D(s, PP_TFACTOR_0), ctx->tfactor);
    if (ctx->texture) {
        uint32_t format = R3D(s, PP_TXFORMAT_0);
        uint32_t filter = R3D(s, PP_TXFILTER_0);
        ATITexture *tex = &ctx->tex;

        tex->format = format & 0x1f;
        if (!ati_3d_format_bypp(tex->format)) {
            qemu_log_mask(LOG_UNIMP, "ati: 3D texture format %d\n",
                          tex->format);
            return false;
        }
        if (format & (1u << 7)) {           /* non power of two */
            uint32_t size = R3D(s, PP_TEX_SIZE_0);

            tex->width = (size & 0x7ff) + 1;
            tex->height = ((size >> 16) & 0x7ff) + 1;
            tex->pitch = (R3D(s, PP_TEX_PITCH_0) & 0x3fe0) + 32;
        } else {
            tex->width = 1 << ((format >> 8) & 0xf);
            tex->height = 1 << ((format >> 12) & 0xf);
            tex->pitch = ROUND_UP(tex->width *
                                  ati_3d_format_bypp(tex->format), 32);
        }
        tex->bits = s->vga.vram_ptr +
                    ati_mc_to_vram(s, R3D(s, PP_TXOFFSET_0) & ~0x1f);
        tex->clamp_s = (filter >> 15) & 7;
        tex->clamp_t = (filter >> 18) & 7;
        tex->linear = filter & 1;
    }
    return true;
}

static void ati_3d_draw(ATI3DCtx *ctx, uint32_t prim, ATIVertex *v, int n)
{
    switch (prim) {
    case PRIM_TRI_LIST:
        for (int i = 0; i + 2 < n; i += 3) {
            ati_3d_triangle(ctx, &v[i], &v[i + 1], &v[i + 2]);
        }
        break;
    case PRIM_TRI_FAN:
        for (int i = 1; i + 1 < n; i++) {
            ati_3d_triangle(ctx, &v[0], &v[i], &v[i + 1]);
        }
        break;
    case PRIM_TRI_STRIP:
        for (int i = 0; i + 2 < n; i++) {
            ati_3d_triangle(ctx, &v[i], &v[i + 1], &v[i + 2]);
        }
        break;
    case PRIM_RECT_LIST:
        /* The fourth corner completes the parallelogram of three */
        for (int i = 0; i + 2 < n; i += 3) {
            ATIVertex v3 = v[i + 2];

            v3.x = v[i].x + v[i + 2].x - v[i + 1].x;
            v3.y = v[i].y + v[i + 2].y - v[i + 1].y;
            v3.s = v[i].s + v[i + 2].s - v[i + 1].s;
            v3.t = v[i].t + v[i + 2].t - v[i + 1].t;
            ati_3d_triangle(ctx, &v[i], &v[i + 1], &v[i + 2]);
            ati_3d_triangle(ctx, &v[i], &v[i + 2], &v3);
        }
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "ati: 3D primitive type %u\n", prim);
        break;
    }
}

/* Number of dwords of a vertex in the given format */
static int ati_3d_vertex_size(uint32_t fmt)
{
    int n = 2;

    n += !!(fmt & VTX_Z) + !!(fmt & VTX_W0);
    n += (fmt & VTX_FPCOLOR) ? 3 : 0;
    n += !!(fmt & VTX_FPALPHA) + !!(fmt & VTX_PKCOLOR);
    n += (fmt & VTX_FPSPEC) ? 3 : 0;
    n += !!(fmt & VTX_FPFOG) + !!(fmt & VTX_PKSPEC);
    n += (fmt & VTX_ST0) ? 2 : 0;
    n += !!(fmt & VTX_Q0);
    n += (fmt & VTX_ST1) ? 2 : 0;
    n += !!(fmt & VTX_Q1);
    n += (fmt & VTX_ST2) ? 2 : 0;
    n += !!(fmt & VTX_Q2);
    n += (fmt & VTX_ST3) ? 2 : 0;
    n += !!(fmt & VTX_Q3);
    return n;
}

static void ati_3d_parse_vertex(uint32_t fmt, const uint32_t *d,
                                ATIVertex *v)
{
    int i = 0;

    v->x = u32_to_float(d[i++]);
    v->y = u32_to_float(d[i++]);
    i += !!(fmt & VTX_Z) + !!(fmt & VTX_W0);
    v->c[0] = v->c[1] = v->c[2] = v->c[3] = 1.0f;
    if (fmt & VTX_FPCOLOR) {
        v->c[0] = u32_to_float(d[i++]);
        v->c[1] = u32_to_float(d[i++]);
        v->c[2] = u32_to_float(d[i++]);
    }
    if (fmt & VTX_FPALPHA) {
        v->c[3] = u32_to_float(d[i++]);
    }
    if (fmt & VTX_PKCOLOR) {
        ati_3d_unpack_argb(d[i++], v->c);
    }
    i += (fmt & VTX_FPSPEC) ? 3 : 0;
    i += !!(fmt & VTX_FPFOG) + !!(fmt & VTX_PKSPEC);
    v->s = v->t = 0.0f;
    if (fmt & VTX_ST0) {
        v->s = u32_to_float(d[i++]);
        v->t = u32_to_float(d[i++]);
    }
}

static void ati_3d_draw_immd(ATIVGAState *s, const uint32_t *d, int n)
{
    uint32_t fmt, vf_cntl, prim;
    int vsize, count;
    g_autofree ATIVertex *v = NULL;
    ATI3DCtx ctx;

    if (n < 2) {
        return;
    }
    fmt = d[0];
    vf_cntl = d[1];
    prim = vf_cntl & 0xf;
    count = vf_cntl >> 16;
    vsize = ati_3d_vertex_size(fmt);
    trace_ati_3d_draw_immd(fmt, vf_cntl, count);

    if (fmt & ~VTX_SUPPORTED) {
        qemu_log_mask(LOG_UNIMP, "ati: 3D vertex format 0x%x\n", fmt);
        return;
    }
    if ((vf_cntl & VF_PRIM_WALK_MASK) != VF_PRIM_WALK_RING) {
        qemu_log_mask(LOG_UNIMP, "ati: 3D vertex walk 0x%x\n", vf_cntl);
        return;
    }
    if (2 + count * vsize > n) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "ati: 3D_DRAW_IMMD with %d of %d vertices\n",
                      (n - 2) / vsize, count);
        count = (n - 2) / vsize;
    }
    if (!count || !ati_3d_setup(s, &ctx)) {
        return;
    }

    v = g_new(ATIVertex, count);
    for (int i = 0; i < count; i++) {
        ati_3d_parse_vertex(fmt, &d[2 + i * vsize], &v[i]);
    }
    ati_3d_draw(&ctx, prim, v, count);

    trace_ati_3d_drawn(ctx.dst_offset, ctx.dirty_y0, ctx.dirty_y1);
    if (ctx.dirty_y1 >= ctx.dirty_y0) {
        uint64_t start = ctx.dst_offset +
                         (uint64_t)ctx.dirty_y0 * ctx.dst_pitch;
        uint64_t len = (uint64_t)(ctx.dirty_y1 - ctx.dirty_y0 + 1) *
                       ctx.dst_pitch;

        if (start < s->vga.vram_size) {
            memory_region_set_dirty(&s->vga.vram, start,
                                    MIN(len, s->vga.vram_size - start));
        }
    }
}

bool ati_3d_packet_supported(uint8_t opcode)
{
    return opcode == CP_PACKET3_3D_DRAW_IMMD;
}

void ati_3d_packet(ATIVGAState *s, uint8_t opcode, const uint32_t *d, int n)
{
    switch (opcode) {
    case CP_PACKET3_3D_DRAW_IMMD:
        ati_3d_draw_immd(s, d, n);
        break;
    }
}
