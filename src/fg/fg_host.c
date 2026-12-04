/* fg_host.c -- Host-side Frame Generation runtime installer & telemetry dumper. */
#include "fg_host.h"
#include "fg_runtime.h"
#include "patch_data.h"
#include "proc_io.h"
#include "vt_bridge.h"

#include <signal.h>
#include <string.h>
#include <unistd.h>

#ifndef HOST_TEST
#include <ps5/kernel.h>
#include "fg_runtime_blob.h"
#include "fg_shader_blob.h"

static uint32_t g_fg_cave_rva = 0u;

static int patch_fg_blob_cave_rva(uint8_t *blob, size_t len, uint32_t cave_rva) {
    uint8_t pat[4], rep[4];
    size_t i;
    int patched = 0;

    put32le(pat, FG_RT_CAVE_MAGIC);
    put32le(rep, cave_rva);
    for (i = 0; i + 4u <= len; i++) {
        if (!memcmp(blob + i, pat, 4u)) {
            memcpy(blob + i, rep, 4u);
            patched++;
            i += 3u;
        }
    }
    return patched;
}

static int find_clean_fg_cave(uint32_t pid, uint64_t base, size_t blob_sz, uint32_t *out_rva) {
    uint8_t tail[FG_RT_CAVE_END_RVA - FG_RT_CAVE_MIN_RVA];
    size_t tail_sz = sizeof(tail);
    size_t off;

    if (blob_sz > tail_sz)
        return 0;
    if (proc_read(pid, base + FG_RT_CAVE_MIN_RVA, tail, (uint32_t)tail_sz))
        return 0;

    /* Scan from top of the 16 KB .text tail downwards in 64-byte steps so we stay clear
     * of low-end caves (0x8f69300..0x8f69800) used by force120hz and XML patchers. */
    off = (tail_sz - blob_sz) & ~(size_t)0x3fu;
    for (;;) {
        size_t j;
        int clean = 1;
        for (j = 0; j < blob_sz; j++) {
            uint8_t b = tail[off + j];
            if (b != 0x00 && b != 0x90 && b != 0xcc) {
                clean = 0;
                break;
            }
        }
        if (clean) {
            *out_rva = FG_RT_CAVE_MIN_RVA + (uint32_t)off;
            return 1;
        }
        if (off < 0x40u)
            break;
        off -= 0x40u;
    }
    return 0;
}

int install_fg_runtime(uint32_t pid, uint64_t base, int *frozen, int *already, uint32_t output_res) {
    struct fg_rt_syms syms;
    struct fg_rt_ctx zero_ctx;
    uint8_t cur_syms[sizeof(syms)];
    uint8_t blob[sizeof(FG_RUNTIME_BLOB)];
    uint8_t cur_blob[sizeof(FG_RUNTIME_BLOB)];
    uint32_t vo_h = 0, kern_h = 0;
    uint32_t cave_rva = 0u;
    uint64_t cave_va = 0, hook_reg = 0, hook_flip = 0;
    uint64_t cur_reg = 0, cur_flip = 0, cur_agc_flip = 0, rb = 0;
    unsigned tries;
    int unfreezed = 0, sym_st;
    uint32_t out_w = (output_res == 1440u) ? 2560u : ((output_res == 1080u) ? 1920u : 3840u);
    uint32_t out_h = (output_res == 1440u) ? 1440u : ((output_res == 1080u) ? 1080u : 2160u);

    g_fg_cave_rva = 0u;
    memset(&syms, 0, sizeof(syms));
    syms.magic = FG_CTX_MAGIC;
    syms.flags = 15u; /* bit0: buf2, bit1: dma, bit2: pace, bit3: RDNA2 CS blend */
    syms.base = base;
    syms.fn_taa2u_exec = base + TAA2U_EXEC_RVA;
    syms.fn_pssr_exec = base + PSSR_EXEC_RVA;
    syms.out_w = out_w;
    syms.out_h = out_h;
    syms.inv_out_w_bits = float_bits(1.0f / (float)out_w);
    syms.inv_out_h_bits = float_bits(1.0f / (float)out_h);
    syms.half_out_w_bits = float_bits(0.5f * (float)out_w);
    syms.half_out_h_bits = float_bits(0.5f * (float)out_h);

    for (tries = 0; tries < FORCE120_SYM_TRIES; tries++) {
        vo_h = 0;
        if (kernel_dynlib_handle((pid_t)pid, "libSceVideoOut.sprx", &vo_h) == 0 && vo_h != 0) {
            syms.fn_reg_bufs2 = (uint64_t)kernel_dynlib_dlsym((pid_t)pid, vo_h, "sceVideoOutRegisterBuffers2");
            syms.fn_submit_flip = (uint64_t)kernel_dynlib_dlsym((pid_t)pid, vo_h, "sceVideoOutSubmitFlip");
            syms.fn_get_flip_st = (uint64_t)kernel_dynlib_dlsym((pid_t)pid, vo_h, "sceVideoOutGetFlipStatus");
            syms.fn_set_flip_rate = (uint64_t)kernel_dynlib_dlsym((pid_t)pid, vo_h, "sceVideoOutSetFlipRate");
            if (syms.fn_reg_bufs2 && syms.fn_submit_flip &&
                !proc_read(pid, base + VO_REG_BUFS2_GOT_RVA, (uint8_t *)&cur_reg, 8) &&
                cur_reg != 0)
                break;
        }
        if (*frozen) {
            kill((pid_t)pid, SIGCONT);
            *frozen = 0;
            unfreezed = 1;
        }
        if (kill((pid_t)pid, 0) != 0)
            return 0;
        usleep(FORCE120_SYM_USEC);
    }

    if (!syms.fn_reg_bufs2 || !syms.fn_submit_flip) {
        logmsg("WARN", "fg_rt: libSceVideoOut symbols not ready");
        return 0;
    }
    if (unfreezed && kill((pid_t)pid, SIGSTOP) == 0)
        *frozen = 1;

    proc_read(pid, base + VO_SUBMIT_FLIP_GOT_RVA, (uint8_t *)&cur_flip, 8);
    if (cur_reg >= base + FG_RT_CAVE_MIN_RVA && cur_reg < base + FG_RT_CAVE_END_RVA &&
        cur_flip == cur_reg + FG_ENTRY_SUBMIT_FLIP) {
        g_fg_cave_rva = (uint32_t)(cur_reg - base);
        logmsg("OK", "fg_rt: already hooked at 0x%llx (cave 0x%x)",
               (unsigned long long)cur_reg, g_fg_cave_rva);
        *already = 1;
        return 1;
    }

    if (kernel_dynlib_handle((pid_t)pid, "libkernel.sprx", &kern_h) == 0 && kern_h != 0) {
        syms.fn_alloc_dmem = (uint64_t)kernel_dynlib_dlsym((pid_t)pid, kern_h, "sceKernelAllocateDirectMemory");
        syms.fn_map_dmem = (uint64_t)kernel_dynlib_dlsym((pid_t)pid, kern_h, "sceKernelMapDirectMemory");
        syms.fn_dmem_size = (uint64_t)kernel_dynlib_dlsym((pid_t)pid, kern_h, "sceKernelGetDirectMemorySize");
        syms.fn_proc_time_us = (uint64_t)kernel_dynlib_dlsym((pid_t)pid, kern_h, "sceKernelGetProcessTime");
        syms.fn_pth_create = (uint64_t)kernel_dynlib_dlsym((pid_t)pid, kern_h, "scePthreadCreate");
        syms.fn_usleep = (uint64_t)kernel_dynlib_dlsym((pid_t)pid, kern_h, "sceKernelUsleep");
        memcpy(syms.thr_name, "fg_pace", 8);
    }
    proc_read(pid, base + AGC_COMPUTE_GOT_RVA, (uint8_t *)&syms.fn_agc_compute, 8);
    if (!proc_read(pid, base + AGC_SETFLIP_GOT_RVA, (uint8_t *)&cur_agc_flip, 8) &&
        cur_agc_flip != 0 &&
        !(cur_agc_flip >= base && cur_agc_flip < base + 0xe7c8000ull)) {
        syms.fn_agc_setflip = cur_agc_flip;
    }
    {
#include "fg_shader_blob.h"
        if (sizeof(FG_SHADER_BLOB) <= sizeof(syms.shader_code)) {
            syms.shader_size = (uint32_t)sizeof(FG_SHADER_BLOB);
            memcpy(syms.shader_code, FG_SHADER_BLOB, sizeof(FG_SHADER_BLOB));
            logmsg("OK", "fg_rt: loaded PS5 Oberon gfx1013 MCFG shader (%u B, %ux%u)",
                   (unsigned)syms.shader_size, out_w, out_h);
        }
    }
    logmsg("INFO", "fg_rt: syms alloc=0x%llx map=0x%llx dsz=0x%llx time=0x%llx agc=0x%llx blob=%u B",
           (unsigned long long)syms.fn_alloc_dmem, (unsigned long long)syms.fn_map_dmem,
           (unsigned long long)syms.fn_dmem_size, (unsigned long long)syms.fn_proc_time_us,
           (unsigned long long)syms.fn_agc_compute, (unsigned)sizeof(FG_RUNTIME_BLOB));

    if (proc_read(pid, base + FG_RT_SYMS_RVA, cur_syms, (uint32_t)sizeof(cur_syms))) {
        logmsg("WARN", "fg_rt: could not read RELRO padding at 0x%x", FG_RT_SYMS_RVA);
        return 0;
    }
    sym_st = region_clean_or_matches(cur_syms, (const uint8_t *)&syms, sizeof(syms));
    if (sym_st < 0) {
        logmsg("WARN", "fg_rt: RELRO padding at 0x%x is not clean", FG_RT_SYMS_RVA);
        return 0;
    }

    if (!find_clean_fg_cave(pid, base, sizeof(blob), &cave_rva)) {
        logmsg("WARN", "fg_rt: no clean .text cave found in 0x%x..0x%x for %u B blob",
               FG_RT_CAVE_MIN_RVA, FG_RT_CAVE_END_RVA, (unsigned)sizeof(blob));
        return 0;
    }

    memcpy(blob, FG_RUNTIME_BLOB, sizeof(blob));
    if (patch_fg_blob_cave_rva(blob, sizeof(blob), cave_rva) <= 0) {
        logmsg("WARN", "fg_rt: failed to relocate blob for cave 0x%x", cave_rva);
        return 0;
    }

    cave_va = base + cave_rva;
    hook_reg = cave_va + FG_ENTRY_REG_BUFS2;
    hook_flip = cave_va + FG_ENTRY_SUBMIT_FLIP;
    logmsg("OK", "fg_rt: selected clean .text cave 0x%x (%u B)", cave_rva, (unsigned)sizeof(blob));

    if (sym_st == 0) {
        if (proc_write(pid, base + FG_RT_SYMS_RVA, (const uint8_t *)&syms, (uint32_t)sizeof(syms)) ||
            proc_read(pid, base + FG_RT_SYMS_RVA, cur_syms, (uint32_t)sizeof(cur_syms)) ||
            memcmp(cur_syms, &syms, sizeof(syms))) {
            logmsg("WARN", "fg_rt: RELRO syms write failed");
            return 0;
        }
    }
    memset(&zero_ctx, 0, sizeof(zero_ctx));
    proc_write(pid, base + FG_RT_CTX_RVA, (const uint8_t *)&zero_ctx, (uint32_t)sizeof(zero_ctx));

    if (proc_write(pid, cave_va, blob, (uint32_t)sizeof(blob)) ||
        proc_read(pid, cave_va, cur_blob, (uint32_t)sizeof(cur_blob)) ||
        memcmp(cur_blob, blob, sizeof(blob))) {
        logmsg("WARN", "fg_rt: blob write failed at 0x%x", cave_rva);
        return 0;
    }

    if (cur_reg == syms.fn_reg_bufs2) {
        if (proc_write(pid, base + VO_REG_BUFS2_GOT_RVA, (const uint8_t *)&hook_reg, 8) ||
            proc_read(pid, base + VO_REG_BUFS2_GOT_RVA, (uint8_t *)&rb, 8) || rb != hook_reg) {
            logmsg("WARN", "fg_rt: RegisterBuffers2 GOT hook failed");
            return 0;
        }
        logmsg("OK", "fg_rt: hooked RegisterBuffers2 -> 0x%llx", (unsigned long long)hook_reg);
    } else {
        logmsg("WARN", "fg_rt: RegisterBuffers2 GOT mismatch (0x%llx != 0x%llx)",
               (unsigned long long)cur_reg, (unsigned long long)syms.fn_reg_bufs2);
    }

    if (cur_flip == syms.fn_submit_flip) {
        if (proc_write(pid, base + VO_SUBMIT_FLIP_GOT_RVA, (const uint8_t *)&hook_flip, 8) ||
            proc_read(pid, base + VO_SUBMIT_FLIP_GOT_RVA, (uint8_t *)&rb, 8) || rb != hook_flip) {
            logmsg("WARN", "fg_rt: SubmitFlip GOT hook failed");
            return 0;
        }
        logmsg("OK", "fg_rt: hooked SubmitFlip -> 0x%llx", (unsigned long long)hook_flip);
    } else {
        logmsg("WARN", "fg_rt: SubmitFlip GOT mismatch (0x%llx != 0x%llx)",
               (unsigned long long)cur_flip, (unsigned long long)syms.fn_submit_flip);
    }

    if (syms.fn_set_flip_rate) {
        uint64_t cur_sfr = 0;
        uint64_t hook_sfr = cave_va + FG_ENTRY_SET_FLIP_RATE;
        if (!proc_read(pid, base + VO_SET_FLIP_RATE_GOT_RVA, (uint8_t *)&cur_sfr, 8) &&
            cur_sfr == syms.fn_set_flip_rate &&
            !proc_write(pid, base + VO_SET_FLIP_RATE_GOT_RVA, (const uint8_t *)&hook_sfr, 8) &&
            !proc_read(pid, base + VO_SET_FLIP_RATE_GOT_RVA, (uint8_t *)&rb, 8) && rb == hook_sfr)
            logmsg("OK", "fg_rt: hooked SetFlipRate -> 0x%llx", (unsigned long long)hook_sfr);
    }

    if (syms.fn_agc_setflip) {
        uint64_t hook_agc_flip = cave_va + FG_ENTRY_AGC_SETFLIP;
        if (!proc_write(pid, base + AGC_SETFLIP_GOT_RVA, (const uint8_t *)&hook_agc_flip, 8) &&
            !proc_read(pid, base + AGC_SETFLIP_GOT_RVA, (uint8_t *)&rb, 8) && rb == hook_agc_flip) {
            logmsg("OK", "fg_rt: hooked sceAgcDcbSetFlip -> 0x%llx (orig=0x%llx)",
                   (unsigned long long)hook_agc_flip, (unsigned long long)syms.fn_agc_setflip);
        } else {
            logmsg("WARN", "fg_rt: sceAgcDcbSetFlip GOT hook failed");
        }
    } else {
        logmsg("WARN", "fg_rt: sceAgcDcbSetFlip GOT slot empty or unexpected (0x%llx)",
               (unsigned long long)cur_agc_flip);
    }

    g_fg_cave_rva = cave_rva;
    return 1;
}

void hook_fg_rt_upscalers(uint32_t pid, uint64_t base) {
    uint64_t cave_va = base + g_fg_cave_rva;
    uint64_t hook_taa = cave_va + FG_ENTRY_TAA2U_EXEC;
    uint64_t hook_pssr = cave_va + FG_ENTRY_PSSR_EXEC;
    uint64_t cur_taa = 0, cur_pssr = 0, rb = 0;
    unsigned t;

    if (!g_fg_cave_rva)
        return;

    for (t = 0; t < FG_RT_REL_TRIES; t++) {
        if (kill((pid_t)pid, 0) != 0)
            return;
        if (!proc_read(pid, base + TAA2U_EXEC_VTABLE_RVA, (uint8_t *)&cur_taa, 8) &&
            !proc_read(pid, base + PSSR_EXEC_VTABLE_RVA, (uint8_t *)&cur_pssr, 8) &&
            cur_taa != 0 && cur_pssr != 0)
            break;
        usleep(FG_RT_REL_USEC);
    }

    if (cur_taa == base + TAA2U_EXEC_RVA &&
        !proc_write(pid, base + TAA2U_EXEC_VTABLE_RVA, (const uint8_t *)&hook_taa, 8) &&
        !proc_read(pid, base + TAA2U_EXEC_VTABLE_RVA, (uint8_t *)&rb, 8) && rb == hook_taa)
        logmsg("OK", "fg_rt: hooked TAA2U::Execute -> 0x%llx", (unsigned long long)hook_taa);

    if (cur_pssr == base + PSSR_EXEC_RVA &&
        !proc_write(pid, base + PSSR_EXEC_VTABLE_RVA, (const uint8_t *)&hook_pssr, 8) &&
        !proc_read(pid, base + PSSR_EXEC_VTABLE_RVA, (uint8_t *)&rb, 8) && rb == hook_pssr)
        logmsg("OK", "fg_rt: hooked PSSR::Execute -> 0x%llx", (unsigned long long)hook_pssr);
}

void wait_and_dump_fg_runtime(uint32_t pid, uint64_t base, uint32_t weather_fix) {
    struct fg_rt_ctx ctx;
    unsigned t;
    int exited = 0;

    memset(&ctx, 0, sizeof(ctx));
    for (t = 0; t < FG_RT_WAIT_TRIES * 2u; t++) {
        if (kill((pid_t)pid, 0) != 0) {
            exited = 1;
            break;
        }
        if (!proc_read(pid, base + FG_RT_CTX_RVA, (uint8_t *)&ctx, (uint32_t)sizeof(ctx)) &&
            ctx.exec_count >= 920u)
            break;
        /* Keep Web UI responsive during the 60s FG telemetry warmup */
        vt_bridge_poll((int)(FG_RT_WAIT_USEC / 1000u));
    }

    if (exited)
        logmsg("WARN", "fg_rt: game exited during wait (last snapshot below)");

    logmsg("OK", "fg_rt: cave=0x%x flips=%u execs=%u mode=%u (%s) dt=%u us avg=%u us buf_mask=0x%x",
           g_fg_cave_rva, ctx.flip_count, ctx.exec_count, ctx.exec_mode,
           ctx.exec_mode == 6u ? "TAA2U" : (ctx.exec_mode == 5u ? "PSSR" : "?"),
           ctx.last_dt_us, ctx.avg_dt_us, ctx.buf_idx_mask);
    logmsg("INFO", "fg_rt: vo_handle=%d swap[0]=0x%llx swap[1]=0x%llx reg_state=0x%x",
           ctx.vo_handle, (unsigned long long)ctx.swap_bufs[0],
           (unsigned long long)ctx.swap_bufs[1], ctx.reg_state);
    logmsg("OK", "fg_rt: buf[2] alloc_rc=0x%x map_rc=0x%x reg_rc=0x%x va=0x%llx phys=0x%llx",
           (unsigned)ctx.fg_alloc_rc, (unsigned)ctx.fg_map_rc, (unsigned)ctx.fg_buf_rc,
           (unsigned long long)ctx.fg_buf_va, (unsigned long long)ctx.fg_buf_phys);
    logmsg("INFO", "fg_rt: flip_st_rc=0x%x count=%llu proc_t=%llu flipArg=%lld curBuf=%d qNum=%d",
           (unsigned)ctx.flip_st_rc,
           (unsigned long long)ctx.flip_st_raw[0],
           (unsigned long long)ctx.flip_st_raw[1],
           (long long)ctx.flip_st_raw[3],
           (int)(ctx.flip_st_raw[7] & 0xffffffffu),
           (int)(ctx.flip_st_raw[6] & 0xffffffffu));
    logmsg("OK", "fg_rt: rate=%d flip_rc=0x%x saw_buf2=%u pace thr_rc=0x%x gpu_rc=0x%x fg_flips=%u skips=%u seq=%u/%u",
           ctx.game_flip_rate, (unsigned)ctx.test_flip_rc, ctx.saw_buf2,
           (unsigned)ctx.pace_thr_rc, (unsigned)ctx.gpu_rc1,
           ctx.fg_flip_cnt, ctx.fg_skip_cnt, ctx.gpu_done_seq, ctx.pending_seq);
    if (ctx.fg_buf_va) {
        uint32_t vel_td[8];
        memset(vel_td, 0, sizeof(vel_td));
        if (!proc_read(pid, ctx.fg_buf_va + FG_SCRATCH_OFF + FG_VEL_TD_OFF, (uint8_t *)vel_td, (uint32_t)sizeof(vel_td))) {
            uint32_t vw = vel_td[0] ? ((((vel_td[2] & 0xfffu) << 2) | ((vel_td[1] >> 30) & 3u)) + 1u) : 0u;
            uint32_t vh = vel_td[0] ? (((vel_td[2] >> 14) & 0x3fffu) + 1u) : 0u;
            logmsg("OK", "fg_rt: T# vel @+0x01fe0180 (%ux%u) swap=%ux%u (%s): %08x %08x %08x %08x %08x %08x %08x %08x",
                   vw, vh, (unsigned)(ctx.swap_w ? ctx.swap_w : 3840u), (unsigned)(ctx.swap_h ? ctx.swap_h : 2160u),
                   (ctx.reg_state & FG_BUFFER_SDR) ? "SDR" : "HDR",
                   vel_td[0], vel_td[1], vel_td[2], vel_td[3],
                   vel_td[4], vel_td[5], vel_td[6], vel_td[7]);
        }
        uint32_t dep_td[8];
        memset(dep_td, 0, sizeof(dep_td));
        if (!proc_read(pid, ctx.fg_buf_va + FG_SCRATCH_OFF + FG_DEP_TD_OFF, (uint8_t *)dep_td, (uint32_t)sizeof(dep_td)) &&
            dep_td[0] != 0u) {
            uint32_t dw = (((dep_td[2] & 0xfffu) << 2) | ((dep_td[1] >> 30) & 3u)) + 1u;
            uint32_t dh = ((dep_td[2] >> 14) & 0x3fffu) + 1u;
            logmsg("OK", "fg_rt: T# depth @+0x01fe01a0 (%ux%u): %08x %08x %08x %08x",
                   dw, dh, dep_td[0], dep_td[1], dep_td[2], dep_td[3]);
        }
        if (ctx.swap_bufs[0] && ctx.swap_bufs[1]) {
            uint64_t mid_off = (ctx.swap_w == 1920u) ? 0x00200000ull :
                               (ctx.swap_w == 2560u) ? 0x00400000ull : 0x00a00000ull;
            uint32_t s0[16], s1[16], b2[16];
            if (!proc_read(pid, ctx.swap_bufs[0] + mid_off, (uint8_t *)s0, sizeof(s0)) &&
                !proc_read(pid, ctx.swap_bufs[1] + mid_off, (uint8_t *)s1, sizeof(s1)) &&
                !proc_read(pid, ctx.fg_buf_va    + mid_off, (uint8_t *)b2, sizeof(b2))) {
                int nz = 0, eq0 = 0, eq1 = 0, s01 = 0, k;
                for (k = 0; k < 16; k++) {
                    if (b2[k] != 0u) nz++;
                    if (b2[k] == s0[k]) eq0++;
                    if (b2[k] == s1[k]) eq1++;
                    if (s0[k] == s1[k]) s01++;
                }
                logmsg("INFO", "fg_rt: mid_px nz=%d/16 eq0=%d eq1=%d s01=%d s0=%08x,%08x s1=%08x,%08x b2=%08x,%08x",
                       nz, eq0, eq1, s01, s0[0], s0[1], s1[0], s1[1], b2[0], b2[1]);
            }
        }
        {
            float dbg[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
            if (!proc_read(pid, ctx.fg_buf_va + FG_SCRATCH_OFF + FG_DESC0_OFF + 0xd0ull,
                           (uint8_t *)dbg, sizeof(dbg))) {
                logmsg("INFO", "fg_rt: dbg_mid(1600,1000) raw_mv=(%.2f,%.2f) diff_p=%.3f conf=%.2f",
                       (double)dbg[0], (double)dbg[1], (double)dbg[2], (double)dbg[3]);
            }
        }
    }
    if (weather_fix) {
        int32_t w[28];
        memset(w, 0, sizeof(w));
        if (!proc_read(pid, base + FG_WEATHER_STATE_RVA, (uint8_t *)w, (uint32_t)sizeof(w))) {
            float interp = 0.0f, t_interp = 0.0f, t_dur = 0.0f, t_el = 0.0f;
            memcpy(&interp, &w[2], 4);
            memcpy(&t_interp, &w[24], 4);
            memcpy(&t_dur, &w[25], 4);
            memcpy(&t_el, &w[26], 4);
            logmsg("INFO", "weather_fix: prev=%d next=%d interp=%.2f force=%d ovr=%d cyc=%d->%d t=%.2f (%.1f/%.1fs)",
                   w[0], w[1], (double)interp, w[3], w[5], w[22], w[23],
                   (double)t_interp, (double)t_el, (double)t_dur);
        }
    }
}

#else
int install_fg_runtime(uint32_t pid, uint64_t base, int *frozen, int *already, uint32_t output_res) {
    (void)pid; (void)base; (void)frozen; (void)already; (void)output_res; return 0;
}
void hook_fg_rt_upscalers(uint32_t pid, uint64_t base) { (void)pid; (void)base; }
void wait_and_dump_fg_runtime(uint32_t pid, uint64_t base, uint32_t weather_fix) {
    (void)pid; (void)base; (void)weather_fix;
}
#endif
