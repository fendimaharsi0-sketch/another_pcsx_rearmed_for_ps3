/* SPU program: the emulator's SPU worker. Two kinds of jobs:
 *  - MDEC: decodes FMV macroblocks. Fetches the job (mdec_job.h), streams the
 *    run-length data in, decodes with the core's own routines
 *    (libpcsxcore/mdec_decode.h, so the output is identical to the PPU's).
 *  - anti-aliasing: a band of rows of the picture the RSX wrote to main memory
 *    (aa_job.h, aa_kernel.h), after waiting for the RSX's label.
 * Runs as a persistent SPU thread: the PPU writes the job to main memory and a
 * word to this thread's inbound mailbox (MDEC job index + 1, or 0x100 + AA job
 * index); the job's sequence number goes to done_ea when its output is in memory.
 * A zero mailbox word ends the thread.
 *
 * Built with -DHOST_TEST, process_job() runs on a PC with memcpy for DMA, and
 * every transfer is checked against the MFC's alignment and size rules. */
#include <stdint.h>
#include <string.h>
#include "mdec_job.h"
#include "aa_job.h"
#include "aa_kernel.h"
#include "interp_job.h"
#include "interp_kernel.h"

/* PS1 data is little-endian: swap on the big-endian PPU/SPU, not on a PC test host */
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#define MDEC_SWAP16(x) ((unsigned short)((((x) & 0xff) << 8) | (((x) >> 8) & 0xff)))
#else
#define MDEC_SWAP16(x) ((unsigned short)(x))
#endif
#include "mdec_decode.h"

#ifdef HOST_TEST
#include <assert.h>
#include <stdio.h>
static void dma_check(const void *ls, uint64_t ea, uint32_t size)
{
    assert(size > 0 && size <= 16384);
    assert(size % 16 == 0);
    assert(((uintptr_t)ls & 15) == 0 && (ea & 15) == 0);
}
#define DMA_GET(ls, ea, size, tag) (dma_check(ls, ea, size), memcpy((ls), (void *)(uintptr_t)(ea), (size)))
#define DMA_PUT(ls, ea, size, tag) (dma_check(ls, ea, size), memcpy((void *)(uintptr_t)(ea), (ls), (size)))
#define DMA_WAIT(mask) ((void)0)
#else
#include <spu_intrinsics.h>
#include <spu_mfcio.h>
#include <sys/spu_thread.h>
#define DMA_GET(ls, ea, size, tag) mfc_get((ls), (ea), (size), (tag), 0, 0)
#define DMA_PUT(ls, ea, size, tag) mfc_put((ls), (ea), (size), (tag), 0, 0)
#define DMA_WAIT(mask) do { mfc_write_tag_mask(mask); spu_mfcstat(MFC_TAG_UPDATE_ALL); } while (0)
#endif

#define TAG_IN   1
#define TAG_OUT0 2            /* + output buffer index */
#define TAG_DONE 4

#define RLBUF  (32 * 1024)    /* run-length data window */
#define OUTMB  16             /* macroblocks per output buffer (12 KiB at 24 bpp, under the 16 KiB DMA limit) */
#define AA_Q   (AA_MAX_W / 4) /* quads per row */
#define AA_CH  4              /* output rows per step */

/* one work area for any job kind (jobs run one at a time) */
static union {
    struct { unsigned char rl[RLBUF]; unsigned char out[2][OUTMB * 768]; } m;
    struct { aa_vu in[AA_CH + 2][AA_Q + 2]; aa_vu out[2][AA_CH][AA_Q]; } a;
    struct {
        uint32_t vec[INTERP_BH][64];
        int8_t   mv_x[INTERP_BH * INTERP_BW];
        int8_t   mv_y[INTERP_BH * INTERP_BW];
        union {
            struct {
                uint8_t cur_l1[INTERP_H / 2][INTERP_W / 2];
                uint8_t cur_l2[INTERP_H / 4][INTERP_W / 4];
                uint8_t prev_l2[INTERP_H / 4][INTERP_W / 4];
                union {
                    uint8_t prev_l1[INTERP_H / 2][INTERP_W / 2];
                    struct {
                        uint32_t xrgb[8][INTERP_W];
                        uint8_t  cy[8][INTERP_W];
                    } strip;
                } u;
            } coarse;
            struct {
                uint8_t cur_y[8][INTERP_W];
                uint8_t prev_win[96][INTERP_W];
            } fine;
        } s;
    } i;
} work __attribute__((aligned(128)));
#define rlbuf  work.m.rl
#define outbuf work.m.out

static mdec_job job __attribute__((aligned(128)));
static aa_job ajob __attribute__((aligned(128)));
static interp_job ijob __attribute__((aligned(128)));
static int blk[6 * 64];
static uint32_t done_word[4] __attribute__((aligned(16)));

/* fetches up to `want` bytes (multiple of 16) from ea into ls, 16 KiB at a time */
static void fetch(unsigned char *ls, uint64_t ea, uint32_t want)
{
    while (want) {
        uint32_t n = want > 16384 ? 16384 : want;
        DMA_GET(ls, ea, n, TAG_IN);
        ls += n; ea += n; want -= n;
    }
    DMA_WAIT(1 << TAG_IN);
}

static void process_job(void)
{
    uint64_t ea = job.rl_ea;          /* next byte to fetch */
    uint32_t left = job.rl_size;      /* bytes still to fetch, multiple of 16 */
    uint32_t have, pos = job.rl_skip; /* valid bytes in rlbuf, read position */
    uint32_t bsize = (job.flags & MDEC_JOB_RGB24) ? 768 : 512;
    int stp = (job.flags & MDEC_JOB_STP) ? 0x8000 : 0, bw = (job.flags & MDEC_JOB_BW) != 0;
    uint32_t i, nb = 0, cur = 0, out_off = 0;
    uint32_t pending = 0;             /* output buffers with a put in flight (bit mask) */

    have = left > RLBUF ? RLBUF : left;
    fetch(rlbuf, ea, have);
    ea += have; left -= have;

    for (i = 0; i < job.count; i++) {
        const unsigned short *p, *e;
        if (have - pos < MDEC_MAX_MB_BYTES && left) {
            /* slide the unread tail (from its 16-byte boundary) to the front, refill */
            uint32_t keep_from = pos & ~15u, keep = have - keep_from, n;
            memmove(rlbuf, rlbuf + keep_from, keep);
            pos -= keep_from; have = keep;
            n = RLBUF - have;
            n &= ~15u;
            if (n > left) n = left;
            fetch(rlbuf + have, ea, n);
            ea += n; left -= n; have += n;
        }
        if (nb == 0 && (pending & (1u << cur))) {   /* reuse: its earlier put must be done */
            DMA_WAIT(1 << (TAG_OUT0 + cur));
            pending &= ~(1u << cur);
        }
        p = (const unsigned short *)(rlbuf + pos);
        e = rl2blk(blk, p, job.iq_y, job.iq_uv);
        pos = (uint32_t)((const unsigned char *)e - rlbuf);
        if (bsize == 768) yuv2rgb24(blk, outbuf[cur] + nb * 768, bw);
        else yuv2rgb15(blk, (unsigned short *)(outbuf[cur] + nb * 512), stp, bw);
        nb++;
        if (nb == OUTMB || i + 1 == job.count) {
            DMA_PUT(outbuf[cur], job.out_ea + out_off, nb * bsize, TAG_OUT0 + cur);
            pending |= 1u << cur;
            out_off += nb * bsize;
            nb = 0; cur ^= 1;
        }
    }
    DMA_WAIT((1 << TAG_OUT0) | (1 << (TAG_OUT0 + 1)));
    /* the output is in memory: tell the PPU */
    done_word[0] = job.seq;
    DMA_PUT(done_word, job.done_ea, 16, TAG_DONE);
    DMA_WAIT(1 << TAG_DONE);
}

/* ---- anti-aliasing ---- */

#ifdef HOST_TEST
static uint32_t dec_now(void) { static uint32_t t = 0xffffffffu; return t -= 1000; }
#else
static uint32_t dec_now(void) { return spu_readch(SPU_RdDec); }   /* counts down */
#endif

static void put_done(uint64_t ea, uint32_t v)
{
    done_word[0] = v;
    DMA_PUT(done_word, ea, 16, TAG_DONE);
    DMA_WAIT(1 << TAG_DONE);
}

/* rows y-1 .. y+n (clamped) into work.a.in[0 .. n+1], padded */
static void aa_fetch(uint32_t y, uint32_t n)
{
    uint32_t k, nq = ajob.width / 4;
    for (k = 0; k < n + 2; k++) {
        int yy = (int)y + (int)k - 1;
        if (yy < 0) yy = 0;
        if (yy >= (int)ajob.height) yy = (int)ajob.height - 1;
        DMA_GET(&work.a.in[k][1], ajob.in_ea + (uint64_t)yy * ajob.pitch, ajob.width * 4, TAG_IN);
    }
    DMA_WAIT(1 << TAG_IN);
    for (k = 0; k < n + 2; k++) aa_pad((uint32_t *)work.a.in[k], (int)nq);
}

static void process_aa(void)
{
    uint32_t y, cur = 0, pending = 0, nq = ajob.width / 4, t0 = dec_now();
    static uint32_t lab[4] __attribute__((aligned(16)));
    if (nq > AA_Q || !nq || ajob.y1 > ajob.height) { put_done(ajob.done_ea, ajob.seq | 0x80000000u); return; }
    for (;;) {                                  /* the RSX has written the picture? */
        DMA_GET(lab, ajob.label_ea, 16, TAG_IN);
        DMA_WAIT(1 << TAG_IN);
        if (lab[0] == ajob.label_value) break;
        if (t0 - dec_now() > ajob.timeout) { put_done(ajob.done_ea, ajob.seq | 0x80000000u); return; }
    }
    for (y = ajob.y0; y < ajob.y1; y += AA_CH) {
        uint32_t n = ajob.y1 - y < AA_CH ? ajob.y1 - y : AA_CH, r;
        aa_fetch(y, n);
        if (pending & (1u << cur)) { DMA_WAIT(1 << (TAG_OUT0 + cur)); pending &= ~(1u << cur); }
        for (r = 0; r < n; r++) {
            aa_row(work.a.in[r], work.a.in[r + 1], work.a.in[r + 2], work.a.out[cur][r], (int)nq);
            DMA_PUT(work.a.out[cur][r], ajob.out_ea + (uint64_t)(y + r) * ajob.pitch, ajob.width * 4, TAG_OUT0 + cur);
        }
        pending |= 1u << cur;
        cur ^= 1;
    }
    DMA_WAIT((1 << TAG_OUT0) | (1 << (TAG_OUT0 + 1)));
    put_done(ajob.done_ea, ajob.seq);
}

static void dma_get_large(void *ls, uint64_t ea, uint32_t size, uint32_t tag)
{
    uint32_t off = 0;
    while (off < size) {
        uint32_t chunk = size - off;
        if (chunk > 16384u) chunk = 16384u;
        DMA_GET((uint8_t *)ls + off, ea + off, chunk, tag);
        off += chunk;
    }
}

static void dma_put_large(const void *ls, uint64_t ea, uint32_t size, uint32_t tag)
{
    uint32_t off = 0;
    while (off < size) {
        uint32_t chunk = size - off;
        if (chunk > 16384u) chunk = 16384u;
        DMA_PUT((void *)((const uint8_t *)ls + off), ea + off, chunk, tag);
        off += chunk;
    }
}

#define INTERP_MAX_MV 40
#define INTERP_LAMBDA 4

static inline int iclamp(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }
static inline int iabs(int v) { return v < 0 ? -v : v; }

static int med3(int a, int b, int c)
{
    if (a > b) { int t = a; a = b; b = t; }
    if (b > c) { b = c; }
    if (a > b) { b = a; }
    return b;
}

static void interp_pred_mv(const int8_t *mx, const int8_t *my, int bx, int by, int w, int *px, int *py)
{
    int vx[3], vy[3], n = 0;
    if (bx > 0) {
        vx[n] = mx[by * w + (bx - 1)];
        vy[n] = my[by * w + (bx - 1)];
        n++;
    }
    if (by > 0) {
        vx[n] = mx[(by - 1) * w + bx];
        vy[n] = my[(by - 1) * w + bx];
        n++;
        if (bx + 1 < w) {
            vx[n] = mx[(by - 1) * w + (bx + 1)];
            vy[n] = my[(by - 1) * w + (bx + 1)];
            n++;
        }
    }
    if (n == 0) { *px = 0; *py = 0; return; }
    if (n == 1) { *px = vx[0]; *py = vy[0]; return; }
    if (n == 2) { *px = (vx[0] + vx[1]) >> 1; *py = (vy[0] + vy[1]) >> 1; return; }
    *px = med3(vx[0], vx[1], vx[2]);
    *py = med3(vy[0], vy[1], vy[2]);
}

static uint32_t interp_cost(const uint8_t *cur, int cs, const uint8_t *prev, int ps,
                            int dx, int dy, int px, int py)
{
    uint32_t sad = sad8x8_fast(cur, cs, prev, ps);
    return sad + (uint32_t)(INTERP_LAMBDA * (iabs(dx - px) + iabs(dy - py)));
}

static uint32_t interp_diamond(const uint8_t *cur, int cs, const uint8_t *prev_buf, int ps,
                               int x0, int y0,
                               int *io_dx, int *io_dy, int px, int py,
                               int rmax, int min_dx, int max_dx, int min_dy, int max_dy,
                               uint32_t *out_sad)
{
    static const int8_t dir[4][2] = { { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 } };
    int bx = iclamp(*io_dx, min_dx, max_dx);
    int by = iclamp(*io_dy, min_dy, max_dy);
    uint32_t best_sad = sad8x8_fast(cur, cs, prev_buf + (y0 + by) * ps + (x0 + bx), ps);
    uint32_t best_cost = best_sad + (uint32_t)(INTERP_LAMBDA * (iabs(bx - px) + iabs(by - py)));
    int step, it, k;
    for (step = 2; step >= 1; step--) {
        if (step > rmax) continue;
        for (it = 0; it < 4; it++) {
            int improved = 0;
            int cx0 = bx, cy0 = by;
            for (k = 0; k < 4; k++) {
                int ndx = cx0 + dir[k][0] * step;
                int ndy = cy0 + dir[k][1] * step;
                uint32_t sad, cost;
                if (ndx < min_dx || ndx > max_dx || ndy < min_dy || ndy > max_dy) continue;
                sad = sad8x8_fast(cur, cs, prev_buf + (y0 + ndy) * ps + (x0 + ndx), ps);
                cost = sad + (uint32_t)(INTERP_LAMBDA * (iabs(ndx - px) + iabs(ndy - py)));
                if (cost < best_cost) {
                    best_cost = cost;
                    best_sad = sad;
                    bx = ndx; by = ndy;
                    improved = 1;
                }
            }
            if (!improved) break;
        }
    }
    *io_dx = bx; *io_dy = by;
    if (out_sad) *out_sad = best_sad;
    return best_cost;
}

static void process_interp(void)
{
    uint32_t t0 = dec_now();
    static uint32_t lab[4] __attribute__((aligned(16)));
    uint32_t strip, y, x;

    for (;;) {
        DMA_GET(lab, ijob.label_ea, 16, TAG_IN);
        DMA_WAIT(1 << TAG_IN);
        if (lab[0] == ijob.label_value) break;
        if (t0 - dec_now() > ijob.timeout) {
            done_word[1] = 0;
            put_done(ijob.done_ea, ijob.seq | 0x80000000u);
            return;
        }
    }

    /* Phase 1: stream 320x240 X8R8G8B8 in 8-row strips -> cur_y + cur_l1 + cur_l2 */
    for (strip = 0; strip < 30; strip++) {
        uint32_t y0 = strip * 8u;
        uint32_t (*xrgb)[INTERP_W] = work.i.s.coarse.u.strip.xrgb;
        uint8_t (*cy)[INTERP_W] = work.i.s.coarse.u.strip.cy;
        DMA_GET(xrgb, ijob.xrgb_ea + (uint64_t)y0 * INTERP_W * 4u, 8u * INTERP_W * 4u, TAG_IN);
        DMA_WAIT(1 << TAG_IN);
        for (y = 0; y < 8; y++)
            interp_rgb_row_320(xrgb[y], cy[y]);
        DMA_PUT(cy, ijob.cur_y_ea + (uint64_t)y0 * INTERP_W, 8u * INTERP_W, TAG_OUT0);
        for (y = 0; y < 4; y++) {
            const uint8_t *r0 = cy[2 * y], *r1 = cy[2 * y + 1];
            uint8_t *d1 = work.i.s.coarse.cur_l1[strip * 4u + y];
            for (x = 0; x < INTERP_W / 2; x++) {
                uint32_t s = (uint32_t)r0[2 * x] + r0[2 * x + 1] + r1[2 * x] + r1[2 * x + 1];
                d1[x] = (uint8_t)((s + 2u) >> 2);
            }
        }
        for (y = 0; y < 2; y++) {
            const uint8_t *r0 = work.i.s.coarse.cur_l1[strip * 4u + 2 * y];
            const uint8_t *r1 = work.i.s.coarse.cur_l1[strip * 4u + 2 * y + 1];
            uint8_t *d2 = work.i.s.coarse.cur_l2[strip * 2u + y];
            for (x = 0; x < INTERP_W / 4; x++) {
                uint32_t s = (uint32_t)r0[2 * x] + r0[2 * x + 1] + r1[2 * x] + r1[2 * x + 1];
                d2[x] = (uint8_t)((s + 2u) >> 2);
            }
        }
        DMA_WAIT(1 << TAG_OUT0);
    }

    dma_put_large(work.i.s.coarse.cur_l1, ijob.cur_l1_ea, sizeof work.i.s.coarse.cur_l1, TAG_OUT0);
    dma_put_large(work.i.s.coarse.cur_l2, ijob.cur_l2_ea, sizeof work.i.s.coarse.cur_l2, TAG_OUT0 + 1);
    DMA_WAIT((1 << TAG_OUT0) | (1 << (TAG_OUT0 + 1)));

    if (!ijob.do_search) {
        done_word[1] = 0;
        put_done(ijob.done_ea, ijob.seq);
        return;
    }

    /* Phase 2a: fetch prev_l2 and prev_l1, run Level 2 (80x60) 20x15 coarse search */
    dma_get_large(work.i.s.coarse.prev_l2, ijob.prev_l2_ea, sizeof work.i.s.coarse.prev_l2, TAG_IN);
    dma_get_large(work.i.s.coarse.u.prev_l1, ijob.prev_l1_ea, sizeof work.i.s.coarse.u.prev_l1, TAG_IN);
    DMA_WAIT(1 << TAG_IN);

    {
        const int lw2 = INTERP_W / 4, lh2 = INTERP_H / 4; /* 80 x 60 */
        const int gw2 = INTERP_BW / 2, gh2 = INTERP_BH / 2; /* 20 x 15 */
        int8_t l2_mx[15 * 20], l2_my[15 * 20];
        int bx2, by2;
        for (by2 = 0; by2 < gh2; by2++) {
            for (bx2 = 0; bx2 < gw2; bx2++) {
                int x0 = iclamp(bx2 * 4 - 2, 0, lw2 - 8);
                int y0 = iclamp(by2 * 4 - 2, 0, lh2 - 8);
                const uint8_t *cur = &work.i.s.coarse.cur_l2[y0][x0];
                int px, py, dx, dy, bdx = 0, bdy = 0;
                uint32_t best_cost = 0xffffffffu;
                interp_pred_mv(l2_mx, l2_my, bx2, by2, gw2, &px, &py);
                for (dy = -10; dy <= 10; dy += 2) {
                    int ry = y0 + dy;
                    if (ry < 0 || ry > lh2 - 8) continue;
                    for (dx = -10; dx <= 10; dx += 2) {
                        int rx = x0 + dx;
                        if (rx < 0 || rx > lw2 - 8) continue;
                        uint32_t c = interp_cost(cur, lw2, &work.i.s.coarse.prev_l2[ry][rx], lw2, dx, dy, px, py);
                        if (c < best_cost) { best_cost = c; bdx = dx; bdy = dy; }
                    }
                }
                if (x0 + px >= 0 && x0 + px <= lw2 - 8 && y0 + py >= 0 && y0 + py <= lh2 - 8) {
                    uint32_t c = interp_cost(cur, lw2, &work.i.s.coarse.prev_l2[y0 + py][x0 + px], lw2, px, py, px, py);
                    if (c < best_cost) { best_cost = c; bdx = px; bdy = py; }
                }
                {
                    int cx0 = bdx, cy0 = bdy;
                    for (dy = cy0 - 1; dy <= cy0 + 1; dy++) {
                        int ry = y0 + dy;
                        if (dy < -10 || dy > 10 || ry < 0 || ry > lh2 - 8) continue;
                        for (dx = cx0 - 1; dx <= cx0 + 1; dx++) {
                            int rx = x0 + dx;
                            if (dx < -10 || dx > 10 || rx < 0 || rx > lw2 - 8) continue;
                            uint32_t c = interp_cost(cur, lw2, &work.i.s.coarse.prev_l2[ry][rx], lw2, dx, dy, px, py);
                            if (c < best_cost) { best_cost = c; bdx = dx; bdy = dy; }
                        }
                    }
                }
                l2_mx[by2 * gw2 + bx2] = (int8_t)bdx;
                l2_my[by2 * gw2 + bx2] = (int8_t)bdy;
            }
        }

        /* Phase 2b: Level 1 (160x120) 40x30 refinement -> work.i.mv_x/y (scaled to L1) */
        {
            const int lw1 = INTERP_W / 2, lh1 = INTERP_H / 2; /* 160 x 120 */
            int bx, by;
            for (by = 0; by < INTERP_BH; by++) {
                for (bx = 0; bx < INTERP_BW; bx++) {
                    int x0 = iclamp(bx * 4 - 2, 0, lw1 - 8);
                    int y0 = iclamp(by * 4 - 2, 0, lh1 - 8);
                    int min_dx = iclamp(-20, -x0, lw1 - 8 - x0), max_dx = iclamp(20, -x0, lw1 - 8 - x0);
                    int min_dy = iclamp(-20, -y0, lh1 - 8 - y0), max_dy = iclamp(20, -y0, lh1 - 8 - y0);
                    const uint8_t *cur = &work.i.s.coarse.cur_l1[y0][x0];
                    int px, py;
                    int bdx = iclamp((int)l2_mx[(by >> 1) * gw2 + (bx >> 1)] * 2, min_dx, max_dx);
                    int bdy = iclamp((int)l2_my[(by >> 1) * gw2 + (bx >> 1)] * 2, min_dy, max_dy);
                    uint32_t best_cost;
                    interp_pred_mv(work.i.mv_x, work.i.mv_y, bx, by, INTERP_BW, &px, &py);
                    px = iclamp(px, min_dx, max_dx);
                    py = iclamp(py, min_dy, max_dy);
                    best_cost = interp_diamond(cur, lw1, &work.i.s.coarse.u.prev_l1[0][0], lw1,
                                               x0, y0, &bdx, &bdy, px, py,
                                               2, min_dx, max_dx, min_dy, max_dy, NULL);
                    if (px != bdx || py != bdy) {
                        int tx = px, ty = py;
                        uint32_t c = interp_diamond(cur, lw1, &work.i.s.coarse.u.prev_l1[0][0], lw1,
                                                    x0, y0, &tx, &ty, px, py,
                                                    1, min_dx, max_dx, min_dy, max_dy, NULL);
                        if (c < best_cost) { best_cost = c; bdx = tx; bdy = ty; }
                    }
                    if (bdx != 0 || bdy != 0) {
                        int tx = 0, ty = 0;
                        uint32_t c = interp_diamond(cur, lw1, &work.i.s.coarse.u.prev_l1[0][0], lw1,
                                                    x0, y0, &tx, &ty, px, py,
                                                    1, min_dx, max_dx, min_dy, max_dy, NULL);
                        if (c < best_cost) { bdx = tx; bdy = ty; }
                    }
                    work.i.mv_x[by * INTERP_BW + bx] = (int8_t)bdx;
                    work.i.mv_y[by * INTERP_BW + bx] = (int8_t)bdy;
                }
            }
        }
    }

    /* Phase 3: Level 0 (320x240) band-by-band refinement using 96-row prev_win */
    {
        uint64_t total_sad = 0;
        int win_y0 = -44; /* prev_win[44 + ry - y0] holds prev_y[ry] when 0 <= ry < INTERP_H */
        int by, bx;
        dma_get_large(&work.i.s.fine.prev_win[44][0], ijob.prev_y_ea, 52u * INTERP_W, TAG_IN);
        DMA_WAIT(1 << TAG_IN);

        for (by = 0; by < INTERP_BH; by++) {
            int y0 = by * 8;
            int min_dy = iclamp(-INTERP_MAX_MV, -y0, INTERP_H - 8 - y0);
            int max_dy = iclamp(INTERP_MAX_MV, -y0, INTERP_H - 8 - y0);
            if (by > 0) {
                int next_row = win_y0 + 96;
                memmove(&work.i.s.fine.prev_win[0][0], &work.i.s.fine.prev_win[8][0], 88u * INTERP_W);
                win_y0 += 8;
                if (next_row < INTERP_H) {
                    int nrows = INTERP_H - next_row;
                    if (nrows > 8) nrows = 8;
                    DMA_GET(&work.i.s.fine.prev_win[88][0],
                            ijob.prev_y_ea + (uint64_t)next_row * INTERP_W,
                            (uint32_t)nrows * INTERP_W, TAG_IN);
                }
            }
            DMA_GET(work.i.s.fine.cur_y, ijob.cur_y_ea + (uint64_t)y0 * INTERP_W, 8u * INTERP_W, TAG_IN);
            DMA_WAIT(1 << TAG_IN);

            for (bx = 0; bx < INTERP_BW; bx++) {
                int x0 = bx * 8;
                int min_dx = iclamp(-INTERP_MAX_MV, -x0, INTERP_W - 8 - x0);
                int max_dx = iclamp(INTERP_MAX_MV, -x0, INTERP_W - 8 - x0);
                const uint8_t *cur = &work.i.s.fine.cur_y[0][x0];
                const uint8_t *pwin = &work.i.s.fine.prev_win[0][0];
                int wy0 = y0 - win_y0; /* == 44 */
                int px, py;
                int bdx = iclamp((int)work.i.mv_x[by * INTERP_BW + bx] * 2, min_dx, max_dx);
                int bdy = iclamp((int)work.i.mv_y[by * INTERP_BW + bx] * 2, min_dy, max_dy);
                uint32_t bsad = 0, best_cost;

                interp_pred_mv(work.i.mv_x, work.i.mv_y, bx, by, INTERP_BW, &px, &py);
                px = iclamp(px, min_dx, max_dx);
                py = iclamp(py, min_dy, max_dy);

                best_cost = interp_diamond(cur, INTERP_W, pwin, INTERP_W,
                                           x0, wy0, &bdx, &bdy, px, py, 2,
                                           min_dx, max_dx, min_dy, max_dy, &bsad);
                if (px != bdx || py != bdy) {
                    int tx = px, ty = py;
                    uint32_t tsad = 0;
                    uint32_t c = interp_diamond(cur, INTERP_W, pwin, INTERP_W,
                                                x0, wy0, &tx, &ty, px, py, 1,
                                                min_dx, max_dx, min_dy, max_dy, &tsad);
                    if (c < best_cost) { best_cost = c; bdx = tx; bdy = ty; bsad = tsad; }
                }
                if (bdx != 0 || bdy != 0) {
                    uint32_t zsad = sad8x8_fast(cur, INTERP_W, pwin + wy0 * INTERP_W + x0, INTERP_W);
                    uint32_t zcost = zsad + (uint32_t)(INTERP_LAMBDA * (iabs(px) + iabs(py)));
                    if (zcost < best_cost) { bdx = 0; bdy = 0; bsad = zsad; }
                }

                work.i.mv_x[by * INTERP_BW + bx] = (int8_t)bdx;
                work.i.mv_y[by * INTERP_BW + bx] = (int8_t)bdy;
                total_sad += bsad;

                {
                    int subx = 0, suby = 0;
                    if ((bdx != 0 || bdy != 0 || bsad >= 384u) && bdx > min_dx && bdx < max_dx) {
                        int sL = (int)sad8x8_fast(cur, INTERP_W, pwin + (wy0 + bdy) * INTERP_W + (x0 + bdx - 1), INTERP_W);
                        int sR = (int)sad8x8_fast(cur, INTERP_W, pwin + (wy0 + bdy) * INTERP_W + (x0 + bdx + 1), INTERP_W);
                        int sC = (int)bsad, denom = sL + sR - 2 * sC;
                        if (denom >= 128 && sC < sL && sC < sR)
                            subx = iclamp(((sL - sR) * 3) / (2 * denom), -1, 1);
                    }
                    if ((bdx != 0 || bdy != 0 || bsad >= 384u) && bdy > min_dy && bdy < max_dy) {
                        int sU = (int)sad8x8_fast(cur, INTERP_W, pwin + (wy0 + bdy - 1) * INTERP_W + (x0 + bdx), INTERP_W);
                        int sD = (int)sad8x8_fast(cur, INTERP_W, pwin + (wy0 + bdy + 1) * INTERP_W + (x0 + bdx), INTERP_W);
                        int sC = (int)bsad, denom = sU + sD - 2 * sC;
                        if (denom >= 128 && sC < sU && sC < sD)
                            suby = iclamp(((sU - sD) * 3) / (2 * denom), -1, 1);
                    }
                    uint32_t ex = (uint32_t)iclamp(128 + bdx * 3 + subx, 2, 254);
                    uint32_t ey = (uint32_t)iclamp(128 + bdy * 3 + suby, 2, 254);
                    uint32_t eb = bsad >> 6;
                    if (eb > 255u) eb = 255u;
                    work.i.vec[by][bx] = (0xffu << 24) | (ex << 16) | (ey << 8) | eb;
                }
            }
        }

        /* 4-neighbor coherent outlier filter (~4 us): snap isolated 1-block glitches */
        for (by = 1; by < INTERP_BH - 1; by++) {
            for (bx = 1; bx < INTERP_BW - 1; bx++) {
                int idx = by * INTERP_BW + bx;
                int nx[4] = { work.i.mv_x[idx - 1], work.i.mv_x[idx + 1], work.i.mv_x[idx - INTERP_BW], work.i.mv_x[idx + INTERP_BW] };
                int ny[4] = { work.i.mv_y[idx - 1], work.i.mv_y[idx + 1], work.i.mv_y[idx - INTERP_BW], work.i.mv_y[idx + INTERP_BW] };
                int minx = nx[0], maxx = nx[0], miny = ny[0], maxy = ny[0], sumx = nx[0], sumy = ny[0], k;
                for (k = 1; k < 4; k++) {
                    if (nx[k] < minx) minx = nx[k];
                    if (nx[k] > maxx) maxx = nx[k];
                    sumx += nx[k];
                    if (ny[k] < miny) miny = ny[k];
                    if (ny[k] > maxy) maxy = ny[k];
                    sumy += ny[k];
                }
                if (maxx - minx <= 4 && maxy - miny <= 4) {
                    int mx = (sumx - minx - maxx + 1) >> 1;
                    int my = (sumy - miny - maxy + 1) >> 1;
                    if (iabs(work.i.mv_x[idx] - mx) + iabs(work.i.mv_y[idx] - my) > 6) {
                        uint32_t ex = (uint32_t)iclamp(128 + mx * 3, 2, 254);
                        uint32_t ey = (uint32_t)iclamp(128 + my * 3, 2, 254);
                        uint32_t eb = work.i.vec[by][bx] & 0xffu;
                        work.i.vec[by][bx] = (0xffu << 24) | (ex << 16) | (ey << 8) | eb;
                    }
                }
            }
        }

        DMA_PUT(work.i.vec, ijob.vec_ea, sizeof work.i.vec, TAG_OUT0);
        DMA_WAIT(1 << TAG_OUT0);
        done_word[1] = (uint32_t)((total_sad * 256ULL) / ((uint64_t)INTERP_BW * INTERP_BH * 64ULL));
        put_done(ijob.done_ea, ijob.seq);
    }
}

/* mailbox word: MDEC job index + 1 (at mdec_ea), 0x100 + AA job index (at aa_ea),
 * or 0x200 (at interp_ea) */
static void run_cmd(uint64_t mdec_ea, uint64_t aa_ea, uint64_t interp_ea, uint32_t cmd)
{
    if (cmd >= 0x200) {
        DMA_GET(&ijob, interp_ea, sizeof ijob, TAG_IN);
        DMA_WAIT(1 << TAG_IN);
        process_interp();
        return;
    }
    if (cmd >= 0x100) {
        DMA_GET(&ajob, aa_ea + (uint64_t)(cmd - 0x100) * sizeof(aa_job), sizeof ajob, TAG_IN);
        DMA_WAIT(1 << TAG_IN);
        process_aa();
        return;
    }
    DMA_GET(&job, mdec_ea + (uint64_t)(cmd - 1) * sizeof(mdec_job), sizeof job, TAG_IN);
    DMA_WAIT(1 << TAG_IN);
    process_job();
}

#ifdef HOST_TEST
void host_spu_mailbox(uint64_t mdec_ea, uint64_t aa_ea, uint32_t cmd) { run_cmd(mdec_ea, aa_ea, 0, cmd); }
void host_spu_interp(uint64_t interp_ea) { run_cmd(0, 0, interp_ea, 0x200); }
#else
int main(uint64_t mdec_ea, uint64_t aa_ea, uint64_t interp_ea, uint64_t arg3)
{
    (void)arg3;
    for (;;) {
        uint32_t cmd = spu_read_in_mbox();
        if (!cmd) break;
        run_cmd(mdec_ea, aa_ea, interp_ea, cmd);
    }
    spu_thread_exit(0);
    return 0;
}
#endif
