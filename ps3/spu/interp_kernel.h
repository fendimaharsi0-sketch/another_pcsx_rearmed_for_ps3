/* Cell SPU vectorized helpers for 320x240 luma conversion and 8x8 block SAD.
 * Scalar fallback when HOST_TEST is defined. */
#ifndef INTERP_KERNEL_H
#define INTERP_KERNEL_H
#include <stdint.h>
#include <stdlib.h>

#ifdef __SPU__
#include <spu_intrinsics.h>

/* Convert 16 big-endian X8R8G8B8 pixels (64 bytes, 16-byte aligned) to 16
 * 8-bit luma bytes: Y = (77*R + 150*G + 29*B + 128) >> 8. */
static inline void interp_rgb_row_320(const uint32_t *src, uint8_t *dst)
{
    const vec_uchar16 *vs = (const vec_uchar16 *)src;
    vec_uchar16 *vd = (vec_uchar16 *)dst;
    const vec_uchar16 sh_r = { 1, 5, 9, 13, 17, 21, 25, 29, 0, 0, 0, 0, 0, 0, 0, 0 };
    const vec_uchar16 sh_g = { 2, 6, 10, 14, 18, 22, 26, 30, 0, 0, 0, 0, 0, 0, 0, 0 };
    const vec_uchar16 sh_b = { 3, 7, 11, 15, 19, 23, 27, 31, 0, 0, 0, 0, 0, 0, 0, 0 };
    const vec_uchar16 sh_widen = { 0,16,1,17,2,18,3,19,4,20,5,21,6,22,7,23 };
    const vec_uchar16 zero = spu_splats((unsigned char)0);
    const vec_ushort8 w_r = spu_splats((unsigned short)77);
    const vec_ushort8 w_g = spu_splats((unsigned short)150);
    const vec_ushort8 w_b = spu_splats((unsigned short)29);
    const vec_ushort8 bias = spu_splats((unsigned short)128);
    const vec_uchar16 pack = { 1, 3, 5, 7, 9, 11, 13, 15, 17, 19, 21, 23, 25, 27, 29, 31 };
    int i;
    for (i = 0; i < 320 / 16; i++) {
        vec_uchar16 p0 = vs[4 * i + 0], p1 = vs[4 * i + 1], p2 = vs[4 * i + 2], p3 = vs[4 * i + 3];
        vec_uchar16 r8a = spu_shuffle(p0, p1, sh_r), r8b = spu_shuffle(p2, p3, sh_r);
        vec_uchar16 g8a = spu_shuffle(p0, p1, sh_g), g8b = spu_shuffle(p2, p3, sh_g);
        vec_uchar16 b8a = spu_shuffle(p0, p1, sh_b), b8b = spu_shuffle(p2, p3, sh_b);
        vec_ushort8 ra = (vec_ushort8)spu_shuffle(zero, r8a, sh_widen);
        vec_ushort8 ga = (vec_ushort8)spu_shuffle(zero, g8a, sh_widen);
        vec_ushort8 ba = (vec_ushort8)spu_shuffle(zero, b8a, sh_widen);
        vec_ushort8 rb = (vec_ushort8)spu_shuffle(zero, r8b, sh_widen);
        vec_ushort8 gb = (vec_ushort8)spu_shuffle(zero, g8b, sh_widen);
        vec_ushort8 bb = (vec_ushort8)spu_shuffle(zero, b8b, sh_widen);
        vec_ushort8 ya = spu_rlmask(bias + ra * w_r + ga * w_g + ba * w_b, -8);
        vec_ushort8 yb = spu_rlmask(bias + rb * w_r + gb * w_g + bb * w_b, -8);
        vd[i] = spu_shuffle((vec_uchar16)ya, (vec_uchar16)yb, pack);
    }
}

/* Unaligned load of 8 bytes from p into bytes 0..7 of a vec_uchar16 (8..15 zero). */
static inline vec_uchar16 load_u8x8(const uint8_t *p)
{
    uintptr_t a = (uintptr_t)p;
    const vec_uchar16 *vp = (const vec_uchar16 *)(a & ~15u);
    const vec_ushort8 base_pat = (vec_ushort8)(vec_uchar16){ 0,1,2,3,4,5,6,7, 8,9,10,11,12,13,14,15 };
    unsigned short o = (unsigned short)(a & 15u);
    vec_uchar16 pat = (vec_uchar16)spu_add(base_pat, spu_splats((unsigned short)((o << 8) | o)));
    return spu_shuffle(vp[0], vp[1], pat);
}

/* 8x8 SAD using SPU absd + sumb when both blocks lie completely inside bounds. */
static inline uint32_t sad8x8_fast(const uint8_t *cur, int cstride, const uint8_t *ref, int rstride)
{
    vec_uint4 acc = spu_splats(0u);
    const vec_uchar16 mask = { 255,255,255,255, 255,255,255,255, 0,0,0,0, 0,0,0,0 };
    const vec_uchar16 zero = spu_splats((unsigned char)0);
    int r;
    for (r = 0; r < 8; r++) {
        vec_uchar16 ca = load_u8x8(cur + r * cstride);
        vec_uchar16 rb = load_u8x8(ref + r * rstride);
        vec_uchar16 d = spu_and(spu_absd(ca, rb), mask);
        acc = spu_add(acc, (vec_uint4)spu_sumb(d, zero));
    }
    /* horizontal sum of 4 u32 lanes */
    acc = spu_add(acc, spu_rlqwbyte(acc, 8));
    acc = spu_add(acc, spu_rlqwbyte(acc, 4));
    return spu_extract(acc, 0);
}
#else
static inline void interp_rgb_row_320(const uint32_t *src, uint8_t *dst)
{
    int x;
    for (x = 0; x < 320; x++) {
        uint32_t p = src[x];
        uint32_t r = (p >> 16) & 0xffu, g = (p >> 8) & 0xffu, b = p & 0xffu;
        dst[x] = (uint8_t)((77u * r + 150u * g + 29u * b + 128u) >> 8);
    }
}

static inline uint32_t sad8x8_fast(const uint8_t *cur, int cstride, const uint8_t *ref, int rstride)
{
    uint32_t s = 0;
    int y, x;
    for (y = 0; y < 8; y++)
        for (x = 0; x < 8; x++)
            s += (uint32_t)abs((int)cur[y * cstride + x] - (int)ref[y * rstride + x]);
    return s;
}
#endif

#endif
