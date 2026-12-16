/* PS3 front-end for the PCSX-ReARMed libretro core: shared declarations. */
#ifndef PS1PS3_COMMON_H
#define PS1PS3_COMMON_H

#include <stdint.h>
#include <stddef.h>
#include <ppu-types.h>

#define APP_ID    "PCSR00003"
/* the PS1 BIOS of the PS3's own PS1 emulator (512 KiB or 4 MiB; the core reads the first 512 KiB) */
#define PS3_BIOS "/dev_flash/ps1emu/ps1_rom.bin"
#define APP_TITLE "Another PCSX-ReARMed for PS3 (Research)"
#define APP_VERSION "0.1 (build 72)"   /* logs only; not shown in the game list (version lives on the release page) */
#ifndef APP_DIR   /* overridable for the host UI tests */
#define APP_DIR   "/dev_hdd0/game/" APP_ID "/USRDIR"
#endif

/* ---- log.c ---- */
void log_open(void);
void log_ready(void);                    /* settings read: files follow the Debug log setting */
void log_game_begin(const char *name);   /* per-game log file until log_game_end() */
void log_game_end(void);
void logf_(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* what the main thread is doing, reported by the watchdog when frames stop */
extern volatile const char *app_where;
#define WHERE(s) (app_where = (s))
extern volatile const char *app_sub;   /* finer step inside it (renderer, SPU code) */
#define SUBWHERE(s) (app_sub = (s))
/* hang reports: a game is running; calls of the core's callbacks (video, audio,
   input, environment), so the watchdog sees whether the core still progresses */
extern volatile int app_in_game;
extern volatile unsigned app_cb_counts[4];
void log_sync(void);   /* log lines on the disk now (before risky steps) */
void watchdog_start(void);
void watchdog_frame(void);      /* called once per presented frame */

/* ---- config.c ---- */
enum { FILTER_SHARP = 0, FILTER_SMOOTH, FILTER_FXAA, FILTER_FXAA_SPU, FILTER_SHARP_BILINEAR, FILTER_CRT,
       FILTER_CRT_FLAT, FILTER_SCANLINES, FILTER_LCD, FILTER_DEDITHER, FILTER_SHARPEN, FILTER_CRT_CURVE_LITE, FILTER_CRT_FLAT_LITE, FILTER_COUNT };   /* settings files: append only */
/* the Colour setting: a colour matrix on the finished picture (settings files: append only) */
enum { COLOUR_NORMAL = 0, COLOUR_VIVID, COLOUR_GREY, COLOUR_SEPIA, COLOUR_PROTAN, COLOUR_DEUTAN, COLOUR_TRITAN, COLOUR_COUNT };
/* picture shape on the TV; the zoom modes keep the 4:3 proportions and crop the
   top and bottom instead (values are stored in settings.txt: append only) */
enum { ASPECT_4_3 = 0, ASPECT_FULL, ASPECT_14_9, ASPECT_ZOOM_14_9, ASPECT_ZOOM, ASPECT_COUNT };
typedef struct {
    int dynarec;        /* 1 = Lightrec, 0 = interpreter */
    int dynarec_thread; /* Lightrec compiles new code on the PPU's second thread */
    int gpu_scale;      /* half-steps: 0 = software renderer, 1 = software renderer with the polygons on the SPUs,
                       11 = the same at 2x, 12 = the same at 1.5x, 2 = RSX 1x, 3 = 1.5x, 4 = 2x, 5 = 2.5x, 6 = 3x, 7 = 3.5x, 8 = 4x, 9 = 4x wide, 4.5x tall, 10 = 4x wide, 5x tall */
    int gpu_res_target; /* auto resolution target height: 0 = Manual (the Renderer scale rules), 1 = the TV's height, else 480/720/960/1080/1200 */
    int filter;         /* FILTER_* */
    int colour;         /* COLOUR_* */
    int texfilter;      /* RSX texture filter: 0 = nearest (default), 1 = bilinear (upscaled pass only), 2 = bilinear (performance: hardware 15-bit, manual CLUT), 3 = sharp bilinear (texel centres flat, only their edges smoothed) */
    int sprite_texfilter; /* RSX sprite filter: same 0..3 values as texfilter, default nearest; applies to textured GP0 sprites (do_rect) and to textured polygons whose UV mapping is axis-aligned (U only with X, V only with Y, like DuckStation); other polygons keep texfilter */
    int aspect;         /* ASPECT_* */
    int widescreen;     /* GTE widescreen 16:9: 0 off (default), 1 on — RTPS/RTPT scale the projected X offset 3/4 (see gte_widescreen); Aspect is forced to 16:9 while on */
    int frameskip;      /* 0 off, 1 auto */
    int dithering;
    int show_fps;
    int gpu_thread;     /* software renderer on the second PPU thread */
    int stick_dpad;     /* left stick also presses the D-pad */
    int stick_buttons;  /* right stick presses Triangle / X / Square / Circle */
    int analog;         /* DualShock analog sticks on (else a digital pad) */
    int vram_check;     /* debug: software renderer draws too, for VRAM dumps */
    int spu_mdec;       /* FMV (MDEC) decoding on the SPUs */
    int spu_prio;       /* SPU thread group priority, 0-255 (global only; LV2 takes 0 as the highest) */
    int audio_stretch;  /* sound slows down with the game instead of crackling */
    int cpu_clock;      /* PS1 CPU speed: 0 normal, 1 +50%, 2 +75% */
    int low_latency;    /* wait for the last frame to be shown before reading the pad (main loop) */
    int debug_log;      /* extra logging: core debug messages, emulator state in hang and 10 s reports */
    int skip_intro;     /* fast-forward FMVs that start in a game's first 3 minutes */
    int vibration;      /* DualShock vibration */
    int boot_logo;      /* the BIOS shows the PlayStation logo at game start (with a real BIOS) */
    int pal60;          /* European (PAL) games run with NTSC timing, at 60 Hz (from the game start) */
    int speed_limit;    /* 0 normal (catches up after a hitch), 1 strict (never faster), 2 off (as fast as possible) */
    int screen_w;       /* screen adjustment: width and height of the whole */
    int screen_h;       /* picture (game and menus) in % of the TV signal */
    int mc1_mode;       /* memory card 1: 0 = Auto (the game's own serial card), 1 = Shared (chosen imported card, or the default shared card), 2 = None */
    int mc2_mode;       /* memory card 2: same values, default None (slot 2 was always off) */
    char vmc_source[128]; /* base name of the PS3 VMC last imported into the library (global only, display only) */
    char mc1_shared[256]; /* library card file name for slot 1 Shared (saves/imported/<name>), global only; empty = default pcsx-card1.mcd */
    char mc2_shared[256]; /* same for slot 2 Shared (default pcsx-card2.mcd) */
    char last_dir[512];
    char bios_file[128];  /* BIOS: "" auto, "HLE" built-in, else a file in system/ (per game) */
    int cd_speed;       /* CD-ROM speed: 0 normal, 1 turbo (data reads and seeks twice as fast; audio keeps its speed), 2 max (the core's TurboCD: instant seeks + faster reads) */
    int cheat_enable;   /* global-only master gate for cheats (default off): the Cheats menu in the pause menu only appears when this is on, and no cheat is applied while it is off */
    int mc_swap;        /* global-only master gate for live memory card swap (default off): the Swap memory card row in the pause menu only appears when this is on */
    int theme_shape;    /* menu shape, global-only: 0 Mixed (rounded panels/chips, square rows), 1 Round (rows rounded too), 2 Square (everything square) */
    int theme_cover;    /* cover style, global-only: 0 Glossy (spine case + shine), 1 Matte (spine case), 2 Corners (accent brackets), 3 Framed (black frame + shine), 4 Frame Matte (black frame), 5 Shine (bare art + shine), 6 Plain (bare art) */
    int theme_color;    /* menu colours, global-only: 0 Yellow, 1 Blue, 2 Green, 3 Red, 4 Light, 5 Gray, 6 LCD (warm mono), 7 LCD Green (Game Boy), 8 Pink, 9 Purple */
    /* colour correction (Color page, per game): -10..+10, 0 neutral, no enable
       toggle — all zero is the picture as it is, and the panel bypasses the
       colour program entirely then */
    int color_brightness;
    int color_contrast;
    int color_saturation;
    int color_temperature;
    int color_gamma;        /* gamma curve: + brightens midtones, - darkens them; 0 and 1 never move */
    int color_sharpen;      /* sharpen: 0 off .. 10, unsharp mask in the final pass */
    int pgxp;               /* PGXP-lite: 1 GTE vertices at sub-pixel positions (RSX renderer), 2 also perspective-correct textures */
    int pgxp_culling;       /* PGXP culling correction: recompute triangle culling (NCLIP) from the lite table (per game, default off; only effective while pgxp != 0) */
    int pgxp_seam;          /* PGXP seam fill: 0 1/2 pixel, 1 1/4 pixel, 2 off (hwr_pgxp_grow); a supplement to culling, not a replacement */
    int quickmenu_hotkey;   /* quick-menu hotkey: 0 = Start+Select, 1 = L3+R3 */
    int frame_interp;       /* frame interpolation (Salsa64 optical flow): 0 Off, 1 Smooth (interpolate), 2 Low-latency (extrapolate) */
} settings_t;
extern settings_t cfg;
int cfg_auto_target_h(void);  /* resolved auto resolution target height, 0 = Manual/off */
int cfg_spu_on(void);         /* the SPU polygon renderer should be on (gpu_scale 1, 11 or 12) */
int cfg_spu_hr(void);         /* its enhanced mode: 0 = 1x, 1 = 2x (11), 2 = 1.5x (12) */
const char *cfg_renderer_name(void);   /* the Renderer setting as a name, for the log */
int cfg_rsx_on(void);         /* the RSX renderer should be on: a manual scale, or a resolvable auto target */
extern int gte_widescreen;   /* core, libpcsxcore/gte.c: 1 = GTE widescreen 16:9, mirrored from cfg.widescreen */
extern int cdr_speed_up;     /* core, libpcsxcore/cdrom.c: 2 = data reads and seeks twice as fast, mirrored from cfg.cd_speed */
void config_load(void);
void config_save(void);
/* per-game settings: configs/<game>.ini (game = ROM file name without extension) */
void config_game_begin(const char *game);   /* at game start: its file, if any, applies */
void config_game_end(void);                 /* back to the settings for all games */
int  config_game_active(void);              /* the running game uses its own settings */
int  config_game_exists(const char *game);
int  config_game_delete(const char *game);   /* remove configs/<game>.ini, 1 = deleted */
/* shared settings panel (menu.c): file helpers, no game_on/in_game changes */
int  config_panel_overlay(const char *key, settings_t *s);  /* overlay the title's file if it exists */
void config_panel_global(settings_t *out);  /* the settings for all games while one runs */
int  config_panel_apply_title(const char *key, const settings_t *now, settings_t *baseline, int ingame);
int  config_panel_apply_global(const settings_t *now, settings_t *baseline, int ingame);
int  config_panel_title_differs(const settings_t *now, const settings_t *baseline);  /* any per-game value differs from global */
#define SCREEN_MIN 80
#define SCREEN_MAX 130

/* ---- video.c ---- */
int  video_init(void);
void video_shutdown(void);
unsigned video_width(void);
unsigned video_height(void);
/* buffer the core may render the next frame into (mapped for the RSX) */
void *video_frame_buffer(size_t *pitch);
void video_frame_limits(unsigned *w, unsigned *h);   /* the slot's size, for the framebuffer query */
int video_snapshot(uint32_t *out, int w, int h);   /* the game picture last shown, scaled down */
/* begins a display frame: waits until the back buffer may be drawn again */
void video_begin(void);
unsigned video_wait_shown(void);   /* low latency: the last queued frame is on screen; returns the RSX lag (us) */
void video_clear(uint32_t argb);
/* draws a software frame (XRGB8888 in main memory) to the 4:3 or full area */
void video_draw_frame(const void *pix, unsigned w, unsigned h, size_t pitch);
void video_clear_frame_buffer(void);
/* draws a texture already in RSX local memory (used by the GPU renderer) */
void video_draw_rsx_texture(uint32_t offset, unsigned tex_w, unsigned tex_h, size_t pitch,
                            float u0, float v0, float u1, float v1);
/* PS1 dither pattern on the RSX renderer's picture: native_w/h = PS1 pixels
   across the whole texture passed to video_draw_rsx_texture */
void video_set_dither(int on, float native_w, float native_h);
void video_set_rsx_ui_dep(uint32_t dep_off, int chan);
void video_redraw_quick(int on);   /* menus: redraw the game picture without the smoothing passes */
void video_set_frame_fresh(int fresh, int runs);
void video_interp_set_fmv(int fmv_on);
void video_interp_reset(void);
int  video_interp_frame_shown(void);
void video_interp_stats(unsigned *warps, unsigned *cuts, unsigned *timeouts);
/* CPU-drawn overlay (menu, messages): 1280x720 ARGB, alpha blended on top */
uint32_t *video_overlay(void);
void video_overlay_clear(void);
void video_overlay_clear_rows(int y0, int y1);
unsigned video_overlay_generation(void);
void video_draw_overlay(void);
/* draws the overlay, flushing CPU caches only for rows y0..y1 (the rest unchanged) */
void video_draw_overlay_rows(int y0, int y1);
int  video_overlay_border(void);   /* black border left of the game picture, overlay pixels */
void video_borders_dirty(void);    /* clear the borders again (something was drawn there) */
void video_present(void);
void game_screenshot_request(const char *name);   /* pause menu: capture the next clean presented frame as a PNG (hook-free: the game loop does it, video.c untouched) */
void video_flush_cpu_writes(const void *p, size_t n);
/* RSX state shared with the GPU renderer backend */
struct _gcmCtxData;
extern struct _gcmCtxData *rsx_ctx;
void video_reset_state(void);

/* ---- draw.c (overlay text and boxes) ---- */
#define OVL_W 1280
#define OVL_H 720
void ovl_fill(int x, int y, int w, int h, uint32_t argb);
int  ovl_text(int x, int y, const char *s, uint32_t argb);   /* returns end x */
int  ovl_text_width(const char *s);
/* An RGBA image scaled to w x h at x, y (nearest sampling, alpha blended);
   used for the game list's cover panel. No image asset is bundled: the
   image comes from the user's cover pack at run time. */
void ovl_blit(int x, int y, int w, int h, const unsigned char *px, int sw, int sh);
/* PS face buttons, drawn procedurally at run time (no asset file, pkg +0):
   a 24x24 outline glyph, 2 px stroke (1 px flickers at 480i on a CRT).
   Monochrome: every button uses the caller's colour, so glyphs match the
   text they sit next to. */
#define GLYPH_CROSS 0
#define GLYPH_CIRCLE 1
#define GLYPH_TRIANGLE 2
#define GLYPH_SQUARE 3
void ovl_line(int x0, int y0, int x1, int y1, uint32_t argb);   /* 2 px thick */
void ovl_circle(int cx, int cy, int r, uint32_t argb);         /* 2 px outline */
void ovl_button(int x, int y, int btn, uint32_t argb);         /* 24x24 glyph */
void ovl_round_fill(int x, int y, int w, int h, int r, uint32_t argb);   /* filled rounded rect */

/* ---- audio.c ---- */
int  audio_init(void);
void audio_shutdown(void);
void audio_push(const int16_t *stereo, size_t frames);
void audio_set_input_rate(double hz);
void audio_pause(int paused);
void audio_set_stretch(int on);          /* sound slows down with the game */
unsigned audio_fill(void);   /* buffered frames, for diagnostics */
unsigned audio_underruns(void); /* blocks played empty since the last call */
unsigned audio_underruns_total(void); /* blocks played empty since the start */
extern unsigned video_vp_epoch;   /* counts vertex program loads by video.c */
void hooks_gpu_scale(int *sx, float *sy);   /* scale the RSX renderer draws at now (0: off) */

/* ---- input.c ---- */
enum {
    PAD_UP = 1 << 0, PAD_DOWN = 1 << 1, PAD_LEFT = 1 << 2, PAD_RIGHT = 1 << 3,
    PAD_CROSS = 1 << 4, PAD_CIRCLE = 1 << 5, PAD_SQUARE = 1 << 6, PAD_TRIANGLE = 1 << 7,
    PAD_L1 = 1 << 8, PAD_R1 = 1 << 9, PAD_L2 = 1 << 10, PAD_R2 = 1 << 11,
    PAD_L3 = 1 << 12, PAD_R3 = 1 << 13, PAD_START = 1 << 14, PAD_SELECT = 1 << 15,
};
typedef struct { uint32_t buttons; uint8_t lx, ly, rx, ry; int connected; } pad_state_t;
void input_init(void);
void input_poll(void);
void input_rumble(int port, int large, unsigned strength);   /* from the core (0-65535) */
void input_rumble_stop(void);
const pad_state_t *input_pad(int port);
uint32_t input_pressed(void);   /* newly pressed buttons on any pad (menu navigation) */
const char *input_names(uint32_t buttons, char *out, size_t n);

/* ---- menu.c ---- */
/* runs the game list / settings; returns the path of the game to start, or NULL to quit */
const char *menu_run(void);
/* in-game menu (quick-menu hotkey); returns 1 to return to the game list */
int menu_ingame(void);

/* ---- main.c ---- */
extern volatile int app_exit_requested;
void log_memory(const char *when);
void app_poll_system(void);
const char *app_game_name(void);   /* ROM file name without extension ("BIOS" for the BIOS menu) */
int app_game_is_bios(void);
int app_game_is_exe(void);         /* a bare .exe, not a disc/image */        /* the running "game" is the BIOS menu, not a disc/image */
/* ---- cheats (main.c): feeding the core's dormant cheat engine ---- */
void cheat_apply_saved(int include_manual);  /* reset + feed enabled codes from the state file; gate, BIOS and serial checked inside */
void cheat_reset_all(void);                  /* clear all fed codes + pending manual disables */
void cheat_post_frame(void);                 /* disable manual codes after their first emulated frame */
int cheat_enabled_count(void);               /* codes currently fed to the engine */
int cheat_db_path(const char *serial, char *out, size_t n);  /* cheat file for a serial: user file (PSXISO/cheats) wins over the bundled database, whole-file, no merge; 1 = user file, 0 = bundled */
/* Disk control (stored from env_cb, ext preferred, base as fallback):
   the Swap disc picker reads the playlist through these and swaps with
   one eject -> change -> close cycle per call. */
int disk_iface_available(void);              /* the core delivered an interface */
unsigned disk_iface_num_images(void);        /* discs in the loaded playlist (1 for a single image) */
unsigned disk_iface_current_index(void);     /* index of the disc in the drive */
int disk_iface_label(unsigned i, char *buf, size_t len);  /* 0 ok, -1 unavailable */
int disk_iface_path(unsigned i, char *buf, size_t len);   /* 0 ok, -1 unavailable */
int disk_iface_swap_to_index(unsigned i);    /* swap to a playlist disc; 0 ok */
int disk_iface_swap_to_file(const char *path);  /* replace the drive's disc with an image file; 0 ok */
void disk_iface_close_lid(void);               /* close a lid a swap left open (on resume); no-op otherwise */
void disk_iface_drop_lid(void);                /* drop a pending lid close (on quit); no eject call */

/* spu_mdec.c: FMV decoding on the SPUs */
int  spu_mdec_init(int nspu);              /* starts the SPU threads + self-test; 1 = usable */
void spu_mdec_enable(int on);              /* installs / removes the core hooks */
void spu_mdec_shutdown(void);
int  spu_mdec_active(void);
int  spu_mdec_nspu(void);                /* the worker count init asked for (0: none) */
void spu_mdec_stats(unsigned *streams, unsigned *mbs, unsigned *misses, double *wait_ms);   /* and resets */
int  spu_aa_available(void);               /* SPU anti-aliasing of the displayed picture */
int  spu_aa_start(uint64_t in_ea, uint64_t out_ea, uint64_t label_ea, uint32_t label_value,
                  unsigned w, unsigned h, unsigned pitch);
int  spu_aa_wait(unsigned max_us);         /* 1 done, 0 not yet, -1 an SPU gave up */
void spu_aa_stats(unsigned *frames, unsigned *late, double *wait_ms);   /* and resets */
int  spu_interp_available(void);
int  spu_interp_start(const void *job_in);
int  spu_interp_wait(unsigned max_us, uint32_t *sad_x256);

#endif
