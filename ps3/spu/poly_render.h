/* Band renderer shared by the SPU program and the x86 host test.
 * The includer provides:  spu_dma_get(ls, ea, size)  spu_dma_put(ls, ea, size)  (blocking, size <= 16384, multiple of 16)
 * and must include poly_raster.h AFTER defining TEXB/TEXW via the macros below (they use the cache here). */
#ifndef POLY_RENDER_H
#define POLY_RENDER_H
#include <stdint.h>
#include <string.h>
#include "poly_job.h"

#define SR_BUFBYTES   40960                     /* native: (16+2) rows x 2 KB; 2x: (8+2) rows x 4 KB */
#define SR_CLINES     512                       /* texture cache lines of 128 bytes = 64 KB */
#define SR_CHUNK      64                        /* prims per list fetch */

static unsigned char sr_band[SR_BUFBYTES + 128] __attribute__((aligned(128)));
static unsigned char sr_tc[SR_CLINES * 128] __attribute__((aligned(128)));
static unsigned sr_tag[SR_CLINES];        /* line+1, 0 = empty */
static unsigned sr_vgen;                  /* VRAM generation the cache was built for */
static spu_prim_t sr_list[SR_CHUNK] __attribute__((aligned(128)));
static u64w sr_vram;
#ifndef SR_TICK
 #define SR_TICK() 0u
#endif
static unsigned sr_ph[5], sr_phl;
#define PH_RESET() (sr_phl = SR_TICK())
#define PH(k) do { unsigned n_ = SR_TICK(); sr_ph[k] += sr_phl - n_; sr_phl = n_; } while (0)
static unsigned sr_kt[48], sr_kc[48], sr_kp[48], sr_ks[48];
/* bucket = kind*4 + semi*2 + mask: an opaque primitive and a translucent one run
   different loops (the FASTSOLID/g_modtab fast path needs both flags clear), so
   averaging them together hides which of the two costs the time */
static unsigned sr_p[8];   /* 0 miss ticks, 1 misses, 2 band dma ticks, 3 draws, 4 draw ticks, 5 list dma ticks */
#ifdef HOST_TEST
int sr_oob;
#endif

extern void spu_dma_get(void *ls, u64w ea, unsigned size);
extern void spu_dma_put(void *ls, u64w ea, unsigned size);

#ifndef SR_DBG
 #define SR_DBG(band, idx, kind)
#endif
#define SR_AI static inline __attribute__((always_inline))
SR_AI unsigned sr_slot(unsigned line) { return ((line >> 4) * 5 + (line & 15)) & (SR_CLINES - 1); }
static void sr_fill(unsigned slot, unsigned line)
{
    unsigned t0 = SR_TICK();
    spu_dma_get(sr_tc + slot * 128, sr_vram + (u64w)line * 128, 128);
    sr_tag[slot] = line + 1;
    sr_p[0] += t0 - SR_TICK(); sr_p[1]++;
}
SR_AI unsigned char sr_texb(uint32_t off)
{
    unsigned line, s;
#ifdef HOST_TEST
    if (off > 0xfffff) sr_oob++;
#endif
    off &= 0xfffff; line = off >> 7; s = sr_slot(line);
    if (__builtin_expect(sr_tag[s] != line + 1, 0)) sr_fill(s, line);
    return sr_tc[(s << 7) | (off & 127)];
}
/* pointer to texture byte `off` inside the cache (valid up to the end of its 128-byte line) */
SR_AI const unsigned char *sr_texp(uint32_t off)
{
    unsigned line, sl;
    off &= 0xfffff; line = off >> 7; sl = sr_slot(line);
    if (__builtin_expect(sr_tag[sl] != line + 1, 0)) sr_fill(sl, line);
    return sr_tc + ((sl << 7) | (off & 127));
}
#ifdef __SPU__
 #define SR_LE16(p) (__builtin_bswap16(*(const unsigned short *)(p)))
#else
 #define SR_LE16(p) (*(const unsigned short *)(p))
#endif
SR_AI unsigned short sr_texw(uint32_t idx)
{
#ifdef HOST_TEST
    if ((idx << 1) > 0xfffff) sr_oob++;
#endif
    uint32_t off = (idx << 1) & 0xfffff;
    unsigned line = off >> 7, s = sr_slot(line);
    if (__builtin_expect(sr_tag[s] != line + 1, 0)) sr_fill(s, line);
    return SR_LE16(sr_tc + ((s << 7) | (off & 127)));
}
#define SR_TEXB2
SR_AI void sr_texb2(uint32_t o1, uint32_t o2, short *c1, short *c2)
{
    unsigned l1, s1;
    const unsigned char *p1;
    o1 &= 0xfffffu; o2 &= 0xfffffu;
    l1 = o1 >> 7; s1 = sr_slot(l1);
    if (__builtin_expect(sr_tag[s1] != l1 + 1, 0)) sr_fill(s1, l1);
    p1 = sr_tc + (s1 << 7);
    *c1 = p1[o1 & 127];
    if (__builtin_expect((o2 >> 7) == l1, 1)) { *c2 = p1[o2 & 127]; return; }
    *c2 = sr_texb(o2);
}
#define TEXB(off) sr_texb((uint32_t)(off))
#define TEXW(idx) sr_texw((uint32_t)(idx))

unsigned short sr_clutv[256] __attribute__((aligned(16)));
unsigned short sr_clut8[256] __attribute__((aligned(16)));
static unsigned sr_cbase4 = 0xffffffffu, sr_cbase8 = 0xffffffffu;
static uint32_t sr_inv31[1025];
static void sr_inv_init(void)
{
    unsigned k;
    sr_inv31[0] = 0x80000000u;
    for (k = 1; k <= 1024; k++) sr_inv31[k] = (0x80000000u + k - 1u) / k;
}
#define SR_SPAN_DIV
#ifdef __SPU__
SR_AI vec_int4 sr_vdiv4(vec_int4 d, uint32_t M)
{
    vec_int4 sgn = spu_rlmaska(d, -31);
    vec_uint4 a = (vec_uint4)spu_sub(spu_xor(d, sgn), sgn);
    vec_uint4 a_hi = spu_rlmask(a, -16);
    vec_uint4 m = spu_splats(M);
    vec_uint4 m_hi = spu_rlmask(m, -16);
    vec_uint4 ll = spu_mulo((vec_ushort8)a, (vec_ushort8)m);
    vec_uint4 hl = spu_mulo((vec_ushort8)a_hi, (vec_ushort8)m);
    vec_uint4 lh = spu_mulo((vec_ushort8)a, (vec_ushort8)m_hi);
    vec_uint4 hh = spu_mulo((vec_ushort8)a_hi, (vec_ushort8)m_hi);
    vec_uint4 mid = spu_add(spu_add(hl, lh), spu_rlmask(ll, -16));
    vec_int4 q = (vec_int4)spu_add(spu_sl(hh, 1), spu_rlmask(mid, -15));
    return spu_sub(spu_xor(q, sgn), sgn);
}
#endif
SR_AI void sr_span_div2(int32_t du, int32_t dv, int32_t num, int32_t *ox, int32_t *oy)
{
#ifdef __SPU__
    if (__builtin_expect((unsigned)(num - 1) < 1024u, 1)) {
        vec_int4 q = sr_vdiv4((vec_int4){ du, dv, 0, 0 }, sr_inv31[num]);
        *ox = spu_extract(q, 0); *oy = spu_extract(q, 1);
        return;
    }
#endif
    *ox = du / num; *oy = dv / num;
}
SR_AI void sr_span_div5(int32_t du, int32_t dv, int32_t dR, int32_t dG, int32_t dB, int32_t num,
                        int32_t *ox, int32_t *oy, int32_t *oR, int32_t *oG, int32_t *oB)
{
#ifdef __SPU__
    if (__builtin_expect((unsigned)(num - 1) < 1024u, 1)) {
        uint32_t M = sr_inv31[num];
        vec_int4 q0 = sr_vdiv4((vec_int4){ du, dv, dR, dG }, M);
        vec_int4 q1 = sr_vdiv4((vec_int4){ dB, 0, 0, 0 }, M);
        *ox = spu_extract(q0, 0); *oy = spu_extract(q0, 1);
        *oR = spu_extract(q0, 2); *oG = spu_extract(q0, 3);
        *oB = spu_extract(q1, 0);
        return;
    }
#endif
    *ox = du / num; *oy = dv / num; *oR = dR / num; *oG = dG / num; *oB = dB / num;
}
#include "poly_raster.h"
uint32_t sr_modv[16];
static int sr_mkey[5], sr_mvalid;
/* final colour of each 4-bit CLUT entry for the current modulation (0 = transparent texel, else 0x10000|colour);
 * same arithmetic as the paired path of GetTextureTransColG32 for an opaque, unmasked pixel */
static void sr_mod_build(void)
{
    unsigned k;
    if (sr_mvalid && sr_mkey[0] == (int)sr_cbase4 && sr_mkey[1] == g_m1 && sr_mkey[2] == g_m2 && sr_mkey[3] == g_m3 && sr_mkey[4] == (int)sSetMask) return;
    for (k = 0; k < 16; k++) {
        uint32_t c = sr_clutv[k], r, g, b, v;
        if (!c) { sr_modv[k] = 0; continue; }
        r = (((c & 0x001f001f) * g_m1) & 0xFF80FF80) >> 7;
        b = ((((c >> 5) & 0x001f001f) * g_m2) & 0xFF80FF80) >> 7;
        g = ((((c >> 10) & 0x001f001f) * g_m3) & 0xFF80FF80) >> 7;
        if (r & 0x7FE0) r = 0x1f; if (b & 0x7FE0) b = 0x1f; if (g & 0x7FE0) g = 0x1f;
        v = (g << 10) | (b << 5) | r | sSetMask | (c & 0x8000);
        sr_modv[k] = 0x10000 | (v & 0xffff);
    }
    sr_mkey[0] = (int)sr_cbase4; sr_mkey[1] = g_m1; sr_mkey[2] = g_m2; sr_mkey[3] = g_m3; sr_mkey[4] = (int)sSetMask; sr_mvalid = 1;
}
/* fast 2-pixel write for Gouraud-textured opaque loops (GT4/GT8): skips
   branching when both texels are non-zero (the common case on 3D cars/tracks).
   Note: callers pass packed 2x16-bit modulation in m1..m3 (low 16 = pixel j,
   high 16 = pixel j+1). Do NOT multiply packed (r1<<16|r0) * (m_hi<<16|m_lo)
   in 32-bit int: the cross-term (r1*m_lo + r0*m_hi)<<16 corrupts/doubles
   every odd pixel j+1 and creates a checkerboard across scanlines! */
SR_AI void sr_gtx32(uint32_t *pdest, uint32_t color, int32_t m1, int32_t m2, int32_t m3, uint32_t lset)
{
    uint32_t out;
    if (!color) return;
#ifdef __SPU__
    {
        vec_int4 mv = (vec_int4){ m1, m2, m3, 0 };
        vec_int4 m0 = spu_rlmaska(spu_sl(mv, 16), -16);
        vec_int4 m1v = spu_rlmaska(mv, -16);
        vec_uint4 cv = spu_splats(color);
        vec_uint4 c0 = spu_and(spu_rlmask(cv, ((vec_int4){ 0, -5, -10, 0 })), 0x1fu);
        vec_uint4 c1 = spu_and(spu_rlmask(cv, ((vec_int4){ -16, -21, -26, 0 })), 0x1fu);
        vec_int4 p0 = spu_rlmaska(spu_mulo((vec_short8)c0, (vec_short8)m0), -7);
        vec_int4 p1 = spu_rlmaska(spu_mulo((vec_short8)c1, (vec_short8)m1v), -7);
        vec_int4 v31 = spu_splats((int)31);
        vec_uint4 sh;
        p0 = spu_andc(p0, spu_rlmaska(p0, -31));
        p1 = spu_andc(p1, spu_rlmaska(p1, -31));
        p0 = spu_sel(p0, v31, spu_cmpgt(p0, 31));
        p1 = spu_sel(p1, v31, spu_cmpgt(p1, 31));
        sh = spu_or(spu_sl((vec_uint4)p0, ((vec_uint4){ 0u, 5u, 10u, 32u })),
                    spu_sl((vec_uint4)p1, ((vec_uint4){ 16u, 21u, 26u, 32u })));
        out = spu_extract(spu_orx(sh), 0) | lset | (color & 0x80008000u);
    }
#else
    {
        int32_t r0, r1, b0, b1, g0, g1;
        int32_t m1_0 = (int16_t)m1, m1_1 = m1 >> 16;
        int32_t m2_0 = (int16_t)m2, m2_1 = m2 >> 16;
        int32_t m3_0 = (int16_t)m3, m3_1 = m3 >> 16;
        r0 = ((int32_t)(color & 0x1f) * m1_0) >> 7;
        r1 = ((int32_t)((color >> 16) & 0x1f) * m1_1) >> 7;
        b0 = ((int32_t)((color >> 5) & 0x1f) * m2_0) >> 7;
        b1 = ((int32_t)((color >> 21) & 0x1f) * m2_1) >> 7;
        g0 = ((int32_t)((color >> 10) & 0x1f) * m3_0) >> 7;
        g1 = ((int32_t)((color >> 26) & 0x1f) * m3_1) >> 7;
        r0 &= ~(r0 >> 31); if (r0 > 31) r0 = 31;
        r1 &= ~(r1 >> 31); if (r1 > 31) r1 = 31;
        b0 &= ~(b0 >> 31); if (b0 > 31) b0 = 31;
        b1 &= ~(b1 >> 31); if (b1 > 31) b1 = 31;
        g0 &= ~(g0 >> 31); if (g0 > 31) g0 = 31;
        g1 &= ~(g1 >> 31); if (g1 > 31) g1 = 31;
        out = ((uint32_t)g1 << 26) | ((uint32_t)b1 << 21) | ((uint32_t)r1 << 16)
            | ((uint32_t)g0 << 10) | ((uint32_t)b0 << 5) | (uint32_t)r0
            | lset | (color & 0x80008000u);
    }
#endif
    if (__builtin_expect((color & 0xffffu) && (color & 0xffff0000u), 1)) { spu_st32(pdest, out); return; }
    if ((color & 0xffffu) == 0) spu_st32(pdest, (spu_ld32(pdest) & 0xffffu) | (out & 0xffff0000u));
    else                        spu_st32(pdest, (spu_ld32(pdest) & 0xffff0000u) | (out & 0xffffu));
}

/* fast 2-pixel write for semi-transparent textured polys (all 4 ABR modes, per-pixel Gouraud or flat modulation, mixed STP/0x0000) */
static __attribute__((noinline)) void sr_gtx32_semi(uint32_t *pdest, uint32_t color, int32_t m1_s, int32_t m2_s, int32_t m3_s, int abr, uint32_t lset)
{
    uint32_t dst, out;
    if (!color) return;
    dst = spu_ld32(pdest);
#ifdef __SPU__
    {
        const vec_uint4 m1f = (vec_uint4){ 0x1fu, 0x1fu, 0x1fu, 0u };
        vec_int4 mv = (vec_int4){ m1_s, m2_s, m3_s, 0 };
        vec_int4 m0 = spu_rlmaska(spu_sl(mv, 16), -16);
        vec_int4 m1v = spu_rlmaska(mv, -16);
        vec_uint4 cv = spu_splats(color);
        vec_uint4 dv = spu_splats(dst);
        vec_uint4 c0 = spu_and(spu_rlmask(cv, ((vec_int4){ 0, -5, -10, 0 })), m1f);
        vec_uint4 c1 = spu_and(spu_rlmask(cv, ((vec_int4){ -16, -21, -26, 0 })), m1f);
        vec_int4 d0 = (vec_int4)spu_and(spu_rlmask(dv, ((vec_int4){ 0, -5, -10, 0 })), m1f);
        vec_int4 d1 = (vec_int4)spu_and(spu_rlmask(dv, ((vec_int4){ -16, -21, -26, 0 })), m1f);
        vec_int4 mod0_raw = spu_mulo((vec_short8)c0, (vec_short8)m0);
        vec_int4 mod1_raw = spu_mulo((vec_short8)c1, (vec_short8)m1v);
        vec_int4 mod0 = spu_rlmaska(mod0_raw, -7);
        vec_int4 mod1 = spu_rlmaska(mod1_raw, -7);
        vec_int4 b0, b1, v31 = spu_splats((int)31);
        vec_uint4 stp0 = (vec_uint4)spu_rlmaska(spu_sl((vec_int4)cv, 16), -31);
        vec_uint4 stp1 = (vec_uint4)spu_rlmaska((vec_int4)cv, -31);
        vec_uint4 sh;
        if (abr == 0) {
            b0 = spu_rlmaska(spu_add(spu_sl(d0, 7), mod0_raw), -8);
            b1 = spu_rlmaska(spu_add(spu_sl(d1, 7), mod1_raw), -8);
        } else if (abr == 1) {
            b0 = spu_add(d0, mod0);
            b1 = spu_add(d1, mod1);
        } else if (abr == 2) {
            b0 = spu_sub(d0, mod0);
            b1 = spu_sub(d1, mod1);
        } else {
            b0 = spu_add(d0, spu_rlmaska(spu_mulo((vec_short8)spu_rlmask(c0, -2), (vec_short8)m0), -7));
            b1 = spu_add(d1, spu_rlmaska(spu_mulo((vec_short8)spu_rlmask(c1, -2), (vec_short8)m1v), -7));
        }
        b0 = spu_sel(mod0, b0, stp0);
        b1 = spu_sel(mod1, b1, stp1);
        b0 = spu_andc(b0, spu_rlmaska(b0, -31));
        b1 = spu_andc(b1, spu_rlmaska(b1, -31));
        b0 = spu_sel(b0, v31, spu_cmpgt(b0, 31));
        b1 = spu_sel(b1, v31, spu_cmpgt(b1, 31));
        sh = spu_or(spu_sl((vec_uint4)b0, ((vec_uint4){ 0u, 5u, 10u, 32u })),
                    spu_sl((vec_uint4)b1, ((vec_uint4){ 16u, 21u, 26u, 32u })));
        out = spu_extract(spu_orx(sh), 0) | lset | (color & 0x80008000u);
    }
#else
    {
        int32_t c0[3] = { (int32_t)(color & 0x1fu), (int32_t)((color >> 5) & 0x1fu), (int32_t)((color >> 10) & 0x1fu) };
        int32_t c1[3] = { (int32_t)((color >> 16) & 0x1fu), (int32_t)((color >> 21) & 0x1fu), (int32_t)((color >> 26) & 0x1fu) };
        int32_t d0[3] = { (int32_t)(dst & 0x1fu), (int32_t)((dst >> 5) & 0x1fu), (int32_t)((dst >> 10) & 0x1fu) };
        int32_t d1[3] = { (int32_t)((dst >> 16) & 0x1fu), (int32_t)((dst >> 21) & 0x1fu), (int32_t)((dst >> 26) & 0x1fu) };
        int32_t m0v[3] = { (int16_t)m1_s, (int16_t)m2_s, (int16_t)m3_s };
        int32_t m1vv[3] = { m1_s >> 16, m2_s >> 16, m3_s >> 16 }, r0[3], r1[3];
        int k;
        for (k = 0; k < 3; k++) {
            int32_t mod0 = (c0[k] * m0v[k]) >> 7, mod1 = (c1[k] * m1vv[k]) >> 7, b0, b1;
            if (abr == 0)      { b0 = ((d0[k] << 7) + c0[k] * m0v[k]) >> 8; b1 = ((d1[k] << 7) + c1[k] * m1vv[k]) >> 8; }
            else if (abr == 1) { b0 = d0[k] + mod0; b1 = d1[k] + mod1; }
            else if (abr == 2) { b0 = d0[k] - mod0; b1 = d1[k] - mod1; }
            else               { b0 = d0[k] + (((c0[k] >> 2) * m0v[k]) >> 7); b1 = d1[k] + (((c1[k] >> 2) * m1vv[k]) >> 7); }
            r0[k] = (color & 0x8000u) ? b0 : mod0;
            r1[k] = (color & 0x80000000u) ? b1 : mod1;
            if (r0[k] < 0) r0[k] = 0; else if (r0[k] > 31) r0[k] = 31;
            if (r1[k] < 0) r1[k] = 0; else if (r1[k] > 31) r1[k] = 31;
        }
        out = ((uint32_t)r1[2] << 26) | ((uint32_t)r1[1] << 21) | ((uint32_t)r1[0] << 16)
            | ((uint32_t)r0[2] << 10) | ((uint32_t)r0[1] << 5) | (uint32_t)r0[0]
            | lset | (color & 0x80008000u);
    }
#endif
    if (!(color & 0xffffu))     out = (dst & 0xffffu)     | (out & 0xffff0000u);
    if (!(color & 0xffff0000u)) out = (dst & 0xffff0000u) | (out & 0xffffu);
    spu_st32(pdest, out);
}

/* fast 2-pixel write for untextured semi-transparent polys (ABR 1/2/3) */
SR_AI void sr_shade32_abr(uint32_t *pdest, uint32_t color, int abr, uint32_t lset)
{
    uint32_t dst = spu_ld32(pdest), out;
#ifdef __SPU__
    {
        const vec_uint4 m1f = (vec_uint4){ 0x1fu, 0x1fu, 0x1fu, 0u };
        vec_uint4 dv = spu_splats(dst), cv = spu_splats(color);
        vec_int4 d0 = (vec_int4)spu_and(spu_rlmask(dv, ((vec_int4){ 0, -5, -10, 0 })), m1f);
        vec_int4 d1 = (vec_int4)spu_and(spu_rlmask(dv, ((vec_int4){ -16, -21, -26, 0 })), m1f);
        vec_int4 c0 = (vec_int4)spu_and(spu_rlmask(cv, ((vec_int4){ 0, -5, -10, 0 })), m1f);
        vec_int4 c1 = (vec_int4)spu_and(spu_rlmask(cv, ((vec_int4){ -16, -21, -26, 0 })), m1f);
        vec_int4 r0, r1, v31 = spu_splats((int)31);
        vec_uint4 sh;
        if (abr == 1)      { r0 = spu_add(d0, c0); r1 = spu_add(d1, c1); }
        else if (abr == 2) { r0 = spu_sub(d0, c0); r1 = spu_sub(d1, c1); }
        else               { r0 = spu_add(d0, (vec_int4)spu_rlmask((vec_uint4)c0, -2)); r1 = spu_add(d1, (vec_int4)spu_rlmask((vec_uint4)c1, -2)); }
        r0 = spu_andc(r0, spu_rlmaska(r0, -31));
        r1 = spu_andc(r1, spu_rlmaska(r1, -31));
        r0 = spu_sel(r0, v31, spu_cmpgt(r0, 31));
        r1 = spu_sel(r1, v31, spu_cmpgt(r1, 31));
        sh = spu_or(spu_sl((vec_uint4)r0, ((vec_uint4){ 0u, 5u, 10u, 32u })),
                    spu_sl((vec_uint4)r1, ((vec_uint4){ 16u, 21u, 26u, 32u })));
        out = spu_extract(spu_orx(sh), 0) | lset;
    }
#else
    {
        int32_t d0[3] = { (int32_t)(dst & 0x1fu), (int32_t)((dst >> 5) & 0x1fu), (int32_t)((dst >> 10) & 0x1fu) };
        int32_t d1[3] = { (int32_t)((dst >> 16) & 0x1fu), (int32_t)((dst >> 21) & 0x1fu), (int32_t)((dst >> 26) & 0x1fu) };
        int32_t c0[3] = { (int32_t)(color & 0x1fu), (int32_t)((color >> 5) & 0x1fu), (int32_t)((color >> 10) & 0x1fu) };
        int32_t c1[3] = { (int32_t)((color >> 16) & 0x1fu), (int32_t)((color >> 21) & 0x1fu), (int32_t)((color >> 26) & 0x1fu) };
        int32_t r0[3], r1[3];
        int k;
        for (k = 0; k < 3; k++) {
            if (abr == 1)      { r0[k] = d0[k] + c0[k]; r1[k] = d1[k] + c1[k]; }
            else if (abr == 2) { r0[k] = d0[k] - c0[k]; r1[k] = d1[k] - c1[k]; }
            else               { r0[k] = d0[k] + (c0[k] >> 2); r1[k] = d1[k] + (c1[k] >> 2); }
            if (r0[k] < 0) r0[k] = 0; else if (r0[k] > 31) r0[k] = 31;
            if (r1[k] < 0) r1[k] = 0; else if (r1[k] > 31) r1[k] = 31;
        }
        out = ((uint32_t)r1[2] << 26) | ((uint32_t)r1[1] << 21) | ((uint32_t)r1[0] << 16)
            | ((uint32_t)r0[2] << 10) | ((uint32_t)r0[1] << 5) | (uint32_t)r0[0]
            | lset;
    }
#endif
    spu_st32(pdest, out);
}
/* load a CLUT into the 4-bit (sr_clutv) or 8-bit (sr_clut8) local table so
   interleaved 4-bit/8-bit polygons do not evict each other */
static void sr_clut_load(unsigned base, unsigned n)
{
    unsigned k;
    unsigned short *tbl;
    if (n == 16) {
        if (base == sr_cbase4) return;
        sr_mvalid = 0;
        sr_cbase4 = base;
        tbl = sr_clutv;
    } else {
        if (base == sr_cbase8) return;
        sr_cbase8 = base;
        tbl = sr_clut8;
    }
#ifdef __SPU__
    {
        const vec_uchar16 bsw = (vec_uchar16){1,0,3,2,5,4,7,6,9,8,11,10,13,12,15,14};
        uint32_t off = (base << 1) & 0xfffffu;
        vec_uchar16 *dst = (vec_uchar16 *)tbl;
        for (k = 0; k < (n >> 3); k++) {
            const vec_uchar16 *sp = (const vec_uchar16 *)sr_texp(off + (k << 4));
            dst[k] = spu_shuffle(*sp, *sp, bsw);
        }
    }
#else
    for (k = 0; k < n; k++) tbl[k] = sr_texw(base + k);
#endif
}

/* DMA helpers for transfers larger than 16 KB */
static void sr_get_big(void *ls, u64w ea, unsigned size)
{
    while (size) { unsigned n = size > 16384 ? 16384 : size; spu_dma_get(ls, ea, n); ls = (char *)ls + n; ea += n; size -= n; }
}
static void sr_put_big(void *ls, u64w ea, unsigned size)
{
    while (size) { unsigned n = size > 16384 ? 16384 : size; spu_dma_put(ls, ea, n); ls = (char *)ls + n; ea += n; size -= n; }
}

/* draw `n` primitives (list at list_ea) into the bands assigned to `worker` of `nw` */
static void sr_render(u64w list_ea, unsigned n, u64w vram_ea, u64w dest_ea, unsigned hi, unsigned worker, unsigned nw, unsigned vgen)
{
    unsigned band, i, k;
    const unsigned rowb = hi ? 4096 : 2048, bh = hi ? 8 : SPU_BAND_H, nrows = hi==2 ? 768 : hi ? 1024 : 512, nbands = nrows / bh;
    if (!sr_inv31[1]) sr_inv_init();
    sr_vram = vram_ea;
    dshift = hi ? 11 : 10;
    memset(sr_p, 0, sizeof sr_p); memset(sr_kt, 0, sizeof sr_kt); memset(sr_kc, 0, sizeof sr_kc); memset(sr_kp, 0, sizeof sr_kp); memset(sr_ph, 0, sizeof sr_ph); memset(sr_ks, 0, sizeof sr_ks);
    /* keeping the cache across jobs is the point: a job that saw the same VRAM
       generation as the last one reuses the texture lines already in local store
       instead of DMAing them again. The PPU bumps the generation on every write.
       Only the 2x path qualifies: there the SPUs draw into their own shadow buffer,
       so they never write VRAM themselves -- in 1x they draw into VRAM, and their
       own writes would silently invalidate lines the PPU never heard about. */
    if (vgen != sr_vgen || !hi) { memset(sr_tag, 0, sizeof sr_tag); sr_vgen = vgen; }
    sr_cbase4 = sr_cbase8 = 0xffffffffu; sr_mvalid = 0;
    for (band = worker; band < nbands; band += nw) {
        int by0 = band * bh, by1 = by0 + bh, loaded = 0;
        psxDst = (unsigned short *)sr_band - ((by0 - 1) << dshift);
        /* Fetch the first prim chunk once and skip bands with no intersecting prims
           without touching band DMA or texture cache; most 2x 8-row bands in
           mid-frame jobs only receive a subset of the list. */
        for (i = 0; i < n; i += SR_CHUNK) {
            unsigned m = n - i < SR_CHUNK ? n - i : SR_CHUNK;
            int fetched = 0;
            for (k = 0; k < m; k++) {
                const spu_prim_t *p;
                if (!fetched) { unsigned t1 = SR_TICK(); sr_get_big(sr_list, list_ea + (u64w)i * sizeof(spu_prim_t), m * sizeof(spu_prim_t)); fetched = 1; sr_p[5] += t1 - SR_TICK(); }
                p = &sr_list[k];
                if (p->y1 < by0 || p->y0 >= by1) continue;
                /* Horizontal clip reject: avoid band load + SetupSections for
                   primitives wholly outside the clip box */
                if (p->clip[0] > p->clip[2] || p->clip[1] >= by1 || p->clip[3] < by0) continue;
                if (!loaded) {
                    /* rows by0-1 .. by1 (guards included), clamped to VRAM */
                    unsigned t2 = SR_TICK();
                    int r0 = by0 - 1 < 0 ? 0 : by0 - 1, r1 = by1 > (int)nrows - 1 ? (int)nrows - 1 : by1;
                    sr_get_big(sr_band + (r0 - (by0 - 1)) * rowb, dest_ea + (u64w)r0 * rowb, (r1 - r0 + 1) * rowb);
                    loaded = 1; sr_p[2] += t2 - SR_TICK();
                }
                SR_DBG(band, i + k, p->pk * 16 + p->nv * 4 + p->tp);
                { unsigned t3 = SR_TICK(), dt, kb = p->pk < 2 ? p->pk : p->pk < 4 ? 2 + (p->pk - 2) * 3 + (p->tp > 2 ? 2 : p->tp) : p->pk == 4 ? 8 + (p->tp > 2 ? 2 : p->tp) : 11, kk = kb * 4 + (p->semi ? 2 : 0) + (p->mask ? 1 : 0); spu_draw_poly(p, by0, by1); dt = t3 - SR_TICK(); sr_p[4] += dt; sr_p[3]++; sr_kt[kk] += dt; sr_kc[kk]++;
                  { int xa, xb, ya, yb, q, w, h, top;
                    if (p->pk == 4) { xa = p->x[0] + p->x[1]; xb = xa + p->tx[1]; top = p->y[0] + p->y[1]; yb = top + p->ty[1]; if (p->hi) { xa <<= 1; xb <<= 1; top <<= 1; yb <<= 1; } }
                    else if (p->pk == 5) { xa = p->x[0]; xb = p->x[1]; top = p->y[0]; yb = p->y[1]; }
                    else { xa = xb = p->x[0]; top = yb = p->y[0]; for (q = 1; q < p->nv; q++) { if (p->x[q] < xa) xa = p->x[q]; if (p->x[q] > xb) xb = p->x[q]; if (p->y[q] < top) top = p->y[q]; if (p->y[q] > yb) yb = p->y[q]; } }
                    if (xa < p->clip[0]) xa = p->clip[0]; if (xb > p->clip[2]) xb = p->clip[2];
                    ya = top > by0 ? top : by0; if (yb > by1) yb = by1;
                    w = xb - xa; h = yb - ya;
                    if (w > 0 && h > 0) sr_kp[kk] += w * h;
                    if (top < by0) sr_ks[kk] += by0 - top; } }
            }
        }
        if (loaded) { unsigned t4 = SR_TICK();
            sr_put_big(sr_band + rowb, dest_ea + (u64w)by0 * rowb, bh * rowb); sr_p[2] += t4 - SR_TICK(); }
    }
}
#endif
