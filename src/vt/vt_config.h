/* vt_config.h -- ViceTuner persistent configuration & JSON serialization. */
#ifndef VT_CONFIG_H
#define VT_CONFIG_H

#include <stddef.h>
#include <stdint.h>

#define VT_VERSION      "2.0.0"
#define VT_DATA_DIR     "/data/vicetuner"
#define VT_CONFIG_PATH  "/data/vicetuner/config.txt"
#define VT_LEGACY_PATH  "/data/gtavi-unlockfps/fps.txt"
#define VT_LOG_PATH     "/data/vicetuner/vicetuner.log"
#define VT_DEFAULT_PORT 6160u

struct vt_config {
    /* Core UnlockFPS / FrameGen boot & live settings */
    uint32_t fps;             /* 30..120 (default 60) */
    uint32_t res_pct;         /* 0 = stock, 25..100 (default 50) */
    uint32_t refresh_hz;      /* 0 = auto, 60, or 120 */
    uint32_t output_res;      /* 0 = stock 4K, 1440, 1080 */
    uint32_t pro_highres;     /* 0/1 */
    uint32_t base_highres;    /* 0/1 */
    uint32_t pro_rt_half;     /* 0/1 */
    uint32_t pro_taa2u;       /* 0/1 */
    uint32_t low_shadows;     /* 0..3 */
    uint32_t low_reflections; /* 0/1 */
    uint32_t low_volumetric;  /* 0/1 */
    uint32_t lod_scale;       /* 0 = stock, 25..150 */
    uint32_t low_bvh;         /* 0/1 */
    uint32_t motion_blur;     /* 0/1 (default 1) */
    uint32_t close_fix;       /* 0/1 (default 1) */
    uint32_t weather_fix;     /* 0=off, 1=auto(chapter), 2=winter, 3=spring, 4=summer, 5=autumn */
    uint32_t fg;              /* 0 = off, 1 = FrameGen, 2 = VRR LFC (frame doubling) */

    /* ViceTuner Web UI & live tuner settings */
    uint32_t web_port;        /* 1024..65535 (default 6160) */
    uint32_t preset;          /* 0..15 (default 0 = Stock) */
    uint32_t auto_fps;        /* 0 = off, 40 or 60 = dynamic LOD target */
    uint32_t drs;             /* 0 = off, 30/40/60 = Dynamic Resolution target */
};

void vt_config_defaults(struct vt_config *cfg);
void vt_config_clamp(struct vt_config *cfg);
int  vt_config_load(struct vt_config *cfg, const char *path);
int  vt_config_save(const struct vt_config *cfg, const char *path);
int  vt_config_set_kv(struct vt_config *cfg, const char *key, const char *val);
int  vt_config_to_json(const struct vt_config *cfg, char *buf, size_t cap);

#endif /* VT_CONFIG_H */
