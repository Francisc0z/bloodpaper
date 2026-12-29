// Linux/POSIX build stub for BloodPaper FFI symbols.
// Allows `blood check`, `blood lint`, `blood test`, and `blood build` on Linux hosts
// while targeting Windows 10/11 for production deployment.

#define _POSIX_C_SOURCE 200809L

#include "bp_bridge.h"

#include <string.h>
#include <time.h>

static uint64_t g_next_handle = 1;

int32_t bp_init(void) {
    return 0;
}

void bp_shutdown(void) {
}

uint32_t bp_enum_monitors(BpMonitorInfo *out, uint32_t max_count) {
    if (!out || max_count == 0) return 0;
    out[0].index = 0;
    out[0].x = 0;
    out[0].y = 0;
    out[0].width = 1920;
    out[0].height = 1080;
    out[0].refresh_hz = 60;
    out[0].is_primary = 1;
    return 1;
}

uint64_t bp_create_surface(uint32_t monitor_idx, int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)monitor_idx;
    (void)x;
    (void)y;
    (void)w;
    (void)h;
    return g_next_handle++;
}

void bp_destroy_surface(uint64_t handle) {
    (void)handle;
}

int32_t bp_load_video(uint64_t handle, const uint8_t *utf8_path, size_t path_len, uint8_t loop_video, float volume) {
    (void)handle;
    (void)utf8_path;
    (void)path_len;
    (void)loop_video;
    (void)volume;
    return 0;
}

int32_t bp_set_paused(uint64_t handle, uint8_t paused) {
    (void)handle;
    (void)paused;
    return 0;
}

int32_t bp_set_volume(uint64_t handle, float volume) {
    (void)handle;
    (void)volume;
    return 0;
}

int32_t bp_set_rate(uint64_t handle, float rate) {
    (void)handle;
    (void)rate;
    return 0;
}

int32_t bp_tick_surface(uint64_t handle) {
    (void)handle;
    return 0;
}

int32_t bp_query_power(BpPowerState *out) {
    if (!out) return -1;
    out->on_battery = 0;
    out->battery_pct = 100;
    out->battery_saver = 0;
    out->_pad = 0;
    return 0;
}

int32_t bp_query_foreground(BpForegroundInfo *out, uint8_t *exe_buf, size_t exe_buf_cap) {
    (void)exe_buf;
    (void)exe_buf_cap;
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    out->monitor_index = -1;
    out->is_desktop = 1;
    return 0;
}

int32_t bp_trim_working_set(void) {
    return 0;
}

int32_t bp_query_memory(BpMemoryStats *out) {
    if (!out) return -1;
    out->working_set_bytes = 8u * 1024u * 1024u;
    out->private_bytes = 4u * 1024u * 1024u;
    return 0;
}

void bp_sleep_ms(uint32_t ms) {
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)((ms % 1000u) * 1000000u);
    nanosleep(&ts, NULL);
}
