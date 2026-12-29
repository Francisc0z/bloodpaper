#ifndef BP_BRIDGE_H
#define BP_BRIDGE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct BpMonitorInfo {
    uint32_t index;
    int32_t x;
    int32_t y;
    int32_t width;
    int32_t height;
    uint32_t refresh_hz;
    uint8_t is_primary;
    uint8_t _pad[3];
} BpMonitorInfo;

typedef struct BpPowerState {
    uint8_t on_battery;
    uint8_t battery_pct;
    uint8_t battery_saver;
    uint8_t _pad;
} BpPowerState;

typedef struct BpForegroundInfo {
    int32_t monitor_index;
    uint32_t pid;
    uint32_t exe_name_len;
    uint8_t is_fullscreen;
    uint8_t is_maximized;
    uint8_t is_desktop;
    uint8_t _pad;
} BpForegroundInfo;

typedef struct BpMemoryStats {
    uint64_t working_set_bytes;
    uint64_t private_bytes;
} BpMemoryStats;

int32_t bp_init(void);
void bp_shutdown(void);

uint32_t bp_enum_monitors(BpMonitorInfo *out, uint32_t max_count);

uint64_t bp_create_surface(uint32_t monitor_idx, int32_t x, int32_t y, int32_t w, int32_t h);
void bp_destroy_surface(uint64_t handle);

int32_t bp_load_video(uint64_t handle, const uint8_t *utf8_path, size_t path_len, uint8_t loop_video, float volume);
int32_t bp_set_paused(uint64_t handle, uint8_t paused);
int32_t bp_set_volume(uint64_t handle, float volume);
int32_t bp_set_rate(uint64_t handle, float rate);
int32_t bp_tick_surface(uint64_t handle);

int32_t bp_query_power(BpPowerState *out);
int32_t bp_query_foreground(BpForegroundInfo *out, uint8_t *exe_buf, size_t exe_buf_cap);
int32_t bp_trim_working_set(void);
int32_t bp_query_memory(BpMemoryStats *out);
void bp_sleep_ms(uint32_t ms);

#ifdef __cplusplus
}
#endif

#endif // BP_BRIDGE_H
