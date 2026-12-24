// Isolated C ABI exported by Frameworks/libios5s.dylib (Purplish-based A7/arm64 iOS 7.0.1-12.5.8 engine).
// Loaded via dlopen(..., RTLD_NOW | RTLD_LOCAL) ONLY for platform == "ios5s" so existing
// 32-bit iOS / Android / Firefox OS / WinRT / Chrome OS / Ubuntu Touch engines remain untouched.
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Touch phases matching host::TouchPhase
#define IOS5S_TOUCH_BEGAN 0
#define IOS5S_TOUCH_MOVED 1
#define IOS5S_TOUCH_ENDED 2

// Hardware buttons matching host::Button
#define IOS5S_BTN_HOME        0
#define IOS5S_BTN_POWER       1
#define IOS5S_BTN_VOL_UP      2
#define IOS5S_BTN_VOL_DOWN    3
#define IOS5S_BTN_RINGER      4
#define IOS5S_BTN_HOME_PRESS  5

typedef void (*ios5s_frame_cb_t)(const uint32_t *bgra_pixels, int width, int height, int stride_pixels, void *ctx);
typedef void (*ios5s_iosurface_cb_t)(void *iosurface_ref, int width, int height, void *ctx);
typedef int  (*ios5s_progress_cb_t)(const char *stage, uint64_t done, uint64_t total, void *ctx);
typedef void (*ios5s_log_cb_t)(const char *line, void *ctx);

// Extract an iPhone 5s iOS 7.0.1-12.5.8 IPSW (local path or http(s) URL) into pkg_dir/{rootfs,DeviceTree.bin}.
// Optional hex decryption keys (72-char VFDecrypt rootfs_key, 64-char dt_key, 32-char dt_iv) are used for
// encrypted iOS 7-9 IPSWs; if NULL/empty, bundled ios5s-catalog.json is consulted automatically.
int ios5s_prepare_ipsw_ex(const char *ipsw_path_or_url,
                          const char *pkg_dir,
                          const char *board,
                          const char *rootfs_key_hex,
                          const char *dt_key_hex,
                          const char *dt_iv_hex,
                          ios5s_progress_cb_t progress_cb,
                          void *progress_ctx,
                          char *err_buf,
                          size_t err_cap);

// Backwards-compatible wrapper (auto-detects keys from bundled ios5s-catalog.json when needed).
int ios5s_prepare_ipsw(const char *ipsw_path_or_url,
                       const char *pkg_dir,
                       const char *board,
                       ios5s_progress_cb_t progress_cb,
                       void *progress_ctx,
                       char *err_buf,
                       size_t err_cap);

// Register frame output callback (BGRA 0xAARRGGBB pixels -> ClassicTouch IOSMetalView).
void ios5s_set_frame_callback(ios5s_frame_cb_t cb, void *ctx);

// Register zero-copy Metal IOSurface frame output callback (preferred for 60 FPS on iOS).
void ios5s_set_iosurface_callback(ios5s_iosurface_cb_t cb, void *ctx);

// Register optional status/log callback.
void ios5s_set_log_callback(ios5s_log_cb_t cb, void *ctx);

// Run the iPhone 5s iOS 12.5.7 guest synchronously on the caller's dedicated worker thread.
// Returns exit code when the guest powers off or ios5s_stop() is called.
int ios5s_run(const char *root_dir,
              const char *overlay_dir,
              const char *devicetree_path,
              const char *profile_spec,
              int enable_gl,
              int enable_net);

// Request graceful shutdown / stop of the running iOS 12.5.7 guest.
void ios5s_stop(void);

// Input injection (safe to call from main/UI thread).
void ios5s_send_touch(uint64_t touch_id, int phase, int x, int y);
void ios5s_send_button(int button_id, int down);
void ios5s_send_touchid_finger(int down, int known);
void ios5s_send_motion(int has_accel, float ax, float ay, float az,
                       int has_gyro, float gx, float gy, float gz,
                       int has_mag, float mx, float my, float mz);
void ios5s_set_location(double lat, double lon, double alt, double accuracy, double speed, double course);

// Host lifecycle notifications.
void ios5s_set_app_active(int active);
void ios5s_memory_pressure(const char *why);
void ios5s_set_battery(int percent, int charging, int external);

// Guest TCP port lookup for direct lockdown / AFC / installation_proxy connection (returns 0 if not yet bound).
uint16_t ios5s_get_guest_tcp_port(uint16_t guest_port);

// Install arm64 Elucubratus Bootstrap + Cydia (iOS 11-12) into overlay_dir (downloads & caches verified archives in cache_dir).
int ios5s_install_bootstrap_arm64(const char *rootfs_dir,
                                  const char *overlay_dir,
                                  const char *cache_dir,
                                  ios5s_progress_cb_t progress_cb,
                                  void *progress_ctx,
                                  char *err_buf,
                                  size_t err_cap);

#ifdef __cplusplus
}
#endif
