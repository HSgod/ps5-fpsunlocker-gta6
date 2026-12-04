/* fg_runtime.c -- position-independent C runtime injected into GTAVI's .text
 * tail cave for Frame Generation (RDNA2 MCFG compute shader + adaptive pacing). */
#include "fg_runtime.h"

typedef int32_t  (*fn_reg_bufs2_t)(int32_t, int32_t, int32_t, const void *, int32_t, const void *, int32_t, void *);
typedef int32_t  (*fn_submit_flip_t)(int32_t, int32_t, int32_t, int64_t);
typedef int32_t  (*fn_get_flip_st_t)(int32_t, void *);
typedef int32_t  (*fn_set_flip_rate_t)(int32_t, int32_t);
typedef void    *(*fn_upscaler_exec_t)(void *, void *, void *);
typedef int32_t  (*fn_alloc_dmem_t)(int64_t, int64_t, uint64_t, uint64_t, int32_t, int64_t *);
typedef int32_t  (*fn_map_dmem_t)(void **, uint64_t, int32_t, int32_t, int64_t, uint64_t);
typedef uint64_t (*fn_dmem_size_t)(void);
typedef uint64_t (*fn_proc_time_us_t)(void);
typedef int32_t  (*fn_agc_compute_t)(uint32_t pipe_id, const void *submit_info);
typedef int32_t  (*fn_pth_create_t)(void **, const void *, void *(*)(void *), void *, const char *);
typedef int32_t  (*fn_usleep_t)(uint32_t);
typedef uint64_t (*fn_agc_setflip_t)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);

struct agc_submit_info {
    uint64_t cmd_va;
    uint32_t num_dwords;
    uint8_t  flags;
    uint8_t  pad[3];
};

#define STR_HELPER(x) #x
#define STR(x) STR_HELPER(x)

__asm__(
    ".section .text.entry,\"ax\",@progbits\n"
    ".p2align 3\n"
    "fg_entry_table:\n"
    "  jmp fg_hook_reg_bufs2\n"
    "  .p2align 3\n"
    "  jmp fg_hook_submit_flip\n"
    "  .p2align 3\n"
    "  jmp fg_hook_taa2u_exec\n"
    "  .p2align 3\n"
    "  jmp fg_hook_pssr_exec\n"
    "  .p2align 3\n"
    "  jmp fg_hook_set_flip_rate\n"
    "  .p2align 3\n"
    "  jmp fg_hook_agc_setflip\n"
    "  .p2align 3\n"
    ".previous\n"
);

/* PS5 .text is execute-only (XOM): compute eboot base via LEA + patched 32-bit
 * cave RVA immediate without ever reading data from .text. */
static __attribute__((noinline)) uintptr_t fg_base(void) {
    uintptr_t cave_va;
    uint64_t cave_rva;
    __asm__("lea fg_entry_table(%%rip), %0\n\t"
            "movl $" STR(FG_RT_CAVE_MAGIC) ", %k1"
            : "=r"(cave_va), "=r"(cave_rva));
    return cave_va - cave_rva;
}

static inline const struct fg_rt_syms *fg_syms(void) {
    return (const struct fg_rt_syms *)(fg_base() + (uint64_t)FG_RT_SYMS_RVA);
}

static inline struct fg_rt_ctx *fg_ctx(void) {
    return (struct fg_rt_ctx *)(fg_base() + (uint64_t)FG_RT_CTX_RVA);
}

static inline const volatile struct fg_rt_ctrl *fg_ctrl(void) {
    return (const volatile struct fg_rt_ctrl *)(fg_base() + (uint64_t)FG_RT_CTRL_RVA);
}

static inline void emit_release_mem(volatile uint32_t *p, uint64_t addr, uint32_t val) {
    p[0] = 0xc0064900u; /* PKT3_RELEASE_MEM, count=6 (8 dwords) */
    p[1] = 0x06000528u; /* EOP_TS + TC_WB/INV (exact GTAVI MEC template) */
    p[2] = 0x20010000u; /* DATA_SEL=1 (32-bit imm), DST_SEL=mem */
    p[3] = (uint32_t)(addr & 0xffffffffu);
    p[4] = (uint32_t)(addr >> 32);
    p[5] = val;
    p[6] = 0u;
    p[7] = 0u;
}

static inline uint32_t target_frame_us(const struct fg_rt_syms *s, const struct fg_rt_ctx *c) {
    uint32_t g_us = *(const volatile uint32_t *)(uintptr_t)(s->base + FG_TARGET_FT_US_RVA);
    if (g_us > 0u && g_us <= 18000u)
        return 16667u; /* 60 FPS live target (do not clamp to 30 when rate==1 on 120 Hz) */
    if (g_us > 18000u && g_us <= 27000u)
        return 25000u; /* 40 -> 80 FPS */
    if (g_us > 27000u)
        return 33367u; /* 30 -> 60 FPS on 59.94/119.88 Hz HDMI */
    int32_t rate = __atomic_load_n(&c->game_flip_rate, __ATOMIC_RELAXED);
    if (rate == 1 || rate == 3)
        return 33367u;
    return 25000u;
}

static inline int32_t poll_fst(fn_get_flip_st_t fn, int32_t h, uint64_t st[16]) {
    int k;
    for (k = 0; k < 16; k++) st[k] = 0;
    return fn(h, st);
}

static inline void copy8(volatile uint32_t *dst, const volatile uint32_t *src) {
    int j;
    for (j = 0; j < 8; j++) dst[j] = src[j];
}

static inline void fill_swap_tsharp(volatile uint32_t *t, uint64_t va,
                                    uint32_t out_w, uint32_t out_h, uint32_t img_fmt) {
    uint32_t wm1 = out_w - 1u;
    uint32_t hm1 = out_h - 1u;
    t[0] = (uint32_t)(va >> 8);
    t[1] = img_fmt | ((wm1 & 3u) << 30) | (uint32_t)((va >> 40) & 0xffu);
    t[2] = ((wm1 >> 2) & 0xfffu) | ((hm1 & 0x3fffu) << 14);
    t[3] = 0x91b00facu; /* 2D, sw_mode=27, RGBA */
    t[4] = 0u;
    t[5] = 0x00700000u;
    t[6] = 0u;
    t[7] = 0u;
}

static void pace_game_frame(const struct fg_rt_syms *s, struct fg_rt_ctx *c, uint64_t *now_io) {
    uint64_t now = *now_io;
    uint32_t target_us = target_frame_us(s, c);
    if (!__atomic_load_n(&c->pace_started, __ATOMIC_ACQUIRE) ||
        c->pace_thr_rc != 0 || !c->last_exec_us ||
        !s->fn_usleep || !s->fn_proc_time_us || target_us <= 18000u)
        return;
    fn_usleep_t do_usleep = (fn_usleep_t)(uintptr_t)s->fn_usleep;
    fn_proc_time_us_t get_time = (fn_proc_time_us_t)(uintptr_t)s->fn_proc_time_us;
    uint64_t next_us = c->last_exec_us + (uint64_t)target_us;
    if (__atomic_load_n(&c->game_flip_rate, __ATOMIC_RELAXED) == 1 && c->fg_buf_va) {
        /* Self-correcting 60 Hz VBlank phase lock: if a skip occurred, delay the
         * next game frame by +2 ms so out-of-phase boots (which otherwise stick at
         * 30 FPS / fg_flips=0) and heavy hitches walk back into pending==0. */
        volatile uint32_t *last_skips = (volatile uint32_t *)(uintptr_t)(c->fg_buf_va + FG_SCRATCH_OFF + FG_LAST_SKIPS_OFF);
        uint32_t cur_skips = __atomic_load_n(&c->fg_skip_cnt, __ATOMIC_RELAXED);
        if (cur_skips > *last_skips) {
            *last_skips = cur_skips;
            next_us += 2000ull;
        }
    }
    if (now >= next_us || (next_us - now) > 50000ull)
        return;
    while (now < next_us) {
        uint64_t rem = next_us - now;
        if (rem > 2000ull)
            do_usleep((uint32_t)(rem - 1500ull));
        else if (rem > 300ull)
            do_usleep(200u);
        else
            __asm__ volatile("pause" ::: "memory");
        now = get_time();
    }
    *now_io = now;
}

static void *fg_pace_thread(void *arg) {
    const struct fg_rt_syms *s = fg_syms();
    struct fg_rt_ctx *c = fg_ctx();
    fn_usleep_t do_usleep = (fn_usleep_t)(uintptr_t)s->fn_usleep;
    fn_proc_time_us_t get_time = (fn_proc_time_us_t)(uintptr_t)s->fn_proc_time_us;
    fn_get_flip_st_t get_fst = (fn_get_flip_st_t)(uintptr_t)s->fn_get_flip_st;
    fn_submit_flip_t sub_flip = (fn_submit_flip_t)(uintptr_t)s->fn_submit_flip;
    volatile uint32_t *fence = (volatile uint32_t *)(uintptr_t)(c->fg_buf_va + FG_SCRATCH_OFF + FG_FENCE_OFF);
    uint32_t last_seq = 0u;
    uint64_t last_seen_real_ts = 0ull;
    uint64_t last_fg_flip_us = 0ull;
    int lfc_active = 0;
    (void)arg;

    for (;;) {
        uint32_t seq = __atomic_load_n(&c->pending_seq, __ATOMIC_ACQUIRE);
        int32_t vo_h = __atomic_load_n(&c->vo_handle, __ATOMIC_RELAXED);
        if (seq == last_seq) {
            do_usleep(500u);
            continue;
        }
        last_seq = seq;

        uint64_t start_us = c->frame_ts_us;
        uint64_t base_real_ts = c->pending_base_ts;
        int64_t flip_arg = c->pending_flip_arg;
        int32_t flip_rate = __atomic_load_n(&c->game_flip_rate, __ATOMIC_RELAXED);
        uint32_t base_frame_us = target_frame_us(s, c);
        int is_60hz = (flip_rate == 1 && base_frame_us > 28000u);
        uint32_t avg_us = __atomic_load_n(&c->avg_dt_us, __ATOMIC_RELAXED);
        const volatile uint32_t *dt_cur = (const volatile uint32_t *)(uintptr_t)(
            c->fg_buf_va + FG_SCRATCH_OFF + ((seq & 1u) ? FG_DESC1_OFF : FG_DESC0_OFF));
        int is_lfc = (dt_cur[48] != 0u);
        /* In unlocked VRR LFC mode (fps=60), use hysteresis around PS5's 48 Hz VRR floor:
         * engage doubling at <= 47.6 FPS (>= 21.0 ms) and disengage at >= 52.0 FPS (<= 19.2 ms)
         * so hovering near 48 FPS never oscillates between 1x and 2x every few frames. */
        if (is_lfc && base_frame_us <= 18000u && avg_us > 0u) {
            if (!lfc_active && avg_us >= 21000u)
                lfc_active = 1;
            else if (lfc_active && avg_us <= 19200u)
                lfc_active = 0;
            if (!lfc_active)
                continue;
        } else {
            lfc_active = 0;
        }
        uint32_t frame_us = base_frame_us;
        if (!is_60hz && avg_us > base_frame_us)
            frame_us = (avg_us > 40000u) ? 40000u : avg_us;

        uint32_t half_dt = frame_us >> 1; /* 16683 us for 30->60, 12500+ us for 40->80/VRR */
        uint32_t margin_us = (flip_rate == 3) ? 2500u : (half_dt >> 4);
        if (margin_us < 200u)
            margin_us = 200u;
        uint32_t lead_dt = is_60hz ? 0u : ((half_dt > margin_us) ? (half_dt - margin_us) : half_dt);

        if (base_real_ts > last_seen_real_ts)
            last_seen_real_ts = base_real_ts;

        uint64_t target_us = start_us + (uint64_t)lead_dt;
        if (!is_60hz && base_real_ts && start_us >= base_real_ts &&
            (start_us - base_real_ts) < (uint64_t)frame_us) {
            target_us = base_real_ts + (uint64_t)lead_dt;
        }
        uint64_t deadline_us = is_60hz
            ? ((base_real_ts ? base_real_ts : start_us) + 14500ull)
            : (target_us + (uint64_t)frame_us);

        uint64_t last_fst_poll_us = 0ull;
        uint32_t cur_pending = 1u;

        for (;;) {
            uint64_t now = get_time();
            uint32_t fv = *fence;
            __atomic_store_n(&c->gpu_done_seq, fv, __ATOMIC_RELAXED);

            if (vo_h > 0 && (!last_fst_poll_us || now >= last_fst_poll_us + 100ull ||
                             (fv >= seq && now >= target_us))) {
                uint64_t st0[16];
                last_fst_poll_us = now;
                if (poll_fst(get_fst, vo_h, st0) == 0) {
                    int cb0 = (int)(st0[7] & 0xffffffffu);
                    cur_pending = (uint32_t)(st0[6] >> 32);
                    if (cb0 == 0 || cb0 == 1) {
                        __atomic_store_n(&c->last_real_buf, (uint32_t)cb0, __ATOMIC_RELAXED);
                        if (st0[1] > last_seen_real_ts) {
                            last_seen_real_ts = st0[1];
                            if (!base_real_ts) {
                                /* Real frame N-1 landed after submit_fg_job (GPU spike):
                                 * anchor to N-1 instead of falsely marking N-1 as late. */
                                base_real_ts = st0[1];
                                if (!is_60hz) {
                                    target_us = base_real_ts + (uint64_t)lead_dt;
                                    deadline_us = target_us + (uint64_t)frame_us;
                                } else {
                                    deadline_us = base_real_ts + 14500ull;
                                }
                            }
                        }
                    }
                }
            }

            if (now >= deadline_us || (base_real_ts && last_seen_real_ts > base_real_ts))
                break;
            if (fv >= seq && now >= target_us && (!is_60hz || cur_pending == 0u))
                break;

            if (target_us > now + 500ull)
                do_usleep(400u);
            else if (fv < seq || (is_60hz && cur_pending != 0u))
                do_usleep(100u);
            else
                __asm__ volatile("pause" ::: "memory");
        }

        if (*fence >= seq && vo_h > 0) {
            if (dt_cur[34] == 0u && dt_cur[48] == 0u) {
                __atomic_fetch_add(&c->fg_skip_cnt, 1u, __ATOMIC_RELAXED);
                continue;
            }
            uint64_t now_flip = get_time();
            uint64_t min_gap = is_60hz ? (uint64_t)(frame_us >> 1) : (uint64_t)((frame_us * 3u) >> 3);
            if (last_fg_flip_us && now_flip > last_fg_flip_us &&
                (now_flip - last_fg_flip_us) < min_gap) {
                __atomic_fetch_add(&c->fg_skip_cnt, 1u, __ATOMIC_RELAXED);
                continue;
            }
            uint64_t st[16];
            if (poll_fst(get_fst, vo_h, st) == 0) {
                int cb = (int)(st[7] & 0xffffffffu);
                uint32_t pending = (uint32_t)(st[6] >> 32);
                /* Strict monotonic guard: never flip (N-1)+0.5 if real frame N already landed.
                 * In VRR LFC mode, also require pending == 0 so a duplicate frame never delays
                 * a real game frame (prevents input latency spikes). */
                int late = ((cb == 0 || cb == 1) && base_real_ts && st[1] > base_real_ts);
                uint32_t max_pending = is_60hz ? 0u : 1u;
                if (!late && pending <= max_pending &&
                    (__atomic_load_n(&c->reg_state, __ATOMIC_ACQUIRE) & FG_BUFFER_REGISTERED) &&
                    vo_h == __atomic_load_n(&c->vo_handle, __ATOMIC_RELAXED)) {
                    int32_t rc = sub_flip(vo_h, 2, 1, flip_arg);
                    __atomic_store_n(&c->test_flip_rc, rc, __ATOMIC_RELAXED);
                    if (rc == 0) {
                        __atomic_fetch_add(&c->fg_flip_cnt, 1u, __ATOMIC_RELAXED);
                        last_fg_flip_us = now_flip;
                    } else {
                        __atomic_fetch_add(&c->fg_skip_cnt, 1u, __ATOMIC_RELAXED);
                    }
                } else {
                    __atomic_fetch_add(&c->fg_skip_cnt, 1u, __ATOMIC_RELAXED);
                }
            }
        } else {
            __atomic_fetch_add(&c->fg_skip_cnt, 1u, __ATOMIC_RELAXED);
        }
    }
    return 0;
}

static void submit_fg_job(const struct fg_rt_syms *s, struct fg_rt_ctx *c,
                          uint64_t now_us, int cur_buf, int64_t flip_arg,
                          uint64_t base_real_ts) {
    uint64_t scratch_va;
    uint32_t seq;
    uint64_t cb_va;
    volatile uint32_t *cb;
    volatile uint32_t *fence;
    uint64_t src, dst;
    uint32_t n;
    struct agc_submit_info info;
    fn_agc_compute_t submit_compute;

    if (!c->fg_buf_va || !s->fn_agc_compute)
        return;

    if (cur_buf == 0 || cur_buf == 1)
        __atomic_store_n(&c->last_real_buf, (uint32_t)cur_buf, __ATOMIC_RELAXED);

    if (!__atomic_load_n(&c->pace_started, __ATOMIC_RELAXED) && c->exec_count >= 35u &&
        s->fn_pth_create && s->fn_usleep && s->fn_proc_time_us &&
        s->fn_get_flip_st && s->fn_submit_flip) {
        void *thr = 0;
        fence = (volatile uint32_t *)(uintptr_t)(c->fg_buf_va + FG_SCRATCH_OFF + FG_FENCE_OFF);
        *fence = 0u;
        fence[1] = 0u; /* last_skips for 60 Hz phase-nudge */
        volatile uint8_t *sh_dst = (volatile uint8_t *)(uintptr_t)(c->fg_buf_va + FG_SCRATCH_OFF + FG_SHADER_OFF);
        uint32_t j;
        for (j = 0u; j < s->shader_size; j++)
            sh_dst[j] = s->shader_code[j];
        __asm__ volatile("sfence" ::: "memory");
        c->pace_thr_rc = ((fn_pth_create_t)(uintptr_t)s->fn_pth_create)(
            &thr, 0, fg_pace_thread, 0, s->thr_name);
        c->pace_thr_handle = (uint64_t)(uintptr_t)thr;
        __atomic_store_n(&c->pace_started, 1u, __ATOMIC_RELEASE);
        if (c->pace_thr_rc == 0 && c->vo_handle > 0 && s->fn_set_flip_rate)
            ((fn_set_flip_rate_t)(uintptr_t)s->fn_set_flip_rate)(c->vo_handle, 0);
        return;
    }

    if (!__atomic_load_n(&c->pace_started, __ATOMIC_RELAXED) || c->pace_thr_rc != 0)
        return;

    uint32_t curr_idx = __atomic_load_n(&c->last_real_buf, __ATOMIC_RELAXED) & 1u;
    src = c->swap_bufs[curr_idx];
    if (!src)
        return;

    scratch_va = c->fg_buf_va + FG_SCRATCH_OFF;
    fence = (volatile uint32_t *)(uintptr_t)(scratch_va + FG_FENCE_OFF);
    seq = __atomic_load_n(&c->pending_seq, __ATOMIC_RELAXED) + 1u;

    /* 2-slot ring buffer guard: ensure previous use of slot (seq - 2) finished on GPU */
    if (seq > 2u && *fence < seq - 2u) {
        uint32_t spins = 0u;
        while (*fence < seq - 2u && spins++ < 40u)
            ((fn_usleep_t)(uintptr_t)s->fn_usleep)(250u);
        if (*fence < seq - 2u) {
            __atomic_fetch_add(&c->fg_skip_cnt, 1u, __ATOMIC_RELAXED);
            return;
        }
    }

    /* 2-slot ring buffer at +0x1000 / +0x2000 (4 KB per slot) */
    cb_va = scratch_va + ((seq & 1u) ? FG_CB1_OFF : FG_CB0_OFF);
    cb = (volatile uint32_t *)(uintptr_t)cb_va;
    dst = c->fg_buf_va;
    n = 0u;

    if ((s->flags & 8u) && s->shader_size > 0u && c->swap_bufs[0] && c->swap_bufs[1]) {
        uint64_t sh_va = scratch_va + FG_SHADER_OFF; /* 256-byte aligned gfx1013 ISA */
        uint64_t desc_va = scratch_va + ((seq & 1u) ? FG_DESC1_OFF : FG_DESC0_OFF);
        volatile uint32_t *dt = (volatile uint32_t *)(uintptr_t)desc_va;
        const volatile uint32_t *vel_td = (const volatile uint32_t *)(uintptr_t)(scratch_va + FG_VEL_TD_OFF);
        uint32_t sw = __atomic_load_n(&c->swap_w, __ATOMIC_ACQUIRE);
        uint32_t sh = __atomic_load_n(&c->swap_h, __ATOMIC_ACQUIRE);
        uint32_t out_w = sw ? sw : 3840u;
        uint32_t out_h = sh ? sh : 2160u;
        uint32_t inv_w = 0x39888889u, inv_h = 0x39f2b9d6u;
        uint32_t half_w = 0x44f00000u, half_h = 0x44870000u;
        uint32_t vel_w = 2112u, vel_h = 1188u, vel_ok = 0u;

        if (out_w == 2560u) {
            inv_w = 0x39cccccdu; inv_h = 0x3a360b61u;
            half_w = 0x44a00000u; half_h = 0x44340000u;
        } else if (out_w == 1920u) {
            inv_w = 0x3a088889u; inv_h = 0x3a72b9d6u;
            half_w = 0x44700000u; half_h = 0x44070000u;
        } else {
            out_w = 3840u; out_h = 2160u;
        }

        /* Auto-detect 8-bit SDR vs 10-bit HDR from live swap[0] pixel:
         * 10-bit HDR (R10G10B10A2) always has top 2 alpha bits = 11 (0xc0000000);
         * 8-bit SDR has varying alpha (e.g. 0x00, 0x55) — latch SDR on first non-HDR pixel. */
        uint32_t rs = __atomic_load_n(&c->reg_state, __ATOMIC_ACQUIRE);
        if (!(rs & FG_BUFFER_SDR)) {
            uint32_t v = *(const volatile uint32_t *)(uintptr_t)(c->swap_bufs[0] + 0x00200000ull);
            if (v && (v & 0xc0000000u) != 0xc0000000u)
                rs = __atomic_fetch_or(&c->reg_state, FG_BUFFER_SDR, __ATOMIC_RELEASE) | FG_BUFFER_SDR;
        }
        uint32_t img_fmt = (rs & FG_BUFFER_SDR)
                           ? 0x03800000u : 0x03200000u; /* GFX10 8_8_8_8_UNORM (56) vs 2_10_10_10_UNORM (50) */
        uint64_t bva[3] = { c->swap_bufs[curr_idx], c->swap_bufs[curr_idx ^ 1u], dst };
        int bi;
        for (bi = 0; bi < 3; bi++)
            fill_swap_tsharp(dt + bi * 8, bva[bi], out_w, out_h, img_fmt);
        copy8(dt + 24, vel_td);
        if (vel_td[0] != 0u) {
            uint32_t w = (((vel_td[2] & 0xfffu) << 2) | ((vel_td[1] >> 30) & 3u)) + 1u;
            uint32_t h = ((vel_td[2] >> 14) & 0x3fffu) + 1u;
            if (w >= 640u && w <= 3840u && h >= 360u && h <= 2160u) {
                vel_w = w;
                vel_h = h;
                vel_ok = 1u;
            }
        }
        /* +0x80: vel_w, vel_h, vel_ok (0 in LFC mode -> clean curr copy), max_x */
        uint32_t lfc_on = fg_ctrl()->fg_lfc ? 1u : 0u;
        dt[32] = vel_w;
        dt[33] = vel_h;
        dt[34] = lfc_on ? 0u : vel_ok;
        dt[35] = out_w - 1u;
        /* +0x90: max_y, hud_top_y, hud_mm_x, hud_mm_y (scaled proportionally from 4K) */
        uint32_t hud_bot_y = (out_h * 1580u) / 2160u;
        dt[36] = out_h - 1u;
        dt[37] = out_h / 12u;
        dt[38] = (out_w * 820u) / 3840u;
        dt[39] = hud_bot_y;
        /* +0xa0: IEEE-754 bits of 1/out_w, 1/out_h, 0.5*out_w, 0.5*out_h */
        dt[40] = inv_w;
        dt[41] = inv_h;
        dt[42] = half_w;
        dt[43] = half_h;
        /* +0xb0: hud_br_x, hud_br_y (bottom-right HUD/phone popup), ret_x0, ret_y0 */
        dt[44] = (out_w * 25u) >> 5;
        dt[45] = hud_bot_y;
        dt[46] = (out_w >> 1) - 24u;
        dt[47] = (out_h >> 1) - 24u;
        /* +0xc0: lfc_on (1 = VRR LFC clean frame doubling, 0 = FrameGen warp) */
        dt[48] = lfc_on;
        /* +0xc4: depth_ok, +0xe0..+0xff: T# depth (R32_FLOAT reversed-Z, auto-discovered) */
        {
            const volatile uint32_t *dep_td = (const volatile uint32_t *)(uintptr_t)(scratch_va + FG_DEP_TD_OFF);
            uint32_t dep_ok = 0u;
            copy8(dt + 56, dep_td);
            if (vel_ok && dep_td[0] != 0u) {
                uint32_t dw = (((dep_td[2] & 0xfffu) << 2) | ((dep_td[1] >> 30) & 3u)) + 1u;
                uint32_t dh = ((dep_td[2] >> 14) & 0x3fffu) + 1u;
                if (dw == vel_w && dh == vel_h)
                    dep_ok = 1u;
            }
            dt[49] = dep_ok;
        }

        /* COMPUTE_PGM_LO / HI (sh_off 0x20c) */
        cb[n++] = 0xc0027602u; cb[n++] = 0x0000020cu;
        cb[n++] = (uint32_t)(sh_va >> 8);
        cb[n++] = (uint32_t)(sh_va >> 40);
        /* COMPUTE_PGM_RSRC1 / RSRC2 (sh_off 0x212) */
        cb[n++] = 0xc0027602u; cb[n++] = 0x00000212u;
        cb[n++] = 0xc02c01c7u;
        cb[n++] = 0x00000984u;
        /* COMPUTE_PGM_RSRC3 (sh_off 0x228) */
        cb[n++] = 0xc0017602u; cb[n++] = 0x00000228u;
        cb[n++] = 0x00000000u;
        /* COMPUTE_NUM_THREAD_X / Y / Z (sh_off 0x207): 8x8x1 = Wave64 */
        cb[n++] = 0xc0037602u; cb[n++] = 0x00000207u;
        cb[n++] = 8u; cb[n++] = 8u; cb[n++] = 1u;
        /* COMPUTE_RESOURCE_LIMITS + STATIC_THREAD_MGMT_SE0..1 (sh_off 0x215) */
        cb[n++] = 0xc0037602u; cb[n++] = 0x00000215u;
        cb[n++] = 0x00000000u; cb[n++] = 0xffffffffu; cb[n++] = 0xffffffffu;
        /* COMPUTE_STATIC_THREAD_MGMT_SE2..3 (sh_off 0x219) */
        cb[n++] = 0xc0027602u; cb[n++] = 0x00000219u;
        cb[n++] = 0xffffffffu; cb[n++] = 0xffffffffu;
        /* COMPUTE_USER_DATA_0..1 (sh_off 0x240): 64-bit ptr to descriptor table */
        cb[n++] = 0xc0027602u; cb[n++] = 0x00000240u;
        cb[n++] = (uint32_t)(desc_va & 0xffffffffu);
        cb[n++] = (uint32_t)(desc_va >> 32);
        /* PKT3_DISPATCH_DIRECT (opcode 0x15, count 3, shader_type=1) */
        cb[n++] = 0xc0031502u;
        cb[n++] = (out_w + 7u) >> 3;
        cb[n++] = (out_h + 7u) >> 3;
        cb[n++] = 1u;
        cb[n++] = 0x00000005u; /* COMPUTE_SHADER_EN | FORCE_START_AT_000 (Wave64) */
    } else {
        return;
    }
    emit_release_mem(cb + n, scratch_va + 0x100u, seq);
    n += 8u;
    __asm__ volatile("sfence" ::: "memory");

    info.cmd_va = cb_va;
    info.num_dwords = n;
    info.flags = 0u;
    info.pad[0] = 0u; info.pad[1] = 0u; info.pad[2] = 0u;
    submit_compute = (fn_agc_compute_t)(uintptr_t)s->fn_agc_compute;
    c->gpu_rc1 = submit_compute(0x48u, &info);
    if (c->gpu_rc1 == 0) {
        c->frame_ts_us = now_us;
        c->pending_flip_arg = flip_arg;
        c->pending_base_ts = base_real_ts;
        __atomic_store_n(&c->pending_seq, seq, __ATOMIC_RELEASE);
    }
}

static __attribute__((noinline)) const uint32_t *get_param_td(const void *params, int k) {
    uint64_t pk = ((const uint64_t *)params)[k];
    if ((pk - 0x100000000ull) >= 0x3f00000000ull || (pk & 7ull)) return 0;
    uint64_t sub = *(const uint64_t *)(uintptr_t)(pk + 8u);
    if ((sub - 0x100000000ull) >= 0x3f00000000ull || (sub & 7ull)) return 0;
    uint64_t tptr = *(const uint64_t *)(uintptr_t)(sub + 0x78u);
    if ((tptr - 0x100000000ull) >= 0x3f00000000ull || (tptr & 3ull)) return 0;
    return (const uint32_t *)(uintptr_t)tptr;
}

static __attribute__((noinline)) fn_upscaler_exec_t record_upscaler_frame(uint32_t mode, void *params) {
    const struct fg_rt_syms *s = fg_syms();
    struct fg_rt_ctx *c = fg_ctx();
    uint64_t now = 0;
    fn_proc_time_us_t get_time = (fn_proc_time_us_t)(uintptr_t)s->fn_proc_time_us;
    fn_get_flip_st_t get_fst = (fn_get_flip_st_t)(uintptr_t)s->fn_get_flip_st;
    fn_usleep_t do_usleep = (fn_usleep_t)(uintptr_t)s->fn_usleep;

    if (get_time)
        now = get_time();
    c->exec_count++;
    c->exec_mode = mode;

    if (c->vo_handle > 0 && get_fst) {
        uint64_t st[16];
        uint64_t prev_flip_ts = c->last_real_flip_ts;
        uint64_t wait_start = now;
        int i;

        /* Wait until real frame N-1 lands on HDMI so last_real_buf points to N-1 (never stale N-2).
         * 30->60 modes (rate 1/3) hold buf[2] for 16.68 ms so allow up to 14 ms (absorbed by
         * pace_game_frame's 33.37 ms sleep); 40->80/VRR (rate 2) caps at 6 ms.
         * In unlocked VRR LFC (fps=60) above 48 FPS, skip waiting & GPU copy completely (0 ms lag). */
        const volatile struct fg_rt_ctrl *ctrl = fg_ctrl();
        int32_t flip_rate = __atomic_load_n(&c->game_flip_rate, __ATOMIC_RELAXED);
        uint32_t cur_avg = __atomic_load_n(&c->avg_dt_us, __ATOMIC_RELAXED);
        uint32_t g_us = *(const volatile uint32_t *)(uintptr_t)(s->base + FG_TARGET_FT_US_RVA);
        int lfc_idle = (__atomic_load_n(&c->pace_started, __ATOMIC_RELAXED) &&
                        ctrl->fg_lfc && g_us > 0u && g_us <= 18000u &&
                        cur_avg > 0u && cur_avg < 20500u);
        uint64_t wait_limit_us = (lfc_idle || ctrl->fg_lfc) ? 0ull
                               : ((flip_rate == 1 || flip_rate == 3) ? 14000ull : 6000ull);
        for (;;) {
            c->flip_st_rc = poll_fst(get_fst, c->vo_handle, st);
            if (c->flip_st_rc != 0 || !prev_flip_ts || !get_time || !do_usleep)
                break;
            int cb_wait = (int)(st[7] & 0xffffffffu);
            if ((cb_wait == 0 || cb_wait == 1) && st[1] > prev_flip_ts)
                break;
            now = get_time();
            if (now <= wait_start || (now - wait_start) >= wait_limit_us)
                break;
            do_usleep(400u);
        }
        if (get_time)
            now = get_time();
        if (c->flip_st_rc == 0) {
            uint64_t base_real_ts = 0ull;
            for (i = 0; i < 8; i++)
                c->flip_st_raw[i] = st[i];
            int cur_buf = (int)(st[7] & 0xffffffffu);
            if (cur_buf == 2) {
                c->saw_buf2++;
            } else if (cur_buf == 0 || cur_buf == 1) {
                __atomic_store_n(&c->last_real_buf, (uint32_t)cur_buf, __ATOMIC_RELAXED);
                if (st[1] > prev_flip_ts) {
                    c->last_real_flip_ts = st[1];
                    base_real_ts = st[1];
                }
            }
            if (c->fg_buf_va && params) {
                const uint32_t *td = get_param_td(params, 5);
                uint32_t vw = 0u, vh = 0u, v_base = 0u;
                if (td) {
                    volatile uint32_t *vd = (volatile uint32_t *)(uintptr_t)(c->fg_buf_va + FG_SCRATCH_OFF + FG_VEL_TD_OFF);
                    copy8(vd, td);
                    v_base = td[0];
                    vw = (((td[2] & 0xfffu) << 2) | ((td[1] >> 30) & 3u)) + 1u;
                    vh = ((td[2] >> 14) & 0x3fffu) + 1u;
                }
                /* Auto-discover matching-dimension R32_FLOAT/D32_FLOAT Depth T# in params[0..7] */
                if (vw >= 640u && vh >= 360u) {
                    int k;
                    for (k = 0; k < 8; k++) {
                        if (k == 5) continue;
                        td = get_param_td(params, k);
                        if (!td) continue;
                        uint32_t dw = (((td[2] & 0xfffu) << 2) | ((td[1] >> 30) & 3u)) + 1u;
                        uint32_t dh = ((td[2] >> 14) & 0x3fffu) + 1u;
                        uint32_t fmt = (td[1] >> 20) & 0x1ffu;
                        /* GFX10 IMG_FORMAT_32_FLOAT == 0x16 (22) */
                        if (dw == vw && dh == vh && td[0] != v_base && fmt == 0x16u) {
                            volatile uint32_t *dd = (volatile uint32_t *)(uintptr_t)(c->fg_buf_va + FG_SCRATCH_OFF + FG_DEP_TD_OFF);
                            copy8(dd, td);
                            break;
                        }
                    }
                }
            }
            if ((s->flags & 4u) && !lfc_idle &&
                (__atomic_load_n(&c->reg_state, __ATOMIC_ACQUIRE) & FG_BUFFER_REGISTERED)) {
                /* Never dispatch FG on stale N-2 if N-1 hasn't landed on HDMI yet,
                 * and honor live pause/resume from ViceTuner Web UI (zero restart). */
                if (!__atomic_load_n(&c->pace_started, __ATOMIC_RELAXED) ||
                    ((base_real_ts != 0ull || ctrl->fg_lfc != 0u) && ctrl->fg_paused == 0u)) {
                    submit_fg_job(s, c, now, cur_buf, (int64_t)st[3], base_real_ts);
                } else if (ctrl->fg_paused == 0u) {
                    __atomic_fetch_add(&c->fg_skip_cnt, 1u, __ATOMIC_RELAXED);
                }
            }
        }
    }

    if (get_time) {
        now = get_time();
        pace_game_frame(s, c, &now);
        if (c->last_exec_us && now > c->last_exec_us) {
            uint32_t dt = (uint32_t)(now - c->last_exec_us);
            uint32_t prev_avg = __atomic_load_n(&c->avg_dt_us, __ATOMIC_RELAXED);
            uint32_t new_avg = prev_avg ? ((prev_avg * 7u + dt) >> 3) : dt;
            c->last_dt_us = dt;
            __atomic_store_n(&c->avg_dt_us, new_avg, __ATOMIC_RELAXED);
        }
        c->last_exec_us = now;
    }
    return (fn_upscaler_exec_t)(uintptr_t)(mode == 6u ? s->fn_taa2u_exec : s->fn_pssr_exec);
}

__attribute__((used, visibility("hidden")))
int32_t fg_hook_reg_bufs2(int32_t handle, int32_t set_idx, int32_t start_idx,
                          const void *bufs, int32_t num, const void *attr,
                          int32_t category, void *option) {
    const struct fg_rt_syms *s = fg_syms();
    struct fg_rt_ctx *c = fg_ctx();
    fn_reg_bufs2_t orig = (fn_reg_bufs2_t)(uintptr_t)s->fn_reg_bufs2;
    __atomic_fetch_or(&c->reg_state, 0x10u, __ATOMIC_RELAXED);

    if (set_idx == 0 && start_idx == 0 && num == 2 && bufs) {
        const uint64_t *b = (const uint64_t *)bufs;
        uint32_t registration = FG_BUFFER_REGISTERED;
        __atomic_fetch_and(&c->reg_state, ~(FG_BUFFER_REGISTERED | FG_BUFFER_SDR), __ATOMIC_ACQ_REL);
        __atomic_store_n(&c->vo_handle, handle, __ATOMIC_RELAXED);
        __atomic_store_n(&c->swap_bufs[0], b[0], __ATOMIC_RELEASE);
        __atomic_store_n(&c->swap_bufs[1], b[4], __ATOMIC_RELEASE); /* sizeof(SceVideoOutBuffers) == 32 bytes */
        /* Infer actual swapchain resolution from swap[0]/swap[1] stride (no attr deref):
         * 4K = ~31.9 MB (0x01fe0000), 1440p = ~14.2 MB, 1080p = ~8.0 MB */
        uint16_t inf_w = 3840u, inf_h = 2160u;
        if (b[0] && b[4]) {
            uint64_t mb = ((b[4] > b[0]) ? (b[4] - b[0]) : (b[0] - b[4])) >> 20;
            if (mb >= 4u && mb < 12u) {
                inf_w = 1920u;
                inf_h = 1080u;
            } else if (mb >= 12u && mb < 24u) {
                inf_w = 2560u;
                inf_h = 1440u;
            }
        }
        __atomic_store_n(&c->swap_w, inf_w, __ATOMIC_RELEASE);
        __atomic_store_n(&c->swap_h, inf_h, __ATOMIC_RELEASE);
        __atomic_fetch_or(&c->reg_state, 1u, __ATOMIC_RELAXED);

        if (c->fg_buf_va) {
            registration |= FG_BUFFER_REREGISTERED;
        } else if ((s->flags & 1u) && s->fn_alloc_dmem && s->fn_map_dmem && s->fn_dmem_size) {
            int64_t phys = 0;
            void *va = 0;
            uint64_t dmem_sz = ((fn_dmem_size_t)(uintptr_t)s->fn_dmem_size)();
            uint64_t buf_sz = 0x02000000ull; /* 32 MB (>= 0x01fe0000 4K stride) */
            fn_alloc_dmem_t alloc_dmem = (fn_alloc_dmem_t)(uintptr_t)s->fn_alloc_dmem;
            fn_map_dmem_t map_dmem = (fn_map_dmem_t)(uintptr_t)s->fn_map_dmem;

            c->fg_alloc_rc = alloc_dmem(0, (int64_t)dmem_sz, buf_sz, 0x200000ull, 3, &phys);
            if (c->fg_alloc_rc == 0) {
                __atomic_fetch_or(&c->reg_state, 2u, __ATOMIC_RELAXED);
                /* prot 0x33 = CPU_RW | GPU_RW */
                c->fg_map_rc = map_dmem(&va, buf_sz, 0x33, 0, phys, 0x200000ull);
                if (c->fg_map_rc == 0 && va) {
                    __atomic_fetch_or(&c->reg_state, 4u, __ATOMIC_RELAXED);
                    c->fg_buf_phys = (uint64_t)phys;
                    c->fg_buf_va = (uint64_t)(uintptr_t)va;
                }
            }
        }

        /* A later game registration replaces the display buffer list. Keep
         * buffer 2 in that list, reusing its existing allocation. */
        if (c->fg_buf_va) {
            uint64_t bufs3[12];
            int32_t rc;
            int i;
            for (i = 0; i < 12; i++)
                bufs3[i] = (i < 8) ? b[i] : 0ull;
            bufs3[8] = c->fg_buf_va;
            rc = orig(handle, set_idx, start_idx, bufs3, 3, attr, category, option);
            c->fg_buf_rc = rc;
            if (rc >= 0) {
                __atomic_fetch_or(&c->reg_state, registration, __ATOMIC_RELEASE);
                return rc;
            }
        }
    }

    return orig(handle, set_idx, start_idx, bufs, num, attr, category, option);
}

__attribute__((used, visibility("hidden")))
int32_t fg_hook_submit_flip(int32_t handle, int32_t buf_idx, int32_t flip_mode, int64_t flip_arg) {
    const struct fg_rt_syms *s = fg_syms();
    fg_ctx()->flip_count++;
    return ((fn_submit_flip_t)(uintptr_t)s->fn_submit_flip)(handle, buf_idx, flip_mode, flip_arg);
}

__attribute__((used, visibility("hidden")))
int32_t fg_hook_set_flip_rate(int32_t handle, int32_t rate) {
    const struct fg_rt_syms *s = fg_syms();
    struct fg_rt_ctx *c = fg_ctx();
    __atomic_store_n(&c->game_flip_rate, rate, __ATOMIC_RELAXED);
    if ((s->flags & 4u) &&
        (__atomic_load_n(&c->reg_state, __ATOMIC_ACQUIRE) & FG_BUFFER_REGISTERED) &&
        __atomic_load_n(&c->pace_started, __ATOMIC_ACQUIRE) &&
        c->pace_thr_rc == 0 && rate > 0)
        rate = 0; /* unlock VideoOut to 120 Hz / VRR so 80 Hz FG flips fit */
    else if (rate > 2)
        rate = 1; /* avoid SetFlipRate(3) boot crash on some 120 Hz displays; pace_game_frame holds 30 FPS */
    return ((fn_set_flip_rate_t)(uintptr_t)s->fn_set_flip_rate)(handle, rate);
}

__attribute__((used, visibility("hidden")))
uint64_t fg_hook_agc_setflip(uint64_t dcb, uint64_t handle, uint64_t buf_idx,
                             uint64_t mode, uint64_t arg, uint64_t f) {
    const struct fg_rt_syms *s = fg_syms();
    struct fg_rt_ctx *c = fg_ctx();
    __atomic_fetch_add(&c->flip_count, 1u, __ATOMIC_RELAXED);
    c->last_buf_idx = (uint32_t)buf_idx;
    c->last_flip_mode = (uint32_t)mode;
    __atomic_fetch_or(&c->buf_idx_mask, 1u << ((uint32_t)buf_idx & 7u), __ATOMIC_RELAXED);
    return ((fn_agc_setflip_t)(uintptr_t)s->fn_agc_setflip)(dcb, handle, buf_idx, mode, arg, f);
}

__attribute__((used, visibility("hidden")))
void *fg_hook_taa2u_exec(void *out, void *ctx, void *params) {
    return record_upscaler_frame(6u, params)(out, ctx, params);
}

__attribute__((used, visibility("hidden")))
void *fg_hook_pssr_exec(void *out, void *ctx, void *params) {
    return record_upscaler_frame(5u, params)(out, ctx, params);
}
