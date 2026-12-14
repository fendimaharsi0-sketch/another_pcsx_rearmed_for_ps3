/* Frame-interpolation motion search job for an SPU (Salsa64 block-matching
 * design: 3-level luma pyramid at 320x240, 8x8 blocks, L2 full search +-8
 * and L1/L0 diamond refinement). The SPU waits for the RSX backend label saying
 * the 320x240 X8R8G8B8 downsample is in main memory, updates the luma pyramid,
 * and writes a 40x30 A8R8G8B8 motion-vector texture back to main memory. */
#ifndef INTERP_JOB_H
#define INTERP_JOB_H
#include <stdint.h>

#define INTERP_W   320
#define INTERP_H   240
#define INTERP_BW  (INTERP_W / 8)   /* 40 */
#define INTERP_BH  (INTERP_H / 8)   /* 30 */

typedef struct {
    uint64_t xrgb_ea;        /* input cur 320x240 X8R8G8B8 in main memory (128-byte aligned) */
    uint64_t cur_y_ea;       /* cur 320x240 8-bit luma (76800 B, 128-byte aligned) */
    uint64_t cur_l1_ea;      /* cur 160x120 8-bit luma (19200 B, 128-byte aligned) */
    uint64_t cur_l2_ea;      /* cur 80x60 8-bit luma (4800 B, 128-byte aligned) */
    uint64_t prev_y_ea;      /* prev 320x240 8-bit luma */
    uint64_t prev_l1_ea;     /* prev 160x120 8-bit luma */
    uint64_t prev_l2_ea;     /* prev 80x60 8-bit luma */
    uint64_t vec_ea;         /* output 40x30 A8R8G8B8 vectors (4800 B, 128-byte aligned) */
    uint64_t label_ea;       /* RSX label word (16-byte aligned) */
    uint64_t done_ea;        /* 16 bytes: [0]=seq (|0x80000000 timeout), [1]=mean_sad_x256 */
    uint32_t label_value;    /* wait until label equals this */
    uint32_t seq;
    uint32_t timeout;        /* decrementer ticks to wait for label */
    uint32_t do_search;      /* 0: build luma+pyramid only (first frame), 1: full search */
} __attribute__((aligned(128))) interp_job;

#endif
