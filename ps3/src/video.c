/* RSX video output.
 *
 * Three display buffers in RSX memory (two if the third does not fit), flipped on vsync. Each display frame the
 * game picture (a texture in mapped main memory, or the GPU renderer's target in
 * RSX memory) is drawn as a quad into the back buffer, then the CPU-drawn overlay
 * is blended on top. The CPU waits for the previous flip before drawing into the
 * next display buffer. The RSX is not told to wait for the flip right after
 * queueing it: the GPU renderer's work for the next frame does not touch the
 * display buffers, and waiting there idled the RSX until the next vsync every
 * frame (the console log showed 3x + FXAA locked to 30 fps by it). It waits
 * just before the next display pass instead. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <malloc.h>
#include <unistd.h>
#include <rsx/rsx.h>
#include <rsx/rsx_program.h>
#include <sysutil/video.h>
#include <sys/systime.h>
#include "common.h"
#include "shaders.h"
#include "../spu/interp_job.h"

#define CB_SIZE     0x100000
#define HOST_SIZE   (32 * 1024 * 1024)

/* game frame: two XRGB8888 buffers in mapped main memory. The core emulates the
   next frame while the RSX may still be showing the last one, so it always
   renders into the buffer the last queued display frame did not use.
   A slot must hold the largest frame the core can hand over. The SPU renderer's
   enhanced modes present twice the native screen, and the native screen is
   1024x512 at most (that is what the hr_* code clamps to), so the worst case is
   2048x1024 -- the old 1024x512 slot silently cropped the bottom of every game
   drawn taller than 256 lines once enhanced: Bloody Roar 2 (512x480), Tekken 3
   (384x480) and Ehrgeiz (640x480) all lost most of their picture at 1.5x and 2x.
   video_init picks the largest slot that maps, so a machine short of memory
   degrades to the old size instead of losing video. */
#define FRAME_W_MAX 2048
#define FRAME_H_MAX 1024
static unsigned frame_w = 1024, frame_h = 512;
#define FRAME_PITCH (frame_w * 4)
#define FRAME_SIZE  (frame_w * 4 * frame_h)

gcmContextData *rsx_ctx;
static u32 scr_w, scr_h;
static float scr_aspect = 16.f / 9.f;  /* shape of the TV picture */
/* Triple buffering: the next frame is drawn into the buffer that is neither on
   screen (disp) nor waiting for its flip (pend), so the CPU no longer waits for
   the refresh before drawing; it waits only when queueing its flip, if the
   previous one has not happened yet (lv2 reports one pending flip). Waiting
   before drawing cost 5-7 ms a frame (GT2 at 4x: 45 of 60 refreshes got a
   picture). With two buffers it waits before drawing, as before. */
static struct { u32 *ptr; u32 off; } fb[3];
static int nbuf = 2;
static u32 depth_off;
static int cur = -1, disp = 0, pend = -1;
static int shown;               /* game frame buffer read by the last queued display frame */
/* timing stats. No RSX timestamps: PSL1GHT's rsxSetTimeStamp writes past the space
   it reserves and leaves a garbage word in the command buffer, which hangs the RSX. */
static struct { unsigned frames, gpu_late; u64 t0, wait_us, wait_max, gap_max, last, gpu_wait_us; } vs;
/* frame-end label: written by the RSX when it has drawn everything before the
   flip, so the log can tell whether the CPU or the RSX limits the frame rate */
#define FRAME_LABEL 202
static volatile u32 *frame_label; static u32 frame_seq;

static u8 *frames; static u32 frames_off;
static u32 *ovl; static u32 ovl_off; static int ovl_full_flush = 1;

static rsxVertexProgram *vp, *vp_post; static void *vp_ucode, *vp_post_ucode;
static rsxFragmentProgram *fp_blit, *fp_fxaa, *fp_blitd, *fp_fxaad, *fp_color, *fp_colord, *fp_sharp, *fp_sharpd;
/* + with the Colour setting's matrix (blit, blitd, sharp, sharpd), and the picture
   filters of post.fcg (POST_* - 1; quad_clip prog bits 8..11) */
enum { POST_CRT = 1, POST_CRT_FLAT, POST_SCANLINES, POST_LCD, POST_DEDITHER, POST_SHARPEN, POST_CRT_CURVE_LITE, POST_CRT_FLAT_LITE, POST_N = POST_CRT_FLAT_LITE };
static rsxFragmentProgram *fp_col[4], *fp_post[POST_N], *fp_interp, *fp_blitui;
static u32 fp_col_off[4], fp_post_off[POST_N], fp_interp_off, fi_prev_unit, fi_cur_unit, fi_vec_unit;
static u32 fp_blitui_off, blitui_tex_unit, blitui_dep_unit, fi_dep_off;
static int fi_prog_ok, fp_blitui_ok, fi_dep_chan;
static float cmat[3][4];   /* the Colour setting's matrix, by columns (colour_matrix) */
static float fi_m0[4], fi_m1[4];
static int fxaa_test(void);
static void bind_texture(u32 unit, u8 location, u32 offset, unsigned w, unsigned h, u32 pitch, int linear, int swap_rb);
static void quad_clip(float X0, float Y0, float X1, float Y1, float u0, float v0, float u1, float v1,
                      float tx, float ty, int prog);
static u32 fp_blit_off, fp_fxaa_off, fp_blitd_off, fp_fxaad_off, fp_color_off, fp_colord_off, fp_sharp_off, fp_sharpd_off,
    blit_unit, fxaa_unit, color_unit;
/* colour correction (Salsa64/rsxkit mechanism, as the CRT filter used): the
   RSX has no fragment-program constant registers — a const's value lives
   inside the microcode, one copy per instruction that reads it. So the
   colour values patch a CELL shadow copy of the ucode (via the const's
   offset table) and, when anything changed, the shadow is copied into the
   RSX buffer; the next rsxLoadFragmentProgramLocation re-reads it.
   rsxSetFragmentProgramParameter is NOT used: it never delivered a value.
   Two consts (cc_params float4 + cc_gamma float), two programs (plain +
   dithered); the patch runs only when a slider moved, never per frame.
   color_ok is 0 when the programs failed to load: colour never engages and
   the picture is today's. */
static void *color_buf, *colord_buf; static u32 *color_shadow, *colord_shadow;
static u32 color_ucode_size, colord_ucode_size; static int color_ok;
static int cc_applied[6], cc_have_applied;
/* dithering of the RSX renderer's picture (video_set_dither): PS1 pixels per
   texture unit of the game texture; quick: menu redraws skip the smoothing */
static int dith_on, quick; static float dith_nw, dith_nh;

/* vertex slots in RSX memory: per display buffer, up to 4 quads per frame */
#define QUAD_FLOATS 80   /* 4 vertices * (pos2 + uv2 + texel2 + native2 + 3 colour matrix columns of 4) */
#define QUADS 8          /* per display buffer and frame */
static float *vbuf; static u32 vbuf_off; static int quad_n;

unsigned video_width(void) { return scr_w; }
unsigned video_height(void) { return scr_h; }

void video_flush_cpu_writes(const void *p, size_t n)
{
    const char *a = (const char *)((uintptr_t)p & ~(uintptr_t)127), *e = (const char *)p + n;
    for (; a < e; a += 128) __asm__ volatile("dcbst 0,%0" : : "r"(a) : "memory");
    __asm__ volatile("sync" : : : "memory");
}

static u32 load_fp(rsxFragmentProgram *p, u32 *unit, void **buf)
{
    void *uc, *m; u32 sz, off;
    rsxProgramAttrib *a;
    rsxFragmentProgramGetUCode(p, &uc, &sz);
    m = rsxMemalign(64, sz);
    if (!m) return 0;
    memcpy(m, uc, sz);
    rsxAddressToOffset(m, &off);
    a = rsxFragmentProgramGetAttrib(p, "tex");
    *unit = a ? a->index : 0;
    if (buf) *buf = m;
    return off;
}

int video_init(void)
{
    void *host = memalign(1024 * 1024, HOST_SIZE);
    videoState st; videoResolution res; videoConfiguration vc;
    u32 sz; int i;

    if (!host || rsxInit(&rsx_ctx, CB_SIZE, HOST_SIZE, host) != 0 || !rsx_ctx) return 0;
    if (videoGetState(0, 0, &st) != 0 || st.state != 0) return 0;
    if (videoGetResolution(st.displayMode.resolution, &res) != 0) return 0;
    memset(&vc, 0, sizeof vc);
    vc.resolution = st.displayMode.resolution;
    vc.format = VIDEO_BUFFER_FORMAT_XRGB;
    vc.pitch = res.width * 4;
    vc.aspect = st.displayMode.aspect;
    if (videoConfigure(0, &vc, NULL, 0) != 0) return 0;
    gcmSetFlipMode(GCM_FLIP_VSYNC);
    scr_w = res.width; scr_h = res.height;
    scr_aspect = st.displayMode.aspect == VIDEO_ASPECT_4_3 ? 4.f / 3.f : 16.f / 9.f;

    for (i = 0; i < 3; i++) {
        fb[i].ptr = (u32 *)rsxMemalign(64, scr_w * scr_h * 4);
        if (!fb[i].ptr) { if (i < 2) return 0; break; }   /* no third buffer: double buffering */
        memset(fb[i].ptr, 0, scr_w * scr_h * 4);
        rsxAddressToOffset(fb[i].ptr, &fb[i].off);
        gcmSetDisplayBuffer(i, fb[i].off, scr_w * 4, scr_w, scr_h);
        nbuf = i + 1;
    }
    {
        void *d = rsxMemalign(64, scr_w * scr_h * 4);
        if (!d) return 0;
        rsxAddressToOffset(d, &depth_off);
    }
    vbuf = (float *)rsxMemalign(128, 3 * QUADS * QUAD_FLOATS * sizeof(float));
    if (!vbuf) return 0;
    rsxAddressToOffset(vbuf, &vbuf_off);

    /* the two game frame buffers and the overlay share one mapped block. The
       slot is as large as the mapping allows; see the comment on frame_w. */
    {
        unsigned want_w = FRAME_W_MAX, want_h = FRAME_H_MAX, total;
        for (;;) {
            total = 2 * (want_w * 4 * want_h);
            total = (total + 0xfffff) & ~0xfffffu;   /* mapping granularity: 1 MiB */
            total += (OVL_W * OVL_H * 4 + 0xfffff) & ~0xfffffu;
            frames = (u8 *)memalign(1024 * 1024, total);
            if (!frames) return 0;
            memset(frames, 0, total);
            if (gcmMapMainMemory(frames, total, &frames_off) == 0) {
                frame_w = want_w; frame_h = want_h;
                logf_("video: frame slots %ux%u (%u KiB)\n", frame_w, frame_h, (unsigned)(total / 1024));
                break;
            }
            free(frames); frames = NULL;
            if (want_h == FRAME_H_MAX) { want_w = 1024; want_h = 512; continue; }
            return 0;                        /* not even the old size maps */
        }
        ovl = (u32 *)(frames + 2 * FRAME_SIZE);
        ovl_off = frames_off + 2 * FRAME_SIZE;
    }

    vp = (rsxVertexProgram *)quad_vpo;
    rsxVertexProgramGetUCode(vp, &vp_ucode, &sz);
    vp_post = (rsxVertexProgram *)post_vpo;
    rsxVertexProgramGetUCode(vp_post, &vp_post_ucode, &sz);
    fp_blit = (rsxFragmentProgram *)blit_fpo;
    fp_fxaa = (rsxFragmentProgram *)fxaa_fpo;
    if (!(fp_blit_off = load_fp(fp_blit, &blit_unit, NULL))) return 0;
    if (!(fp_fxaa_off = load_fp(fp_fxaa, &fxaa_unit, NULL))) return 0;
    {   /* colour correction: same sampler as the plain ones. Soft-fail: the
           app still runs with today's picture if it cannot load. */
        u32 uc2;
        fp_color = (rsxFragmentProgram *)color_fpo;
        fp_colord = (rsxFragmentProgram *)colord_fpo;
        if ((fp_color_off = load_fp(fp_color, &color_unit, &color_buf)) &&
            (fp_colord_off = load_fp(fp_colord, &uc2, &colord_buf))) {
            void *uc;
            rsxFragmentProgramGetUCode(fp_color, &uc, &sz);
            color_ucode_size = sz;
            color_shadow = malloc(sz);
            if (color_shadow) memcpy(color_shadow, uc, sz);
            rsxFragmentProgramGetUCode(fp_colord, &uc, &sz);
            colord_ucode_size = sz;
            colord_shadow = malloc(sz);
            if (colord_shadow) memcpy(colord_shadow, uc, sz);
            color_ok = color_shadow && colord_shadow;
            if (!color_ok) logf_("video: colour program shadow failed, colour correction off\n");
            if (uc2 != color_unit) logf_("video: colour dithering program uses another texture unit (%u)\n", uc2);
        } else logf_("video: colour program failed to load, colour correction off\n");
    }
    {   /* dithering variants: same samplers as the plain ones */
        u32 ub, uf;
        fp_blitd = (rsxFragmentProgram *)blitd_fpo;
        fp_fxaad = (rsxFragmentProgram *)fxaad_fpo;
        if (!(fp_blitd_off = load_fp(fp_blitd, &ub, NULL)) || !(fp_fxaad_off = load_fp(fp_fxaad, &uf, NULL))) return 0;
        if (ub != blit_unit || uf != fxaa_unit) logf_("video: dithering programs use other texture units (%u %u)\n", ub, uf);
    }
    {   /* the sharp bilinear picture filter (+ dithering): the plain copy's sampler */
        u32 us, ud;
        fp_sharp = (rsxFragmentProgram *)sharp_fpo;
        fp_sharpd = (rsxFragmentProgram *)sharpd_fpo;
        if (!(fp_sharp_off = load_fp(fp_sharp, &us, NULL)) || !(fp_sharpd_off = load_fp(fp_sharpd, &ud, NULL))) return 0;
        if (us != blit_unit || ud != blit_unit) logf_("video: sharp bilinear programs use other texture units (%u %u)\n", us, ud);
    }
    {   /* the Colour variants and the picture filters: the plain copy's sampler */
        static const unsigned char *col[4] = { blitc_fpo, blitdc_fpo, sharpc_fpo, sharpdc_fpo };
        static const unsigned char *post[POST_N] = { post1_fpo, post2_fpo, post3_fpo, post4_fpo, post5_fpo, post6_fpo, post7_fpo, post8_fpo };
        u32 u; int i;
        for (i = 0; i < 4 + POST_N; i++) {
            rsxFragmentProgram **f = i < 4 ? &fp_col[i] : &fp_post[i - 4];
            u32 *o = i < 4 ? &fp_col_off[i] : &fp_post_off[i - 4];
            *f = (rsxFragmentProgram *)(i < 4 ? col[i] : post[i - 4]);
            if (!(*o = load_fp(*f, &u, NULL))) return 0;
            if (u != blit_unit) logf_("video: picture program %d uses another texture unit (%u)\n", i, u);
        }
    }
    {   /* Salsa64-style frame interpolation warp shader (soft-fail if unavailable) */
        rsxProgramAttrib *a;
        u32 u;
        fp_interp = (rsxFragmentProgram *)interp_fpo;
        if ((fp_interp_off = load_fp(fp_interp, &u, NULL))) {
            a = rsxFragmentProgramGetAttrib(fp_interp, "prev_tex"); fi_prev_unit = a ? a->index : 0;
            a = rsxFragmentProgramGetAttrib(fp_interp, "cur_tex");  fi_cur_unit  = a ? a->index : 1;
            a = rsxFragmentProgramGetAttrib(fp_interp, "vec_tex");  fi_vec_unit  = a ? a->index : 2;
            fi_prog_ok = 1;
        } else logf_("video: frame interpolation shader failed to load, interp off\n");
    }
    {   /* Extract RSX HWR Z24S8 stencil bit 1 UI mask into fi.buf.A without touching R.tgt.A */
        rsxProgramAttrib *a;
        u32 u;
        fp_blitui = (rsxFragmentProgram *)blit_ui_fpo;
        if ((fp_blitui_off = load_fp(fp_blitui, &u, NULL))) {
            a = rsxFragmentProgramGetAttrib(fp_blitui, "tex");     blitui_tex_unit = a ? a->index : 0;
            a = rsxFragmentProgramGetAttrib(fp_blitui, "dep_tex"); blitui_dep_unit = a ? a->index : 1;
            fp_blitui_ok = 1;
        } else logf_("video: blit_ui shader failed to load, HWR UI gate off\n");
    }

    if (!fxaa_test()) {
        /* the half-precision FXAA drew wrong on this console: the float build */
        u32 u1, u2;
        fp_fxaa = (rsxFragmentProgram *)fxaaf_fpo; fp_fxaad = (rsxFragmentProgram *)fxaafd_fpo;
        if (!(fp_fxaa_off = load_fp(fp_fxaa, &u1, NULL)) || !(fp_fxaad_off = load_fp(fp_fxaad, &u2, NULL))) return 0;
        fxaa_unit = u1;
        if (!fxaa_test()) logf_("video: the float FXAA program fails its test too: FXAA (RSX) may look wrong\n");
    }

    gcmResetFlipStatus();
    pend = -1; disp = 0; cur = -1;
    logf_("video: %ux%u, resolution id %d, aspect %d, %d display buffers (%s)\n",
          scr_w, scr_h, (int)st.displayMode.resolution, (int)st.displayMode.aspect, nbuf,
          nbuf == 3 ? "triple buffering" : "double buffering: no memory for a third");
    return 1;
}

/* FXAA self-test: the FXAA program on a 64x64 picture with edges, drawn by the
 * RSX and compared with the same algorithm computed here. (The console drew
 * dark outlines with programs the PC model of the shader got right, so the
 * result on the real hardware decides; the log shows what differed.) */
#define FT 64
static float ft_tex(const u32 *t, int x, int y, int ch)
{
    if (x < 0) x = 0;
    if (x > FT - 1) x = FT - 1;
    if (y < 0) y = 0;
    if (y > FT - 1) y = FT - 1;
    return (float)((t[y * FT + x] >> (16 - 8 * ch)) & 255) * (1.f / 255.f);
}
static void ft_sample(const u32 *t, float u, float v, float *o)
{
    float x = u * FT - 0.5f, y = v * FT - 0.5f, fx, fy;
    int x0 = (int)floorf(x), y0 = (int)floorf(y), ch;
    fx = x - x0; fy = y - y0;
    for (ch = 0; ch < 3; ch++)
        o[ch] = (ft_tex(t, x0, y0, ch) * (1 - fx) + ft_tex(t, x0 + 1, y0, ch) * fx) * (1 - fy) +
                (ft_tex(t, x0, y0 + 1, ch) * (1 - fx) + ft_tex(t, x0 + 1, y0 + 1, ch) * fx) * fy;
}
static void ft_ref(const u32 *t, int px, int py, float *out)
{
    float tx = 1.f / FT, u = (px + 0.5f) * tx, v = (py + 0.5f) * tx, h = 0.5f * tx, c[3], m[3];
    float lNW, lNE, lSW, lSE, lM, lMax, lMin, lMaxS, lMinM, dx, dy, r, d1x, d1y, d2x, d2y, mn, a[3], b[3], q[3];
    int k, edge;
    ft_sample(t, u - h, v - h, c); lNW = c[1];
    ft_sample(t, u + h, v - h, c); lNE = c[1];
    ft_sample(t, u - h, v + h, c); lSW = c[1];
    ft_sample(t, u + h, v + h, c); lSE = c[1];
    ft_sample(t, u, v, m);
    lM = m[1] + 1.f / 384.f;
    lMax = fmaxf(fmaxf(lNE, lSE), fmaxf(lNW, lSW)); lMin = fminf(fminf(lNE, lSE), fminf(lNW, lSW));
    lMaxS = fmaxf(lMax, lM); lMinM = fminf(lMin, lM);
    edge = lMaxS - lMinM >= fmaxf(0.05f, lMaxS * 0.125f);
    if (!edge) { for (k = 0; k < 3; k++) out[k] = m[k]; return; }
    dx = (lSW + lSE) - (lNW + lNE); dy = (lNW + lSW) - (lNE + lSE);
    r = 1.f / sqrtf(fmaxf(dx * dx + dy * dy, 1e-4f));
    d1x = dx * r; d1y = dy * r;
    ft_sample(t, u - d1x * 0.5f * tx, v - d1y * 0.5f * tx, a);
    ft_sample(t, u + d1x * 0.5f * tx, v + d1y * 0.5f * tx, c);
    for (k = 0; k < 3; k++) a[k] += c[k];
    mn = fmaxf(fminf(fabsf(d1x), fabsf(d1y)) * 8.f, 1.f / 64.f);
    d2x = fminf(fmaxf(d1x / mn, -2.f), 2.f); d2y = fminf(fmaxf(d1y / mn, -2.f), 2.f);
    ft_sample(t, u - d2x * 2.f * tx, v - d2y * 2.f * tx, b);
    ft_sample(t, u + d2x * 2.f * tx, v + d2y * 2.f * tx, q);
    for (k = 0; k < 3; k++) b[k] = (b[k] + q[k]) * 0.25f + a[k] * 0.25f;
    for (k = 0; k < 3; k++) out[k] = (b[1] < lMin || b[1] > lMax) ? a[k] * 0.5f : b[k];
}
static int fxaa_test(void)
{
    static u32 *src, *dst, src_off, dst_off, dep_off;
    volatile u32 *lab = (volatile u32 *)gcmGetLabelAddress(204);
    gcmSurface sf; int i, x, y, bad = 0, shown = 0, worst = 0, k;
    float scale[4] = { FT * 0.5f, FT * -0.5f, 0.5f, 0.0f }, offs[4] = { FT * 0.5f, FT * 0.5f, 0.5f, 0.0f };
    if (!src) {
        void *d;
        src = (u32 *)rsxMemalign(4096, FT * FT * 4); dst = (u32 *)rsxMemalign(4096, FT * FT * 4); d = rsxMemalign(4096, FT * FT * 4);
        if (!src || !dst || !d) return 1;
        rsxAddressToOffset(src, &src_off); rsxAddressToOffset(dst, &dst_off); rsxAddressToOffset(d, &dep_off);
    }
    for (y = 0; y < FT; y++)          /* a slanted edge, a thin line and a checker corner */
        for (x = 0; x < FT; x++)
            src[y * FT + x] = (x + 2 * y > 90) ? 0xffdcc8b4 : (x == 10 || (x > 40 && y < 12 && ((x ^ y) & 4))) ? 0xfff0f0f0 : 0xff3c4650;
    memset(dst, 0, FT * FT * 4);
    memset(&sf, 0, sizeof sf);
    sf.colorFormat = GCM_SURFACE_X8R8G8B8; sf.colorTarget = GCM_SURFACE_TARGET_0;
    sf.colorLocation[0] = GCM_LOCATION_RSX; sf.colorOffset[0] = dst_off; sf.colorPitch[0] = FT * 4;
    for (i = 1; i < 4; i++) { sf.colorLocation[i] = GCM_LOCATION_RSX; sf.colorOffset[i] = 0; sf.colorPitch[i] = 64; }
    sf.depthFormat = GCM_SURFACE_ZETA_Z24S8; sf.depthLocation = GCM_LOCATION_RSX; sf.depthOffset = dep_off; sf.depthPitch = FT * 4;
    sf.type = GCM_SURFACE_TYPE_LINEAR; sf.antiAlias = GCM_SURFACE_CENTER_1; sf.width = FT; sf.height = FT;
    video_reset_state();
    rsxSetSurface(rsx_ctx, &sf);
    rsxSetViewport(rsx_ctx, 0, 0, FT, FT, 0.0f, 1.0f, scale, offs);
    rsxSetScissor(rsx_ctx, 0, 0, FT, FT);
    bind_texture(fxaa_unit, GCM_LOCATION_RSX, src_off, FT, FT, FT * 4, 1, 0);
    quad_n = 0;
    quad_clip(-1.f, 1.f, 1.f, -1.f, 0.f, 0.f, 1.f, 1.f, 1.f / FT, 1.f / FT, 1);
    quad_n = 0;
    *lab = 0;
    rsxSetWriteBackendLabel(rsx_ctx, 204, 0x5a5a5a5a);
    rsxFlushBuffer(rsx_ctx);
    for (i = 0; i < 20000 && *lab != 0x5a5a5a5a; i++) usleep(50);
    if (*lab != 0x5a5a5a5a) { logf_("video: FXAA self-test: the RSX did not finish\n"); return 1; }
    for (y = 0; y < FT; y++)
        for (x = 0; x < FT; x++) {
            float ref[3]; int d = 0;
            u32 got = dst[y * FT + x];
            ft_ref(src, x, y, ref);
            for (k = 0; k < 3; k++) {
                int g = (int)((got >> (16 - 8 * k)) & 255), w = (int)(ref[k] * 255.f + 0.5f), e = g > w ? g - w : w - g;
                if (e > d) d = e;
            }
            if (d > worst) worst = d;
            if (d > 12) {
                if (shown++ < 4) {
                    logf_("video: FXAA self-test: pixel %d,%d got %06x want %02x%02x%02x\n", x, y, (unsigned)(got & 0xffffff),
                          (int)(ref[0] * 255.f + 0.5f), (int)(ref[1] * 255.f + 0.5f), (int)(ref[2] * 255.f + 0.5f));
                }
                bad++;
            }
        }
    logf_("video: FXAA self-test (%s program): %d of %d pixels wrong, largest difference %d\n",
          fp_fxaa == (rsxFragmentProgram *)fxaa_fpo ? "half" : "float", bad, FT * FT, worst);
    return bad <= FT * FT / 100;
}

void video_shutdown(void)
{
    if (pend >= 0) { while (gcmGetFlipStatus() != 0) usleep(200); disp = pend; pend = -1; }
}

void *video_frame_buffer(size_t *pitch)
{
    *pitch = FRAME_PITCH;
    return frames + (shown ^ 1) * FRAME_SIZE;
}

/* the slot the core may be handed, so the front end can refuse a frame that
   would not fit (the core then uses its own buffer and video_draw_frame copies) */
void video_frame_limits(unsigned *w, unsigned *h)
{
    if (w) *w = frame_w;
    if (h) *h = frame_h;
}

/* the core only redraws the display rectangle: clear leftovers from another game */
void video_clear_frame_buffer(void) { memset(frames, 0, 2 * FRAME_SIZE); }

/* the queued flip has happened (waits for it): its buffer is on screen now.
   stats: counted as the frame's flip wait; rsx_wait: the RSX may only draw into the
   old buffer after the flip (double buffering) */
static void wait_flip(int rsx_wait)
{
    int n = 0;
    u64 w0 = sysGetSystemTime(), w;
    WHERE("waiting for flip");
    if (frame_label && (s32)(*frame_label - frame_seq) < 0) {   /* the RSX is behind */
        u64 g0 = sysGetSystemTime();
        int k = 0;
        vs.gpu_late++;
        while ((s32)(*frame_label - frame_seq) < 0 && ++k < 20000) usleep(50);
        vs.gpu_wait_us += sysGetSystemTime() - g0;
    }
    while (gcmGetFlipStatus() != 0) {
        usleep(200);
        if (++n == 5000) {      /* 1 s: a flip takes at most a frame or two */
            logf_("video: flip not done after 1 s (status %u)\n", (unsigned)gcmGetFlipStatus());
            break;
        }
    }
    gcmResetFlipStatus();
    disp = pend; pend = -1;
    /* the display pass may only start once the flip happened (the CPU just saw it
       happen, so this costs the RSX nothing) */
    if (rsx_wait) gcmSetWaitFlip(rsx_ctx);
    w = sysGetSystemTime() - w0;
    vs.wait_us += w;
    if (w > vs.wait_max) vs.wait_max = w;
}

/* Low latency: waits until the last queued frame is on screen, so the pad is
   read and the next frame emulated right after a refresh and shown at the next
   one. Without it the next frame is emulated while the last one still waits for
   its flip, and is shown a refresh later. Returns how long the RSX was still
   drawing that frame (microseconds). */
unsigned video_wait_shown(void)
{
    u64 g = vs.gpu_wait_us;
    if (pend >= 0) wait_flip(nbuf < 3);
    return (unsigned)(vs.gpu_wait_us - g);
}

/* the buffer to draw the next frame into: not on screen, not waiting for its flip */
static void pick_buffer(void)
{
    int i;
    for (i = 0; i < nbuf; i++)
        if (i != disp && i != pend) { cur = i; return; }
    cur = disp ^ 1;                       /* (two buffers, one pending: cannot happen after wait_flip) */
}

void video_begin(void)
{
    {
        u64 now = sysGetSystemTime();
        if (vs.last && now - vs.last > vs.gap_max) vs.gap_max = now - vs.last;
        vs.last = now;
        if (!vs.t0) vs.t0 = now;
        if (now - vs.t0 >= 10000000) {
            logf_("video: %.1f fps, flip wait avg %.2f ms max %.2f ms, longest frame %.1f ms; "
                  "RSX still drawing when the CPU was ready: %u of %u frames, waited %.2f ms per frame\n",
                  vs.frames * 1e6 / (now - vs.t0), vs.frames ? vs.wait_us / 1000.0 / vs.frames : 0.0,
                  vs.wait_max / 1000.0, vs.gap_max / 1000.0, vs.gpu_late, vs.frames,
                  vs.frames ? vs.gpu_wait_us / 1000.0 / vs.frames : 0.0);
            vs.frames = vs.gpu_late = 0; vs.t0 = now; vs.wait_us = vs.wait_max = vs.gap_max = vs.gpu_wait_us = 0;
        }
    }
    if (pend >= 0 && (nbuf < 3 || gcmGetFlipStatus() == 0))
        wait_flip(nbuf < 3);              /* double buffering: the hidden buffer only once it flipped */
    if (cur < 0) pick_buffer();
    /* the RSX has passed the previous flip, so it is done with everything
       queued before it: the frame buffer used two frames ago is free again.
       (quad_n restarts at the flip, in video_present: a frame begun twice must not
       overwrite vertices the RSX has not drawn yet) */
}

static void set_surface(void)
{
    gcmSurface sf; int i;
    memset(&sf, 0, sizeof sf);
    sf.colorFormat = GCM_SURFACE_X8R8G8B8;
    sf.colorTarget = GCM_SURFACE_TARGET_0;
    sf.colorLocation[0] = GCM_LOCATION_RSX; sf.colorOffset[0] = fb[cur].off; sf.colorPitch[0] = scr_w * 4;
    for (i = 1; i < 4; i++) { sf.colorLocation[i] = GCM_LOCATION_RSX; sf.colorOffset[i] = 0; sf.colorPitch[i] = 64; }
    sf.depthFormat = GCM_SURFACE_ZETA_Z24S8; sf.depthLocation = GCM_LOCATION_RSX;
    sf.depthOffset = depth_off; sf.depthPitch = scr_w * 4;
    sf.type = GCM_SURFACE_TYPE_LINEAR; sf.antiAlias = GCM_SURFACE_CENTER_1;
    sf.width = scr_w; sf.height = scr_h;
    rsxSetSurface(rsx_ctx, &sf);
}

/* state every pass of ours relies on; the GPU renderer changes some of it */
void video_reset_state(void)
{
    float scale[4] = { scr_w * 0.5f, scr_h * -0.5f, 0.5f, 0.0f }, offs[4] = { scr_w * 0.5f, scr_h * 0.5f, 0.5f, 0.0f };
    set_surface();
    rsxSetViewport(rsx_ctx, 0, 0, scr_w, scr_h, 0.0f, 1.0f, scale, offs);
    rsxSetScissor(rsx_ctx, 0, 0, scr_w, scr_h);
    rsxSetColorMask(rsx_ctx, GCM_COLOR_MASK_B | GCM_COLOR_MASK_G | GCM_COLOR_MASK_R | GCM_COLOR_MASK_A);
    rsxSetColorMaskMrt(rsx_ctx, 0);
    rsxSetDepthTestEnable(rsx_ctx, GCM_FALSE);
    rsxSetDepthWriteEnable(rsx_ctx, GCM_FALSE);
    rsxSetCullFaceEnable(rsx_ctx, GCM_FALSE);
    rsxSetBlendEnable(rsx_ctx, GCM_FALSE);
    rsxSetUserClipPlaneControl(rsx_ctx, GCM_USER_CLIP_PLANE_DISABLE, GCM_USER_CLIP_PLANE_DISABLE, GCM_USER_CLIP_PLANE_DISABLE,
                               GCM_USER_CLIP_PLANE_DISABLE, GCM_USER_CLIP_PLANE_DISABLE, GCM_USER_CLIP_PLANE_DISABLE);
}

void video_clear(uint32_t argb)
{
    video_reset_state();
    rsxSetClearColor(rsx_ctx, argb);
    rsxClearSurface(rsx_ctx, GCM_CLEAR_R | GCM_CLEAR_G | GCM_CLEAR_B | GCM_CLEAR_A);
}

/* swap_rb: the GPU renderer's target holds PS1 red in the blue channel */
static void bind_texture(u32 unit, u8 location, u32 offset, unsigned w, unsigned h, u32 pitch, int linear, int swap_rb)
{
    gcmTexture t;
    memset(&t, 0, sizeof t);
    t.format = GCM_TEXTURE_FORMAT_A8R8G8B8 | GCM_TEXTURE_FORMAT_LIN | GCM_TEXTURE_FORMAT_NRM;
    t.mipmap = 1; t.dimension = GCM_TEXTURE_DIMS_2D; t.cubemap = GCM_FALSE;
    t.remap = ((GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_B_SHIFT) |
               (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_G_SHIFT) |
               (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_R_SHIFT) |
               (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_A_SHIFT) |
               ((swap_rb ? GCM_TEXTURE_REMAP_COLOR_R : GCM_TEXTURE_REMAP_COLOR_B) << GCM_TEXTURE_REMAP_COLOR_B_SHIFT) |
               (GCM_TEXTURE_REMAP_COLOR_G << GCM_TEXTURE_REMAP_COLOR_G_SHIFT) |
               ((swap_rb ? GCM_TEXTURE_REMAP_COLOR_B : GCM_TEXTURE_REMAP_COLOR_R) << GCM_TEXTURE_REMAP_COLOR_R_SHIFT) |
               (GCM_TEXTURE_REMAP_COLOR_A << GCM_TEXTURE_REMAP_COLOR_A_SHIFT));
    t.width = w; t.height = h; t.depth = 1; t.location = location;
    t.pitch = pitch; t.offset = offset;
    rsxInvalidateTextureCache(rsx_ctx, GCM_INVALIDATE_TEXTURE);
    rsxLoadTexture(rsx_ctx, unit, &t);
    rsxTextureControl(rsx_ctx, unit, GCM_TRUE, 0 << 8, 12 << 8, GCM_TEXTURE_MAX_ANISO_1);
    rsxTextureFilter(rsx_ctx, unit, 0, linear ? GCM_TEXTURE_LINEAR : GCM_TEXTURE_NEAREST,
                     linear ? GCM_TEXTURE_LINEAR : GCM_TEXTURE_NEAREST, GCM_TEXTURE_CONVOLUTION_QUINCUNX);
    rsxTextureWrapMode(rsx_ctx, unit, GCM_TEXTURE_CLAMP_TO_EDGE, GCM_TEXTURE_CLAMP_TO_EDGE, GCM_TEXTURE_CLAMP_TO_EDGE,
                       0, GCM_TEXTURE_ZFUNC_LESS, 0);
}

void video_set_dither(int on, float native_w, float native_h) { dith_on = on; dith_nw = native_w; dith_nh = native_h; }
void video_redraw_quick(int on) { quick = on; }

/* clip-space rectangle <- texture rectangle (normalised). prog: bit 0 FXAA, bit 1
   PS1 dithering (the texture is the game picture: dith_nw/nh give PS1 pixels),
   bit 2 colour correction (final pass only; with a picture filter the filter
   runs into the FX buffer first and this program draws the buffer to the
   screen; the overlay and the intermediate passes never set it), bit 3 sharp
   bilinear (not with FXAA; the texture bound bilinear; with colour correction
   the sharp pass runs into the FX buffer first), bit 4 the Colour setting's
   matrix (cmat; not
   with FXAA; the colour correction programs always apply the matrix they are
   given, the identity without this bit), bits 8..11 a picture filter of
   post.fcg (POST_*, alone: tx, ty are the size of a PS1 pixel, sharpen: of a
   texel; the "native" coordinates 0..1 across the picture; always with the
   matrix) */
static void quad_clip(float X0, float Y0, float X1, float Y1, float u0, float v0, float u1, float v1,
                      float tx, float ty, int prog)
{
    int fxaa = prog & 1, dith = (prog & 2) != 0, sharp = (prog & 8) != 0, interp = (prog & 32) != 0, blitui = (prog & 64) != 0, post = (prog >> 8) & 15;
    int col = !interp && !blitui && ((prog & 16) || post);
    float n0 = u0 * dith_nw, n1 = u1 * dith_nw, m0 = v0 * dith_nh, m1 = v1 * dith_nh;
    static const float ident[3][4] = { { 1.f, 0.f, 0.f, 0.f }, { 0.f, 1.f, 0.f, 0.f }, { 0.f, 0.f, 1.f, 0.f } };
    const float (*c)[4] = col ? (const float (*)[4])cmat : ident;
    float cp[3][4];
    if (interp || blitui) {
        memcpy(cp[0], fi_m0, 16);
        memcpy(cp[1], fi_m1, 16);
        memset(cp[2], 0, 16);
        c = cp;
    } else if (post) {
        n0 = m0 = 0.f; n1 = m1 = 1.f;
        memcpy(cp, c, sizeof cp);
        cp[0][3] = u1 - u0; cp[1][3] = v1 - v0; cp[2][3] = v0;
        c = cp;
    }
    float *q;
    u32 off;
    int slot = cur * QUADS + quad_n;
    if (quad_n >= QUADS) return;
    quad_n++;
    q = vbuf + slot * QUAD_FLOATS;
    off = vbuf_off + slot * QUAD_FLOATS * sizeof(float);
    {
        float v[4][8] = {
            { X0, Y0, u0, v0, tx, ty, n0, m0 }, { X1, Y0, u1, v0, tx, ty, n1, m0 },
            { X0, Y1, u0, v1, tx, ty, n0, m1 }, { X1, Y1, u1, v1, tx, ty, n1, m1 } };
        int k;
        for (k = 0; k < 4; k++) {
            memcpy(q + k * 20, v[k], sizeof v[k]);
            memcpy(q + k * 20 + 8, c, 12 * sizeof(float));
        }
    }
    __asm__ volatile("sync" : : : "memory");
    rsxInvalidateVertexCache(rsx_ctx);
    rsxBindVertexArrayAttrib(rsx_ctx, GCM_VERTEX_ATTRIB_POS,  0, off,     80, 2, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
    rsxBindVertexArrayAttrib(rsx_ctx, GCM_VERTEX_ATTRIB_TEX0, 0, off + 8, 80, 2, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
    rsxBindVertexArrayAttrib(rsx_ctx, GCM_VERTEX_ATTRIB_TEX1, 0, off + 16, 80, 2, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
    rsxBindVertexArrayAttrib(rsx_ctx, GCM_VERTEX_ATTRIB_TEX2, 0, off + 24, 80, 2, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
    rsxBindVertexArrayAttrib(rsx_ctx, GCM_VERTEX_ATTRIB_TEX3, 0, off + 32, 80, 4, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
    rsxBindVertexArrayAttrib(rsx_ctx, GCM_VERTEX_ATTRIB_TEX4, 0, off + 48, 80, 4, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
    rsxBindVertexArrayAttrib(rsx_ctx, GCM_VERTEX_ATTRIB_TEX5, 0, off + 64, 80, 4, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
    rsxLoadVertexProgram(rsx_ctx, post ? vp_post : vp, post ? vp_post_ucode : vp_ucode);
    video_vp_epoch++;          /* the hardware renderer reloads its own program */
    if (interp) rsxLoadFragmentProgramLocation(rsx_ctx, fp_interp, fp_interp_off, GCM_LOCATION_RSX);
    else if (blitui) rsxLoadFragmentProgramLocation(rsx_ctx, fp_blitui, fp_blitui_off, GCM_LOCATION_RSX);
    else if (prog & 4) rsxLoadFragmentProgramLocation(rsx_ctx, dith ? fp_colord : fp_color, dith ? fp_colord_off : fp_color_off, GCM_LOCATION_RSX);
    else if (fxaa) rsxLoadFragmentProgramLocation(rsx_ctx, dith ? fp_fxaad : fp_fxaa, dith ? fp_fxaad_off : fp_fxaa_off, GCM_LOCATION_RSX);
    else if (post) rsxLoadFragmentProgramLocation(rsx_ctx, fp_post[post - 1], fp_post_off[post - 1], GCM_LOCATION_RSX);
    else if (col) {
        int i = (sharp ? 2 : 0) + dith;
        rsxLoadFragmentProgramLocation(rsx_ctx, fp_col[i], fp_col_off[i], GCM_LOCATION_RSX);
    }
    else if (sharp) rsxLoadFragmentProgramLocation(rsx_ctx, dith ? fp_sharpd : fp_sharp, dith ? fp_sharpd_off : fp_sharp_off, GCM_LOCATION_RSX);
    else rsxLoadFragmentProgramLocation(rsx_ctx, dith ? fp_blitd : fp_blit, dith ? fp_blitd_off : fp_blit_off, GCM_LOCATION_RSX);
    rsxDrawVertexArray(rsx_ctx, GCM_TYPE_TRIANGLE_STRIP, 0, 4);
    /* the matrix columns off again: nothing else reads them, and the hardware
       renderer's draws must not fetch past this small buffer */
    rsxBindVertexArrayAttrib(rsx_ctx, GCM_VERTEX_ATTRIB_TEX3, 0, 0, 0, 0, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
    rsxBindVertexArrayAttrib(rsx_ctx, GCM_VERTEX_ATTRIB_TEX4, 0, 0, 0, 0, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
    rsxBindVertexArrayAttrib(rsx_ctx, GCM_VERTEX_ATTRIB_TEX5, 0, 0, 0, 0, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
}

/* screen rectangle (pixels) <- texture rectangle (normalised) */
static void quad(float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1,
                 float tx, float ty, int fxaa)
{
    quad_clip(x0 / scr_w * 2.f - 1.f, 1.f - y0 / scr_h * 2.f, x1 / scr_w * 2.f - 1.f, 1.f - y1 / scr_h * 2.f,
              u0, v0, u1, v1, tx, ty, fxaa);
}

/* FXAA runs on the game picture at its own resolution (the upscaled target or the
   software frame) into this buffer, which is then scaled to the screen: several
   times fewer pixels than running it on the 1080p output */
#define FX_W 2560
#define FX_H 2048
static u32 fx_off, fx_dep_off; static int fx_ok;

static int fx_alloc(void)
{
    void *c, *d;
    if (fx_ok) return fx_ok > 0;
    c = rsxMemalign(4096, FX_W * 4 * FX_H);
    d = rsxMemalign(4096, FX_W * 4 * FX_H);
    if (!c || !d) { fx_ok = -1; logf_("video: no memory for the FXAA buffer, FXAA runs at screen resolution\n"); return 0; }
    rsxAddressToOffset(c, &fx_off);
    rsxAddressToOffset(d, &fx_dep_off);
    fx_ok = 1;
    return 1;
}

static void fx_surface(unsigned w, unsigned h)
{
    gcmSurface sf; int i;
    float scale[4] = { w * 0.5f, h * -0.5f, 0.5f, 0.0f }, offs[4] = { w * 0.5f, h * 0.5f, 0.5f, 0.0f };
    memset(&sf, 0, sizeof sf);
    sf.colorFormat = GCM_SURFACE_X8R8G8B8;
    sf.colorTarget = GCM_SURFACE_TARGET_0;
    sf.colorLocation[0] = GCM_LOCATION_RSX; sf.colorOffset[0] = fx_off; sf.colorPitch[0] = FX_W * 4;
    for (i = 1; i < 4; i++) { sf.colorLocation[i] = GCM_LOCATION_RSX; sf.colorOffset[i] = 0; sf.colorPitch[i] = 64; }
    sf.depthFormat = GCM_SURFACE_ZETA_Z24S8; sf.depthLocation = GCM_LOCATION_RSX;
    sf.depthOffset = fx_dep_off; sf.depthPitch = FX_W * 4;
    sf.type = GCM_SURFACE_TYPE_LINEAR; sf.antiAlias = GCM_SURFACE_CENTER_1;
    sf.width = w; sf.height = h;
    rsxSetSurface(rsx_ctx, &sf);
    rsxSetViewport(rsx_ctx, 0, 0, w, h, 0.0f, 1.0f, scale, offs);
    rsxSetScissor(rsx_ctx, 0, 0, w, h);
}

/* Patch one const's 4 floats into a colour shadow ucode (rsxkit pattern).
   c->index is a byte offset into the .fpo pointing at the const's offset
   table { u32 num; u32 offset[]; } — every microcode offset where the
   const's value appears. Values are written with 16-bit halves swapped
   (RSX microcode endianness). Returns 1 if anything changed. */
static int color_patch_one(rsxFragmentProgram *fp, u32 *shadow, u32 size, const char *name, const float v[4])
{
    rsxProgramConst *c = rsxFragmentProgramGetConst(fp, name);
    const rsxConstOffsetTable *t;
    u32 w[4]; unsigned i; int changed = 0;
    if (!c || !shadow) return 0;
    t = (const rsxConstOffsetTable *)((const u8 *)fp + c->index);
    /* sanity: a const cannot appear in thousands of instructions; a wild
       table pointer (bad index) must not loop the whole ucode */
    if (t->num > 4096) return 0;
    for (i = 0; i < 4; i++) {
        u32 x;
        memcpy(&x, &v[i], 4);
        w[i] = (x << 16) | (x >> 16);
    }
    for (i = 0; i < t->num; i++) {
        u32 off = t->offset[i];
        /* off is ucode-relative; never write outside the shadow */
        if (off + 16 > size) return 0;
        if (memcmp((u8 *)shadow + off, w, 16)) {
            memcpy((u8 *)shadow + off, w, 16);
            changed = 1;
        }
    }
    return changed;
}

/* Colour correction is on when the programs loaded and any slider is
   non-zero; all zero is the picture as it is, drawn by today's programs. */
static int color_active(void)
{
    return color_ok && (cfg.color_brightness || cfg.color_contrast ||
                        cfg.color_saturation || cfg.color_temperature || cfg.color_gamma ||
                        cfg.color_sharpen);
}

/* Push cfg's slider values into the colour programs, but only when a slider
   moved since the last push: the per-frame cost is a 4-int compare. Panel
   edits apply live, no restart. */
static void color_apply(void)
{
    static int logged;
    int v[6] = { cfg.color_brightness, cfg.color_contrast, cfg.color_saturation, cfg.color_temperature, cfg.color_gamma, cfg.color_sharpen };
    float f[4], g[4], s[4];
    int changed = 0;
    if (!color_ok) return;
    if (cc_have_applied && v[0] == cc_applied[0] && v[1] == cc_applied[1] &&
        v[2] == cc_applied[2] && v[3] == cc_applied[3] && v[4] == cc_applied[4] &&
        v[5] == cc_applied[5]) return;
    /* Gate the once-log on debug_log: logf_ drops lines when debug is off,
       so an ungated once-flag fires (and is lost) on the first colour frame
       of the app session — then no later game in the same launch ever logs. */
    if (!logged && cfg.debug_log) {
        rsxProgramConst *c1, *c2, *g1, *g2, *s1, *s2;
        logged = 1;
        logf_("video: color program num_const %u\n", rsxFragmentProgramGetNumConst(fp_color));
        c1 = rsxFragmentProgramGetConst(fp_color, "cc_params");
        c2 = rsxFragmentProgramGetConst(fp_colord, "cc_params");
        g1 = rsxFragmentProgramGetConst(fp_color, "cc_gamma");
        g2 = rsxFragmentProgramGetConst(fp_colord, "cc_gamma");
        s1 = rsxFragmentProgramGetConst(fp_color, "cc_sharp");
        s2 = rsxFragmentProgramGetConst(fp_colord, "cc_sharp");
        logf_("video: color const cc_params: %s / %s, cc_gamma: %s / %s, cc_sharp: %s / %s\n",
              c1 ? "found" : "NULL", c2 ? "found" : "NULL", g1 ? "found" : "NULL", g2 ? "found" : "NULL", s1 ? "found" : "NULL", s2 ? "found" : "NULL");
    }
    f[0] = (float)v[0]; f[1] = (float)v[1]; f[2] = (float)v[2]; f[3] = (float)v[3];
    g[0] = (float)v[4]; g[1] = 0.0f; g[2] = 0.0f; g[3] = 0.0f;
    s[0] = (float)v[5] * 0.1f; s[1] = 0.0f; s[2] = 0.0f; s[3] = 0.0f;
    changed |= color_patch_one(fp_color, color_shadow, color_ucode_size, "cc_params", f);
    changed |= color_patch_one(fp_colord, colord_shadow, colord_ucode_size, "cc_params", f);
    changed |= color_patch_one(fp_color, color_shadow, color_ucode_size, "cc_gamma", g);
    changed |= color_patch_one(fp_colord, colord_shadow, colord_ucode_size, "cc_gamma", g);
    changed |= color_patch_one(fp_color, color_shadow, color_ucode_size, "cc_sharp", s);
    changed |= color_patch_one(fp_colord, colord_shadow, colord_ucode_size, "cc_sharp", s);
    if (changed) {
        /* The shadow changed: wait until the RSX finished the previous
           frame (CPU poll on the backend label, same pattern as wait_flip),
           then copy the patched ucode into the RSX buffers. The next
           rsxLoadFragmentProgramLocation in quad_clip re-reads it. */
        if (frame_label) {
            unsigned k = 0;
            while ((s32)(*frame_label - frame_seq) < 0 && ++k < 20000) usleep(50);
        }
        memcpy(color_buf, color_shadow, color_ucode_size);
        memcpy(colord_buf, colord_shadow, colord_ucode_size);
    }
    cc_applied[0] = v[0]; cc_applied[1] = v[1]; cc_applied[2] = v[2]; cc_applied[3] = v[3]; cc_applied[4] = v[4]; cc_applied[5] = v[5];
    cc_have_applied = 1;
}

/* ---- edge smoothing on the SPUs ----
 * Each frame the RSX scales the game picture to its screen size into a buffer in
 * main memory (IN) and writes a label; the SPUs (spu_mdec.c, ps3/spu) wait for the
 * label, smooth the edges into OUT, and the next frame shows OUT. One frame later
 * than the other filters, but the RSX only copies. OUT is drawn before the next
 * IN copy and its label are queued, so the SPUs never overwrite OUT while the
 * RSX may still read it; IN is only reused once the SPUs are done with it. */
#define AA_LABEL 203
#define AA_PITCH (1920 * 4)
static struct { u8 *mem; u32 off, size; int ok, pending, stall; unsigned w, h, seq; volatile u32 *label; } sa;

static int sa_alloc(void)
{
    u32 total;
    if (sa.ok) return sa.ok > 0;
    sa.ok = -1;
    sa.size = AA_PITCH * scr_h;
    total = (2 * sa.size + 0xfffff) & ~0xfffffu;          /* mapping granularity: 1 MiB */
    sa.mem = (u8 *)memalign(1024 * 1024, total);
    if (!sa.mem || gcmMapMainMemory(sa.mem, total, &sa.off) != 0) {
        logf_("video: no memory for SPU smoothing, using FXAA on the RSX\n");
        return 0;
    }
    sa.label = (volatile u32 *)gcmGetLabelAddress(AA_LABEL);
    *sa.label = 0;
    sa.ok = 1;
    logf_("video: SPU smoothing buffers %u KiB\n", (unsigned)(total / 1024));
    return 1;
}

/* label value whose bytes 0 and 2 are equal, so it lands in memory the same way
   whether or not this console swaps them (see hwr_rsx.c) */
static u32 sa_label_value(unsigned s) { u32 a = s & 0xff, b = (s >> 8) & 0xff; return b << 24 | a << 16 | b << 8 | a; }

static void sa_surface(unsigned w, unsigned h)
{
    gcmSurface sf; int i;
    float scale[4] = { w * 0.5f, h * -0.5f, 0.5f, 0.0f }, offs[4] = { w * 0.5f, h * 0.5f, 0.5f, 0.0f };
    memset(&sf, 0, sizeof sf);
    sf.colorFormat = GCM_SURFACE_X8R8G8B8;
    sf.colorTarget = GCM_SURFACE_TARGET_0;
    sf.colorLocation[0] = GCM_LOCATION_CELL; sf.colorOffset[0] = sa.off; sf.colorPitch[0] = AA_PITCH;
    for (i = 1; i < 4; i++) { sf.colorLocation[i] = GCM_LOCATION_RSX; sf.colorOffset[i] = 0; sf.colorPitch[i] = 64; }
    /* no depth test: OUT stands in as the (unused) depth buffer */
    sf.depthFormat = GCM_SURFACE_ZETA_Z24S8; sf.depthLocation = GCM_LOCATION_CELL;
    sf.depthOffset = sa.off + sa.size; sf.depthPitch = AA_PITCH;
    sf.type = GCM_SURFACE_TYPE_LINEAR; sf.antiAlias = GCM_SURFACE_CENTER_1;
    sf.width = w; sf.height = h;
    rsxSetSurface(rsx_ctx, &sf);
    rsxSetViewport(rsx_ctx, 0, 0, w, h, 0.0f, 1.0f, scale, offs);
    rsxSetScissor(rsx_ctx, 0, 0, w, h);
}

static void quad(float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1,
                 float tx, float ty, int fxaa);

/* 0: not possible this frame (the caller draws the picture another way) */
static int draw_spu_aa(u8 loc, u32 off, unsigned tw, unsigned th, u32 pitch,
                       float u0, float v0, float u1, float v1, int swap_rb, float x0, float y0, float x1, float y1, int d, int cc, int cf)
{
    unsigned W = ((unsigned)(x1 - x0 + 0.5f)) & ~3u, H = (unsigned)(y1 - y0 + 0.5f);
    int shown_out = 0;
    if (!spu_aa_available() || W < 16 || W > 1920 || H < 16 || H > scr_h || !sa_alloc()) return 0;
    if (sa.pending) {
        int r = spu_aa_wait(sa.stall ? 0 : 25000);
        if (r == 0) { sa.stall = 1; return 0; }          /* SPUs still busy: IN cannot be reused yet */
        sa.pending = 0; sa.stall = 0;
        if (r < 0) logf_("video: SPU smoothing missed the RSX's label\n");
        if (r > 0 && sa.w == W && sa.h == H) {
            bind_texture(cc ? color_unit : blit_unit, GCM_LOCATION_CELL, sa.off + sa.size, W, H, AA_PITCH, 0, 0);
            quad(x0, y0, x0 + W, y0 + H, 0.f, 0.f, 1.f, 1.f, 1.f / W, 1.f / H, (cc ? 4 : 0) | cf);
            shown_out = 1;
        }
    }
    if (!shown_out) {
        bind_texture(cc ? color_unit : blit_unit, loc, off, tw, th, pitch, 1, swap_rb);
        quad(x0, y0, x1, y1, u0, v0, u1, v1, 1.f / tw, 1.f / th, (cc ? (4 | d) : d) | cf);
    }
    /* this frame, scaled to the screen, into IN for the SPUs in canonical R,G,B */
    sa_surface(W, H);
    bind_texture(blit_unit, loc, off, tw, th, pitch, 1, swap_rb);
    quad_clip(-1.f, 1.f, 1.f, -1.f, u0, v0, u1, v1, 1.f / tw, 1.f / th, d);
    sa.seq = sa.seq % 65535 + 1;
    rsxSetWriteBackendLabel(rsx_ctx, AA_LABEL, sa_label_value(sa.seq));
    video_reset_state();
    if (spu_aa_start((uint64_t)(uintptr_t)sa.mem, (uint64_t)(uintptr_t)(sa.mem + sa.size),
                     (uint64_t)(uintptr_t)sa.label, sa_label_value(sa.seq), W, H, AA_PITCH)) {
        sa.pending = 1; sa.w = W; sa.h = H;
    }
    return 1;
}

/* ---- Salsa64-style frame interpolation (optical flow on SPU 0 + RSX warp) ---- */
#define FI_LABEL     204
#define FI_W         1280
#define FI_H         1024
#define FI_PITCH     (FI_W * 4)
#define FI_VEC_PITCH 256
#define FI_OFF_Y0    307200u   /* 320*240*4 */
#define FI_OFF_Y1    384000u   /* +76800 */
#define FI_OFF_L1_0  460800u   /* +76800 */
#define FI_OFF_L1_1  480000u   /* +19200 */
#define FI_OFF_L2_0  499200u   /* +19200 */
#define FI_OFF_L2_1  504064u   /* +4864 (128-aligned) */
#define FI_OFF_VEC   508928u   /* +4864 (128-aligned) */
#define FI_OFF_DEP   524288u   /* +512 KiB dummy Z24S8 in Cell block */

static struct {
    u32 buf_off[3], out_off;
    u8 *cell;
    u32 cell_off;
    volatile u32 *label;
    int ok, fresh, runs, count, cut, search_done, cap_idx, old_idx, py_idx, last_mode, has_mask;
    int dup_cnt, sub, active_k, slow_streak, out_shown;
    int win_vsync, win_fresh, hi_fps_secs, bypass_hi, bypass_fmv;
    unsigned cw, ch, seq, warps, cuts, timeouts;
    uint32_t sad_x256;
} fi = { .cap_idx = -1, .active_k = 2 };

void video_set_frame_fresh(int fresh, int runs) { fi.fresh = fresh; fi.runs = runs; fi.out_shown = 0; }
void video_interp_set_fmv(int fmv_on)
{
    int on = fmv_on ? 1 : 0;
    if (on != fi.bypass_fmv) {
        if (on) video_interp_reset();
        fi.bypass_fmv = on;
    }
}
int  video_interp_frame_shown(void) { return fi.out_shown; }
void video_interp_stats(unsigned *warps, unsigned *cuts, unsigned *timeouts)
{
    *warps = fi.warps; *cuts = fi.cuts; *timeouts = fi.timeouts;
    fi.warps = fi.cuts = fi.timeouts = 0;
}

void video_interp_reset(void)
{
    spu_interp_wait(12000, NULL);
    fi.count = 0; fi.cut = 0; fi.search_done = 0; fi.has_mask = 0; fi.out_shown = 0;
    fi.dup_cnt = 0; fi.sub = 0; fi.active_k = 2; fi.slow_streak = 0;
    fi.win_vsync = 0; fi.win_fresh = 0; fi.hi_fps_secs = 0; fi.bypass_hi = 0;
    fi.cap_idx = -1; fi.old_idx = 0; fi.py_idx = 0; fi.cw = fi.ch = 0;
}

static int fi_alloc(void)
{
    void *b0, *b1, *b2, *out;
    if (fi.ok) return fi.ok > 0;
    fi.ok = -1;
    if (!fi_prog_ok) return 0;
    b0  = rsxMemalign(4096, FI_PITCH * FI_H);
    b1  = rsxMemalign(4096, FI_PITCH * FI_H);
    b2  = rsxMemalign(4096, FI_PITCH * FI_H);
    out = rsxMemalign(4096, FI_PITCH * FI_H);
    fi.cell = (u8 *)memalign(1024 * 1024, 1024 * 1024);
    if (!b0 || !b1 || !b2 || !out || !fi.cell || gcmMapMainMemory(fi.cell, 1024 * 1024, &fi.cell_off) != 0) {
        logf_("video: no memory for frame interpolation buffers\n");
        return 0;
    }
    memset(fi.cell, 0, 1024 * 1024);
    rsxAddressToOffset(b0, &fi.buf_off[0]);
    rsxAddressToOffset(b1, &fi.buf_off[1]);
    rsxAddressToOffset(b2, &fi.buf_off[2]);
    rsxAddressToOffset(out, &fi.out_off);
    fi.label = (volatile u32 *)gcmGetLabelAddress(FI_LABEL);
    *fi.label = 0;
    fi.ok = 1;
    logf_("video: frame interpolation buffers ready (20 MiB RSX + 1 MiB Cell)\n");
    return 1;
}

static void fi_surface(u8 loc, u32 off, u32 pitch, u8 dloc, u32 doff, u32 dpitch, unsigned w, unsigned h)
{
    gcmSurface sf; int i;
    float scale[4] = { w * 0.5f, h * -0.5f, 0.5f, 0.0f }, offs[4] = { w * 0.5f, h * 0.5f, 0.5f, 0.0f };
    memset(&sf, 0, sizeof sf);
    sf.colorFormat = GCM_SURFACE_X8R8G8B8;
    sf.colorTarget = GCM_SURFACE_TARGET_0;
    sf.colorLocation[0] = loc; sf.colorOffset[0] = off; sf.colorPitch[0] = pitch;
    for (i = 1; i < 4; i++) { sf.colorLocation[i] = GCM_LOCATION_RSX; sf.colorOffset[i] = 0; sf.colorPitch[i] = 64; }
    sf.depthFormat = GCM_SURFACE_ZETA_Z24S8; sf.depthLocation = dloc;
    sf.depthOffset = doff; sf.depthPitch = dpitch;
    sf.type = GCM_SURFACE_TYPE_LINEAR; sf.antiAlias = GCM_SURFACE_CENTER_1;
    sf.width = w; sf.height = h;
    rsxSetSurface(rsx_ctx, &sf);
    rsxSetViewport(rsx_ctx, 0, 0, w, h, 0.0f, 1.0f, scale, offs);
    rsxSetScissor(rsx_ctx, 0, 0, w, h);
}

static void fi_bind_interp(unsigned cw, unsigned ch, float t)
{
    float u1 = (float)cw / FI_W, v1 = (float)ch / FI_H;
    fi_m0[0] = t;
    fi_m0[1] = fi.has_mask ? 1.0f : 0.0f;
    fi_m0[2] = u1 * (1.0f / (3.0f * INTERP_W));
    fi_m0[3] = v1 * (1.0f / (3.0f * INTERP_H));
    fi_m1[0] = (float)FI_W / (float)cw;
    fi_m1[1] = (float)FI_H / (float)ch;
    fi_m1[2] = ((float)cw - 0.5f) / FI_W;
    fi_m1[3] = ((float)ch - 0.5f) / FI_H;
    bind_texture(fi_prev_unit, GCM_LOCATION_RSX,  fi.buf_off[fi.old_idx], FI_W, FI_H, FI_PITCH, 1, 0);
    bind_texture(fi_cur_unit,  GCM_LOCATION_RSX,  fi.buf_off[fi.cap_idx], FI_W, FI_H, FI_PITCH, 1, 0);
    bind_texture(fi_vec_unit,  GCM_LOCATION_CELL, fi.cell_off + FI_OFF_VEC, INTERP_BW, INTERP_BH, FI_VEC_PITCH, 1, 0);
}

static void fi_redirect(u8 *loc, u32 *off, unsigned *tw, unsigned *th, u32 *pitch,
                        float *u0, float *v0, float *u1, float *v1, int *swap_rb,
                        float *raw_vspan, float *post_nw, float *post_nh,
                        u32 buf_off, unsigned cw, unsigned ch)
{
    float orig_uspan = *u1 - *u0, orig_vspan = *v1 - *v0;
    float nu1 = (float)cw / FI_W, nv1 = (float)ch / FI_H;
    *post_nw *= (nu1 > 0.f ? orig_uspan / nu1 : 1.f);
    *post_nh *= (nv1 > 0.f ? orig_vspan / nv1 : 1.f);
    *raw_vspan *= (orig_vspan > 0.f ? nv1 / orig_vspan : 1.f);
    *loc = GCM_LOCATION_RSX; *off = buf_off;
    *tw = FI_W; *th = FI_H; *pitch = FI_PITCH;
    *u0 = 0.f; *v0 = 0.f; *u1 = nu1; *v1 = nv1;
    *swap_rb = 0;
}

/* Returns: 0 bypassed/hold raw, 1 already drew warped frame to backbuffer, 2 redirected to fi buffer. */
static int fi_process(u8 *loc, u32 *off, unsigned *tw, unsigned *th, u32 *pitch,
                      float *u0, float *v0, float *u1, float *v1, int *swap_rb,
                      float x0, float y0, float x1, float y1, int downstream,
                      float *raw_vspan, float *post_nw, float *post_nh)
{
    unsigned sw, sh, cw, ch;
    int need_warp = 0, show_old = 0;
    float t = 1.0f;

    if (cfg.frame_interp != fi.last_mode) {
        fi.last_mode = cfg.frame_interp;
        video_interp_reset();
    }
    if (!cfg.frame_interp || fi.bypass_fmv || quick) return 0;

    sw = (unsigned)((*u1 - *u0) * *tw + 0.5f);
    sh = (unsigned)((*v1 - *v0) * *th + 0.5f);
    if (sw < 16 || sh < 16) return 0;
    cw = sw > FI_W ? FI_W : sw;
    ch = sh > FI_H ? FI_H : sh;
    /* Never capture/store more pixels than the TV rectangle shows (e.g. 4x on 480p/720p) */
    if (x1 > x0 && y1 > y0) {
        unsigned dw = (unsigned)(x1 - x0 + 0.5f), dh = (unsigned)(y1 - y0 + 0.5f);
        if (dw >= 16 && dh >= 16) {
            if (cw > dw) cw = dw;
            if (ch > dh) ch = dh;
        }
    }

    /* Detect stable 50-60fps games over 1s (60 VSync) windows; keep interpolation on below 48fps */
    if (fi.fresh && fi.runs <= 1) fi.win_fresh++;
    if (++fi.win_vsync >= 60) {
        if (fi.win_fresh >= 48) {
            if (++fi.hi_fps_secs >= 2) fi.bypass_hi = 1;
        } else {
            fi.hi_fps_secs = 0;
            fi.bypass_hi = 0;
        }
        fi.win_vsync = 0;
        fi.win_fresh = 0;
    }

    if (fi.fresh) {
        int period = fi.dup_cnt + 1;
        fi.dup_cnt = 0;
        if (period >= 2) {
            int k = period > 4 ? 4 : period;
            if (k == 2) {
                fi.slow_streak = 0;
                fi.active_k = 2;
            } else if (fi.active_k == 2 && k == 3 && ++fi.slow_streak < 2) {
                /* keep 30fps cadence on a single 1-frame dip */
            } else {
                fi.active_k = k;
            }
        }
        fi.sub = 0;

        if (fi.bypass_hi) {
            fi.count = 0; fi.cap_idx = -1;
            return 0;
        }
        fi.out_shown = 1;
        if (!fi_alloc() || !spu_interp_available()) return 0;

        /* Previous SPU search finished 16-33ms ago: sync cleanly before overwriting its pyramid */
        spu_interp_wait(12000, NULL);
        if (fi.cap_idx < 0) {
            fi.old_idx = 0; fi.cap_idx = 0; fi.py_idx = 0;
        } else {
            fi.old_idx = fi.cap_idx;
            fi.cap_idx = (fi.cap_idx + 1) % 3;
            fi.py_idx ^= 1;
        }

        int mask_now = (*loc == GCM_LOCATION_RSX && cfg_rsx_on() && fi_dep_off && fi_dep_chan && fp_blitui_ok) ? 1 : 0;
        int do_search = fi.count >= 1 && cw == fi.cw && ch == fi.ch && mask_now == fi.has_mask;
        fi.has_mask = mask_now;
        fi.cw = cw; fi.ch = ch;
        fi.seq = fi.seq % 65535 + 1;

        /* 1. Capture cropped picture into fi.buf[cap_idx] (canonical R,G,B + optional Stencil bit 1 UI mask in A) */
        fi_surface(GCM_LOCATION_RSX, fi.buf_off[fi.cap_idx], FI_PITCH,
                   GCM_LOCATION_RSX, fi.out_off, FI_PITCH, cw, ch);
        if (mask_now) {
            fi_m0[0] = (float)fi_dep_chan;
            bind_texture(blitui_tex_unit, *loc, *off, *tw, *th, *pitch, (cw < sw || ch < sh) ? 1 : 0, *swap_rb);
            bind_texture(blitui_dep_unit, GCM_LOCATION_RSX, fi_dep_off, *tw, *th, *pitch, 0, 0);
            quad_clip(-1.f, 1.f, 1.f, -1.f, *u0, *v0, *u1, *v1, 1.f / *tw, 1.f / *th, 64);
        } else {
            bind_texture(blit_unit, *loc, *off, *tw, *th, *pitch, (cw < sw || ch < sh) ? 1 : 0, *swap_rb);
            quad_clip(-1.f, 1.f, 1.f, -1.f, *u0, *v0, *u1, *v1, 1.f / *tw, 1.f / *th, 0);
        }

        /* 2. Downsample 320x240 directly to Cell memory and flush asynchronously for SPU */
        fi_surface(GCM_LOCATION_CELL, fi.cell_off, INTERP_W * 4,
                   GCM_LOCATION_CELL, fi.cell_off + FI_OFF_DEP, INTERP_W * 4, INTERP_W, INTERP_H);
        bind_texture(blit_unit, GCM_LOCATION_RSX, fi.buf_off[fi.cap_idx], FI_W, FI_H, FI_PITCH, 1, 0);
        quad_clip(-1.f, 1.f, 1.f, -1.f, 0.f, 0.f, (float)cw / FI_W, (float)ch / FI_H, 1.f / FI_W, 1.f / FI_H, 0);

        rsxSetWriteBackendLabel(rsx_ctx, FI_LABEL, sa_label_value(fi.seq));
        rsxFlushBuffer(rsx_ctx);
        video_reset_state();

        {
            interp_job job;
            int p = fi.py_idx ^ 1;
            job.xrgb_ea    = (uint64_t)(uintptr_t)fi.cell;
            job.cur_y_ea   = (uint64_t)(uintptr_t)(fi.cell + (fi.py_idx ? FI_OFF_Y1 : FI_OFF_Y0));
            job.cur_l1_ea  = (uint64_t)(uintptr_t)(fi.cell + (fi.py_idx ? FI_OFF_L1_1 : FI_OFF_L1_0));
            job.cur_l2_ea  = (uint64_t)(uintptr_t)(fi.cell + (fi.py_idx ? FI_OFF_L2_1 : FI_OFF_L2_0));
            job.prev_y_ea  = (uint64_t)(uintptr_t)(fi.cell + (p ? FI_OFF_Y1 : FI_OFF_Y0));
            job.prev_l1_ea = (uint64_t)(uintptr_t)(fi.cell + (p ? FI_OFF_L1_1 : FI_OFF_L1_0));
            job.prev_l2_ea = (uint64_t)(uintptr_t)(fi.cell + (p ? FI_OFF_L2_1 : FI_OFF_L2_0));
            job.vec_ea     = (uint64_t)(uintptr_t)(fi.cell + FI_OFF_VEC);
            job.label_ea   = (uint64_t)(uintptr_t)fi.label;
            job.label_value = sa_label_value(fi.seq);
            job.do_search  = (uint32_t)(do_search ? 1 : 0);
            fi.count++;
            fi.search_done = 0;
            fi.cut = !do_search;
            if (!spu_interp_start(&job)) fi.cut = 1;
        }

        /* Always display previously captured frame (old_idx) on sub==0 in Smooth mode so time stays strictly monotonic */
        if (cfg.frame_interp == 1 && fi.active_k >= 2 && do_search) show_old = 1;
    } else {
        if (fi.dup_cnt >= 1) { fi.hi_fps_secs = 0; fi.bypass_hi = 0; }
        if (fi.active_k < 2) fi.active_k = 2;
        fi.dup_cnt++;
        fi.sub++;
    }

    if (show_old) {
        fi_redirect(loc, off, tw, th, pitch, u0, v0, u1, v1, swap_rb,
                    raw_vspan, post_nw, post_nh, fi.buf_off[fi.old_idx], cw, ch);
        return 2;
    }

    if (fi.active_k >= 2 && fi.count >= 2 && !fi.cut && cw == fi.cw && ch == fi.ch && fi_prog_ok && spu_interp_available()) {
        if (cfg.frame_interp == 1) {
            if (fi.sub >= 1 && fi.sub < fi.active_k) {
                t = (float)fi.sub / (float)fi.active_k;
                need_warp = 1;
            } else if (fi.sub == fi.active_k && fi.active_k <= 4) {
                /* Continuous bridge if a frame unexpectedly dips by 1 extra VSync */
                t = (fi.active_k == 2) ? 0.84f : (fi.active_k == 3 ? 0.88f : 0.90f);
                need_warp = 1;
            }
        } else if (cfg.frame_interp == 2) {
            if (fi.sub >= 1) {
                float alpha = (float)fi.sub / (float)fi.active_k;
                if (alpha > 0.75f) alpha = 0.75f;
                t = 1.0f + alpha;
                need_warp = 1;
            }
        }
    }

    if (!need_warp) return 0;

    if (!fi.search_done) {
        int r = spu_interp_wait(18000, &fi.sad_x256);
        if (r > 0) {
            /* Keep interpolation continuously active; per-pixel shader handles cuts/occlusions smoothly */
            fi.search_done = 1;
            fi.cut = 0;
        } else {
            fi.cut = 1;
            fi.timeouts++;
        }
    }
    if (fi.cut) return 0;

    fi.out_shown = 1;
    fi.warps++;
    fi_bind_interp(cw, ch, t);
    /* interp.fcg compiles to 60 fp40 instr / 5 R-regs vs 1 instr / 0 R-reg for blit.fcg:
     * direct-to-screen only pays off once capture reaches >=75% of screen area (e.g. 4x on 1080p,
     * 3x+ on 720p). Below 75% (including 3.5x on 1080p & 2.5x on 720p), warp in fi.out + blit. */
    if (!downstream && (float)cw * ch * 4.0f >= (x1 - x0) * (y1 - y0) * 3.0f) {
        quad(x0, y0, x1, y1, 0.f, 0.f, (float)cw / FI_W, (float)ch / FI_H, 1.f / FI_W, 1.f / FI_H, 32);
        return 1;
    }

    /* Render warped frame into fi.out so CRT / Scanlines / FXAA / CC run cleanly on top */
    fi_surface(GCM_LOCATION_RSX, fi.out_off, FI_PITCH,
               GCM_LOCATION_RSX, fi.buf_off[(fi.cap_idx + 1) % 3], FI_PITCH, cw, ch);
    quad_clip(-1.f, 1.f, 1.f, -1.f, 0.f, 0.f, (float)cw / FI_W, (float)ch / FI_H, 1.f / FI_W, 1.f / FI_H, 32);
    video_reset_state();
    fi_redirect(loc, off, tw, th, pitch, u0, v0, u1, v1, swap_rb,
                raw_vspan, post_nw, post_nh, fi.out_off, cw, ch);
    return 2;
}

/* the part of the TV signal everything is drawn in: the screen adjustment
   (Settings > Screen size) for TVs that cut off or don't fill the edges */
static void screen_area(float *ax, float *ay, float *aw, float *ah)
{
    *aw = scr_w * cfg.screen_w / 100.f; *ah = scr_h * cfg.screen_h / 100.f;
    *ax = (scr_w - *aw) * 0.5f; *ay = (scr_h - *ah) * 0.5f;
}

/* screen rectangle for the game picture and the fraction of its height shown
   (below 1 for the zoom modes: the top and bottom are cropped evenly). Can reach
   past the screen edges when the screen size is above 100%. */
static void game_rect(float *x0, float *y0, float *x1, float *y1, float *shown)
{
    float shape, w, h, ax, ay, aw, ah;   /* shape: width/height of the picture on the TV */
    screen_area(&ax, &ay, &aw, &ah);
    h = ah;
    *shown = 1.f;
    switch (cfg.aspect) {
    case ASPECT_14_9: shape = 14.f / 9.f; break;
    case ASPECT_ZOOM_14_9: shape = 14.f / 9.f; *shown = (4.f / 3.f) / shape; break;
    case ASPECT_ZOOM: shape = scr_aspect; *shown = (4.f / 3.f) / shape; break;
    case ASPECT_FULL: shape = scr_aspect; break;
    default: shape = 4.f / 3.f; break;
    }
    /* widescreen: the 3D was drawn for 16:9 (gte_widescreen), shown that wide
       whatever the aspect setting (on a 4:3 TV, as wide as it goes) */
    if (cfg.widescreen) { shape = 16.f / 9.f; *shown = 1.f; }
    if (shape > scr_aspect) { shape = scr_aspect; }
    if (*shown > 1.f) *shown = 1.f;
    w = aw * shape / scr_aspect;       /* works for non-square pixels (480p/576p) too */
    *x0 = ax + (aw - w) * 0.5f; *y0 = ay + (ah - h) * 0.5f;
    *x1 = *x0 + w; *y1 = *y0 + h;
}

/* the game picture last shown, scaled down to w x h (ARGB, each pixel the mean of
   4 samples) for a save state's picture; taken when the in-game menu opens, before
   the menu is drawn over it. 0: nothing shown yet */
int video_snapshot(uint32_t *out, int w, int h)
{
    float x0, y0, x1, y1, sh;
    const u32 *src;
    int x, y, b;
    if (pend >= 0) wait_flip(0);          /* the last frame on screen, the RSX done with it */
    b = disp;
    if (b < 0 || b >= nbuf || !fb[b].ptr) return 0;
    src = fb[b].ptr;
    game_rect(&x0, &y0, &x1, &y1, &sh);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > scr_w) x1 = scr_w;
    if (y1 > scr_h) y1 = scr_h;
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++) {
            unsigned r = 0, g = 0, bl = 0, k;
            for (k = 0; k < 4; k++) {
                int sx = (int)(x0 + (x + 0.25f + 0.5f * (k & 1)) * (x1 - x0) / w);
                int sy = (int)(y0 + (y + 0.25f + 0.5f * (k >> 1)) * (y1 - y0) / h);
                u32 v;
                if (sx >= (int)scr_w) sx = scr_w - 1;
                if (sy >= (int)scr_h) sy = scr_h - 1;
                v = src[sy * scr_w + sx];
                r += v >> 16 & 255; g += v >> 8 & 255; bl += v & 255;
            }
            out[y * w + x] = 0xff000000u | (r / 4) << 16 | (g / 4) << 8 | bl / 4;
        }
    return 1;
}

/* cuts the rectangle (and its texture coordinates) to the screen */
static void clip_to_screen(float *x0, float *y0, float *x1, float *y1, float *u0, float *v0, float *u1, float *v1)
{
    float w = *x1 - *x0, h = *y1 - *y0, du = *u1 - *u0, dv = *v1 - *v0;
    if (w <= 0.f || h <= 0.f) return;
    if (*x0 < 0.f) { *u0 -= du * *x0 / w; *x0 = 0.f; }
    if (*x1 > scr_w) { *u1 -= du * (*x1 - scr_w) / w; *x1 = (float)scr_w; }
    if (*y0 < 0.f) { *v0 -= dv * *y0 / h; *y0 = 0.f; }
    if (*y1 > scr_h) { *v1 -= dv * (*y1 - scr_h) / h; *y1 = (float)scr_h; }
}

/* the borders around the game picture only need clearing for two frames (both
   display buffers) after something else was drawn there or the picture moved */
static int border_dirty = 3, drew_game, drew_other;   /* frames whose borders still need clearing: one per display buffer */
static float last_rect[4];

/* cmat for the Colour setting (columns); 0 for Normal (no matrix needed).
   Colour-blind modes: daltonisation, the colours the viewer cannot tell apart
   shifted into ones they can: M = I + E (I - S), S the simulation of the deficiency
   (Vienot, Brettel and Mollon 1999, as commonly used), E moving the lost difference
   into the channels the viewer sees */
static int colour_matrix(void)
{
    static int last = -1;
    int m = cfg.colour, i, j, k;
    if (m == last) return m != COLOUR_NORMAL;
    last = m;
    {
        float r[3][3] = { { 1.f, 0.f, 0.f }, { 0.f, 1.f, 0.f }, { 0.f, 0.f, 1.f } };   /* rows */
        static const float grey[3] = { 0.299f, 0.587f, 0.114f };
        if (m == COLOUR_VIVID || m == COLOUR_GREY) {   /* saturation 1.35 / 0 around the luma */
            float s = m == COLOUR_VIVID ? 1.35f : 0.f;
            for (i = 0; i < 3; i++) for (j = 0; j < 3; j++) r[i][j] = grey[j] * (1.f - s) + (i == j ? s : 0.f);
        } else if (m == COLOUR_SEPIA) {
            static const float sep[3][3] = { { 0.393f, 0.769f, 0.189f }, { 0.349f, 0.686f, 0.168f }, { 0.272f, 0.534f, 0.131f } };
            memcpy(r, sep, sizeof r);
        } else if (m >= COLOUR_PROTAN && m <= COLOUR_TRITAN) {
            static const float sim[3][3][3] = {
                { { 0.11238f, 0.88762f, 0.f }, { 0.11238f, 0.88762f, 0.f }, { 0.00401f, -0.00401f, 1.f } },   /* protanopia */
                { { 0.29275f, 0.70725f, 0.f }, { 0.29275f, 0.70725f, 0.f }, { -0.02234f, 0.02234f, 1.f } },   /* deuteranopia */
                { { 1.f, 0.14461f, -0.14461f }, { 0.f, 0.85924f, 0.14076f }, { 0.f, 0.85924f, 0.14076f } } }; /* tritanopia */
            static const float shift[2][3][3] = {
                { { 0.f, 0.f, 0.f }, { 0.7f, 1.f, 0.f }, { 0.7f, 0.f, 1.f } },     /* red-green: lost red into green, blue */
                { { 1.f, 0.f, 0.7f }, { 0.f, 1.f, 0.7f }, { 0.f, 0.f, 0.f } } };   /* blue-yellow: lost blue into red, green */
            const float (*S)[3] = sim[m - COLOUR_PROTAN], (*E)[3] = shift[m == COLOUR_TRITAN];
            for (i = 0; i < 3; i++) for (j = 0; j < 3; j++) {
                float a = 0.f;
                for (k = 0; k < 3; k++) a += E[i][k] * ((k == j ? 1.f : 0.f) - S[k][j]);
                r[i][j] = (i == j ? 1.f : 0.f) + a;
            }
        }
        for (j = 0; j < 3; j++) { for (i = 0; i < 3; i++) cmat[j][i] = r[i][j]; cmat[j][3] = 0.f; }
    }
    return m != COLOUR_NORMAL;
}

static void draw_game_texture(u8 loc, u32 off, unsigned tw, unsigned th, u32 pitch,
                              float u0, float v0, float u1, float v1, int swap_rb, int dither)
{
    float x0, y0, x1, y1;
    float raw_vspan = v1 - v0;
    int fxaa = cfg.filter == FILTER_FXAA && !quick, linear = cfg.filter != FILTER_SHARP, d = dither ? 2 : 0;
    /* Colour correction runs on the final pass, while any slider is non-zero:
       a picture filter that needs its own program (post.fcg, sharp bilinear)
       runs into the FX buffer first, then the correction draws the buffer to
       the screen, so filter and correction work together. The FXAA-into-buffer
       and SPU-IN passes stay plain, so the correction is never applied twice.
       It also applies on quick redraws, so the picture behind a menu matches
       the picture in the game. */
    int cc = color_active();
    int cf = colour_matrix() ? 16 : 0;     /* the Colour setting (not Normal), with any filter */
    color_apply();
    {
        float shown, c;
        game_rect(&x0, &y0, &x1, &y1, &shown);
        c = (v1 - v0) * (1.f - shown) * 0.5f;
        v0 += c; v1 -= c;
        clip_to_screen(&x0, &y0, &x1, &y1, &u0, &v0, &u1, &v1);
    }
    if (x0 != last_rect[0] || y0 != last_rect[1] || x1 != last_rect[2] || y1 != last_rect[3]) {
        last_rect[0] = x0; last_rect[1] = y0; last_rect[2] = x1; last_rect[3] = y1;
        border_dirty = nbuf;
    }
    drew_game = 1;
    if (border_dirty) video_clear(0xff000000);
    else video_reset_state();
    {
        float save_nw = dith_nw, save_nh = dith_nh;
        float post_nw = loc == GCM_LOCATION_RSX ? dith_nw : (float)tw;
        float post_nh = loc == GCM_LOCATION_RSX ? dith_nh : (float)th;
        if (loc == GCM_LOCATION_CELL && cfg_spu_hr() == 2) {
            float pic_h = raw_vspan * post_nh;
            if (pic_h > 288.f && pic_h <= 420.f) { post_nw *= (2.f / 3.f); post_nh *= (2.f / 3.f); }
        }
        if (cfg.frame_interp && !quick) {
            int post_want = (cfg.filter >= FILTER_CRT && cfg.filter <= FILTER_CRT_FLAT_LITE);
            int downstream = post_want || fxaa || cfg.filter == FILTER_FXAA_SPU ||
                             cfg.filter == FILTER_SHARP_BILINEAR || cc || cf || d;
            int fr = fi_process(&loc, &off, &tw, &th, &pitch, &u0, &v0, &u1, &v1, &swap_rb,
                                x0, y0, x1, y1, downstream, &raw_vspan, &post_nw, &post_nh);
            if (fr == 1) goto out;
            if (fr == 2) { dith_nw = post_nw; dith_nh = post_nh; }
        }
    if (cfg.filter == FILTER_FXAA_SPU && !quick) {
        if (draw_spu_aa(loc, off, tw, th, pitch, u0, v0, u1, v1, swap_rb, x0, y0, x1, y1, d, cc, cf)) goto out;
        fxaa = !spu_aa_available();    /* SPUs unavailable: FXAA on the RSX; busy: plain this frame */
    }
    if (fxaa) {
        /* source pixels covered by the picture */
        unsigned sw = (unsigned)((u1 - u0) * tw + 0.5f), sh = (unsigned)((v1 - v0) * th + 0.5f);
        if ((float)sw * sh > 0.6f * (x1 - x0) * (y1 - y0) && (cc || !cf)) {
            /* the source has nearly as many pixels as the screen picture or more
               (3x/4x, 14:9 at 2x): FXAA straight onto the screen, on the bilinearly
               scaled picture, in one pass with offsets of one screen pixel. (FXAA at
               source resolution into a buffer costs that buffer's pixels plus a second
               full-screen pass: only worth it for a much smaller source.) With a Colour
               setting (and no colour correction) the buffer instead: its copy to the
               screen applies the matrix */
            bind_texture(cc ? color_unit : fxaa_unit, loc, off, tw, th, pitch, 1, swap_rb);
            quad(x0, y0, x1, y1, u0, v0, u1, v1, (u1 - u0) / (x1 - x0), (v1 - v0) / (y1 - y0), cc ? (4 | d | cf) : (1 | d));
            goto out;
        }
        if (sw && sh && sw <= FX_W && sh <= FX_H && fx_alloc()) {
            fx_surface(sw, sh);
            bind_texture(fxaa_unit, loc, off, tw, th, pitch, 1, swap_rb);
            quad_clip(-1.f, 1.f, 1.f, -1.f, u0, v0, u1, v1, 1.f / tw, 1.f / th, 1 | d);
            video_reset_state();
            bind_texture(cc ? color_unit : blit_unit, GCM_LOCATION_RSX, fx_off, FX_W, FX_H, FX_W * 4, 1, 0);
            quad(x0, y0, x1, y1, 0.f, 0.f, (float)sw / FX_W, (float)sh / FX_H, 1.f / FX_W, 1.f / FX_H, (cc ? 4 : 0) | cf);
            goto out;
        }
    }
    bind_texture(cc ? color_unit : (fxaa ? fxaa_unit : blit_unit), loc, off, tw, th, pitch, linear, swap_rb);
    {   /* the picture filters of post.fcg (no dithering: they replace it or smooth it
           away). With colour correction on, the filter runs into the FX buffer
           first (the two passes the FXAA path uses), then the colour program
           draws the buffer to the screen: filter and correction together, the
           Colour matrix applied once, in the filter pass. Without a buffer the
           correction alone runs, as before */
        int post = cfg.filter == FILTER_CRT ? POST_CRT : cfg.filter == FILTER_CRT_FLAT ? POST_CRT_FLAT :
                   cfg.filter == FILTER_SCANLINES ? POST_SCANLINES : cfg.filter == FILTER_LCD ? POST_LCD :
                   cfg.filter == FILTER_DEDITHER ? POST_DEDITHER : cfg.filter == FILTER_SHARPEN ? POST_SHARPEN :
                   cfg.filter == FILTER_CRT_CURVE_LITE ? POST_CRT_CURVE_LITE :
                   cfg.filter == FILTER_CRT_FLAT_LITE ? POST_CRT_FLAT_LITE : 0;
        if (post && !quick) {
            /* PS1 pixels per texture unit: the RSX renderer's picture (video_set_dither),
               or the software renderer's frame itself; sharpen works on texels.
               For CRT / CRT-Curve Lite / Scanlines, keep scanline density consistent across SPU 1.5x/2x
               and 480i/512i interlaced inputs (bilinear taps blend 2-line pairs). */
            float nw = post_nw, nh = post_nh;
            if (post != POST_SHARPEN) {
                float pic_h = raw_vspan * nh;
                if (post <= POST_SCANLINES || post >= POST_CRT_CURVE_LITE) {
                    while (pic_h > 288.f) { nh *= 0.5f; pic_h *= 0.5f; }
                }
            } else { nw = (float)tw; nh = (float)th; }
            if (cc) {
                unsigned sw = (unsigned)(x1 - x0 + 0.5f), sh = (unsigned)(y1 - y0 + 0.5f);
                if (sw && sh && sw <= FX_W && sh <= FX_H && fx_alloc()) {
                    /* the buffer is the screen picture's size, so the filter's
                       screen-pixel work (scanlines, grille, grid) is identical */
                    fx_surface(sw, sh);
                    bind_texture(blit_unit, loc, off, tw, th, pitch, linear, swap_rb);
                    quad_clip(-1.f, 1.f, 1.f, -1.f, u0, v0, u1, v1, 1.f / nw, 1.f / nh, post << 8);
                    video_reset_state();
                    bind_texture(color_unit, GCM_LOCATION_RSX, fx_off, FX_W, FX_H, FX_W * 4, 1, 0);
                    quad(x0, y0, x1, y1, 0.f, 0.f, (float)sw / FX_W, (float)sh / FX_H, 1.f / FX_W, 1.f / FX_H, 4);
                    goto out;
                }
            } else {
                quad(x0, y0, x1, y1, u0, v0, u1, v1, 1.f / nw, 1.f / nh, post << 8);
                goto out;
            }
        }
    }
    if (cc && cfg.filter == FILTER_SHARP_BILINEAR && !quick) {
        /* sharp bilinear into the FX buffer first, then the colour program
           draws the buffer to the screen: filter and correction together,
           the Colour matrix applied once, in the filter pass. Without a
           buffer the correction alone runs, as before */
        unsigned sw = (unsigned)(x1 - x0 + 0.5f), sh = (unsigned)(y1 - y0 + 0.5f);
        if (sw && sh && sw <= FX_W && sh <= FX_H && fx_alloc()) {
            fx_surface(sw, sh);
            bind_texture(blit_unit, loc, off, tw, th, pitch, linear, swap_rb);
            quad_clip(-1.f, 1.f, 1.f, -1.f, u0, v0, u1, v1, 1.f / tw, 1.f / th, 8 | d | cf);
            video_reset_state();
            bind_texture(color_unit, GCM_LOCATION_RSX, fx_off, FX_W, FX_H, FX_W * 4, 1, 0);
            quad(x0, y0, x1, y1, 0.f, 0.f, (float)sw / FX_W, (float)sh / FX_H, 1.f / FX_W, 1.f / FX_H, 4);
            goto out;
        }
    }
    /* (FXAA without its buffer has no Colour variant: then the colours stay) */
    quad(x0, y0, x1, y1, u0, v0, u1, v1, 1.f / tw, 1.f / th,
         cc ? (4 | d | cf) : (fxaa | d | (cfg.filter == FILTER_SHARP_BILINEAR ? 8 : 0) | (fxaa ? 0 : cf)));
out:
    dith_nw = save_nw;
    dith_nh = save_nh;
    }
}

void video_set_rsx_ui_dep(uint32_t dep_off, int chan)
{
    fi_dep_off = dep_off;
    fi_dep_chan = chan;
}

void video_draw_frame(const void *pix, unsigned w, unsigned h, size_t pitch)
{
    u32 off;
    fi_dep_off = 0; fi_dep_chan = 0;
    if (!pix || !w || !h) return;
    if ((const u8 *)pix < frames || (const u8 *)pix >= frames + 2 * FRAME_SIZE) {
        /* the core used its own buffer: copy into the one the RSX is not reading */
        u8 *dst = frames + (shown ^ 1) * FRAME_SIZE;
        unsigned y;
        if (w > frame_w) w = frame_w;
        if (h > frame_h) h = frame_h;
        for (y = 0; y < h; y++) memcpy(dst + y * FRAME_PITCH, (const u8 *)pix + y * pitch, w * 4);
        pix = dst; pitch = FRAME_PITCH;
    }
    shown = (const u8 *)pix >= frames + FRAME_SIZE;
    video_flush_cpu_writes(pix, pitch * h);
    off = frames_off + (u32)((const u8 *)pix - frames);
    draw_game_texture(GCM_LOCATION_CELL, off, w, h, pitch, 0.f, 0.f, 1.f, 1.f, 0, 0);   /* the core dithers its own frames */
}


void video_draw_rsx_texture(uint32_t offset, unsigned tex_w, unsigned tex_h, size_t pitch,
                            float u0, float v0, float u1, float v1)
{
    draw_game_texture(GCM_LOCATION_RSX, offset, tex_w, tex_h, pitch, u0, v0, u1, v1, 1, dith_on);
}

unsigned video_vp_epoch;
/* The overlay (menus, FPS, notices) is one picture in main memory that the RSX
   reads for each frame: before the CPU changes it, the RSX must have finished
   drawing the frames queued with the old picture (with three buffers nothing else
   waits for that: the menu blinked, frames caught it half redrawn). Only when it
   is about to change, so frames that leave it alone never wait; waits for the
   RSX's drawing, not the refresh. */
static int ovl_synced;
static unsigned ovl_gen;                  /* counts clears: drawers that keep text there redraw after one */
unsigned video_overlay_generation(void) { return ovl_gen; }
static void overlay_sync(void)
{
    if (ovl_synced) return;
    ovl_synced = 1;
    if (frame_label && (s32)(*frame_label - frame_seq) < 0) {
        u64 g0 = sysGetSystemTime();
        int k = 0;
        WHERE("waiting for the RSX to finish the previous frame (overlay)");
        vs.gpu_late++;
        while ((s32)(*frame_label - frame_seq) < 0 && ++k < 20000) usleep(50);
        vs.gpu_wait_us += sysGetSystemTime() - g0;
    }
}
uint32_t *video_overlay(void) { overlay_sync(); return ovl; }
void video_overlay_clear(void) { overlay_sync(); ovl_gen++; memset(ovl, 0, OVL_W * OVL_H * 4); ovl_full_flush = 1; }
void video_overlay_clear_rows(int y0, int y1) { overlay_sync(); ovl_gen++; memset(ovl + y0 * OVL_W, 0, (y1 - y0) * OVL_W * 4); }

static void draw_overlay(int y0, int y1)
{
    video_reset_state();
    if (ovl_full_flush) { y0 = 0; y1 = OVL_H; ovl_full_flush = 0; }
    if (y0 == 0 && y1 == OVL_H) drew_other = 1;     /* a menu over the borders */
    video_flush_cpu_writes(ovl + y0 * OVL_W, (y1 - y0) * OVL_W * 4);
    rsxSetBlendFunc(rsx_ctx, GCM_SRC_ALPHA, GCM_ONE_MINUS_SRC_ALPHA, GCM_ZERO, GCM_ONE);
    rsxSetBlendEquation(rsx_ctx, GCM_FUNC_ADD, GCM_FUNC_ADD);
    rsxSetBlendEnable(rsx_ctx, GCM_TRUE);
    bind_texture(blit_unit, GCM_LOCATION_CELL, ovl_off, OVL_W, OVL_H, OVL_W * 4, 1, 0);
    /* only the rows that changed (the FPS counter): blending the whole 1080p screen
       every frame costs the RSX several milliseconds */
    {
        float ax, ay, aw, ah;
        screen_area(&ax, &ay, &aw, &ah);
        quad(ax, ay + (float)y0 * ah / OVL_H, ax + aw, ay + (float)y1 * ah / OVL_H,
             0, (float)y0 / OVL_H, 1, (float)y1 / OVL_H, 1.f / OVL_W, 1.f / OVL_H, 0);
    }
    rsxSetBlendEnable(rsx_ctx, GCM_FALSE);
}

/* called after this frame's picture was drawn (a notice or menu over the borders
   went away): the borders of every display buffer need clearing from the next frame
   on: nbuf + 1, as the present right after counts one. (One too few left the old
   text in a buffer, and it blinked every time that buffer was shown.) */
void video_borders_dirty(void) { border_dirty = nbuf + 1; }

/* width of the black border left of the game picture, in overlay pixels */
int video_overlay_border(void)
{
    float x0, y0, x1, y1, shown, ax, ay, aw, ah;
    game_rect(&x0, &y0, &x1, &y1, &shown);
    screen_area(&ax, &ay, &aw, &ah);
    return x0 > ax ? (int)((x0 - ax) * OVL_W / aw) : 0;
}

void video_draw_overlay(void) { ovl_full_flush = 1; draw_overlay(0, OVL_H); }
void video_draw_overlay_rows(int y0, int y1) { draw_overlay(y0, y1); }

void video_present(void)
{
    WHERE("present");
    watchdog_frame();
    /* a frame without the game picture (menus): the borders need clearing again */
    if (!drew_game || drew_other) border_dirty = nbuf;
    else if (border_dirty) border_dirty--;
    drew_game = drew_other = 0;
    if (!frame_label) { frame_label = (volatile u32 *)gcmGetLabelAddress(FRAME_LABEL); *frame_label = 0; frame_seq = 0; }
    if (cur < 0) pick_buffer();          /* (presented without video_begin) */
    /* lv2 tracks one pending flip: the previous one must have happened first. With
       three buffers this wait overlaps the drawing above, instead of preceding it.
       (Before this frame's label: the wait's check is whether the RSX finished the
       previous frame.) */
    if (pend >= 0) wait_flip(0);
    rsxSetWriteBackendLabel(rsx_ctx, FRAME_LABEL, ++frame_seq);
    ovl_synced = 0;                       /* this frame reads the overlay as it is now */
    if (gcmSetFlip(rsx_ctx, cur) == 0) {
        rsxFlushBuffer(rsx_ctx);
        pend = cur;
        cur = -1;
        quad_n = 0;
        vs.frames++;
    } else {
        /* not queued: keep drawing into the same (hidden) buffer next time */
        rsxFlushBuffer(rsx_ctx);
        logf_("video: flip failed\n");
    }
}
