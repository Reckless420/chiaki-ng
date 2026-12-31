// zerofg_bridge.h — Chiaki Android <-> ZeroFG bridge.
//
// Status (2026-12-09, second code pass): FINISHED as written code, NOT
// compiled, NOT tested. The TODOs from the first pass are now implemented
// in zerofg_bridge.cc (Vulkan device, AHardwareBuffer import, YUV->RGB
// conversion, Interpolate wiring, swapchain + simple pacer, fail-open
// teardown). Nothing here has been built or run on a phone; the first
// real build (GitHub Actions, Step 0 in IMPLEMENTATION-PLAN.md) is the
// next gate. No working APK exists.
//
// This header is deliberately dual-language: it is included from
// video-decoder.c (C) as well as from zerofg_bridge.cc (C++20). So it
// uses only C-compatible declarations — plain enum (not enum class),
// no default member initialisers, no references, no C++ includes.
// The ZeroFG C++ API (zerofg/zerofg.h) is used only inside the .cc.
// (The first skeleton used enum class + a const-ref parameter, which a
// C file cannot compile; corrected here.)
//
// What this module is:
//   The bridge between Chiaki Android's decoded frames and ZeroFG.
//   video-decoder.c calls into it; it owns the Vulkan device, the
//   ZeroFG Interpolator, the AHardwareBuffer imports, the YUV->RGB
//   conversion, and the swapchain. If anything here fails, it reports
//   failure and the decoder falls back to the stock MediaCodec ->
//   Surface path ("fail open").
//
// What it is NOT:
//   - It does not use ZeroFG's Independent Presenter. It has an
//     output-deadline scheduler (one deadline per output frame,
//     step = input interval / multiplier, one vkQueuePresentKHR per
//     output, async submission) and presents MAILBOX +
//     VK_GOOGLE_display_timing desiredPresentTime when the driver
//     offers it, FIFO otherwise. The Presenter is the later, better
//     replacement (see IMPLEMENTATION-PLAN.md Step 4.6).
//   - It does not set GPU priority. Add that after the first working
//     build, if generated frames arrive in clumps under GPU load.
//   - Multiplier is 1.5x-2.0x (Manual) or x2-with-motion-skip
//     (Adaptive). x3/x4 need more frame contexts and more GPU time.
//
// Build notes:
//   - C++20 for the .cc (ZeroFG declares cxx_std_20 PUBLIC in its
//     CMakeLists.txt — the earlier plan's "C++17" was wrong; corrected
//     in IMPLEMENTATION-PLAN.md §Step 1). The rest of chiaki-jni stays
//     C. Set the standard per-file, do not raise the whole lib.
//   - Link: zerofg::zerofg, vulkan (NDK loader), android, mediandk, log.
//   - The YUV conversion shader (yuv2rgb.comp, same folder) is compiled
//     at build time into a header by ZeroFG's
//     tools/compile_vulkan13_shader.py; the bridge includes
//     "yuv2rgb_spirv.h" (generated). See the CMake patch.
//
// Licence note: ZeroFG is used under its GPL-2.0-or-later option here
// (chiaki-ng is AGPL-3.0-only). Keep ZeroFG's LICENSE-GPL-2.0 in the fork.

#pragma once

#include <android/hardware_buffer.h>
#include <android/native_window.h>
#include <vulkan/vulkan.h>

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---------------------------------------------------------------------------
// Config — what the Settings toggle controls.
// ---------------------------------------------------------------------------

// Frame-generation mode (Settings tabs). Plain enum (not enum class)
// so this header still compiles as C from video-decoder.c.
//   kZerofgModeAdaptive: generate x2, but skip generation (present
//     the real frame immediately, lowest latency) while measured
//     inter-frame motion is high — fast spins are where generated
//     frames ghost worst, so showing real frames only there trades
//     smoothness for a clean picture exactly when it matters.
//   kZerofgModeManual: generate at a fixed fractional multiplier
//     (multiplier_tenths / 10, 1.5x-2.0x) via a credit accumulator;
//     fewer generated frames = less ghosting + less added latency,
//     at a lower output rate.
typedef enum ZerofgFrameGenMode {
    kZerofgModeAdaptive = 0,
    kZerofgModeManual = 1,
} ZerofgFrameGenMode;

typedef struct ZerofgBridgeConfig {
    bool enabled;                // Settings toggle; off = stock path, bridge never created
    float phase;                 // Legacy x2 midpoint (0.5f). Kept for
                                 // compatibility; the bridge now derives
                                 // the Interpolate phase from the mode /
                                 // multiplier (phase = 1 / multiplier,
                                 // so x2 = 0.5, 1.5x = 0.667).
    uint32_t frame_context_count;  // 3 (2 in flight + 1 spare)
    int mode;                    // ZerofgFrameGenMode; anything != Manual = Adaptive
    uint32_t multiplier_tenths;  // Manual multiplier x10: 15-20 (1.5x-2.0x).
                                 // Clamped in the bridge; 0 means 20 (2.0x).
                                 // Ignored in Adaptive (always 2.0x when
                                 // generating).
    int display_mode;            // Present-blit display mode (feature 6):
                                 // 0=Fit (letterbox), 1=Zoom (fill/crop),
                                 // 2=Stretch (full extent), 3=Compact
                                 // (Fit x 0.85). Anything else = Fit.
    int overscan_percent;        // 80..130, scales the display-mode
                                 // result about the centre. <= 0 means
                                 // 100 (zero-initialised legacy config).
    // Optional session-log sink: every bridge log line (info + error,
    // with step and error code) is forwarded here in addition to
    // logcat, so a failure reason lands in Chiaki's session log file
    // that Ashton can share. level: 0 = info, 1 = error. May be NULL.
    void (*log_fn)(void *user, int level, const char *msg);
    void *log_user;
} ZerofgBridgeConfig;

// Result of every bridge call that can fail. The decoder's rule is simple:
//   kOk        -> keep going
//   anything else -> fail open: destroy the bridge, go back to stock path.
// Plain enum (not enum class) so this header compiles as C; in C++ the
// enumerators are still reachable as ZerofgBridgeStatus::kOk.
typedef enum ZerofgBridgeStatus {
    kOk = 0,
    kNotInitialised,   // bridge is NULL / toggle off — not an error
    kUnsupported,      // device cannot run ZeroFG (no Vulkan 1.3, etc.)
    kVulkanError,
    kZeroFgError,
    kOutOfMemory,
} ZerofgBridgeStatus;

// One decoded frame, as the bridge holds it. The AHardwareBuffer is owned
// by the bridge from on_frame() until its generated frame has been
// presented; the decoder must NOT release the MediaCodec output buffer
// with render=true while the bridge owns it (it releases with render=false
// and the bridge releases the AHardwareBuffer itself).
typedef struct ZerofgFrameSlot {
    AHardwareBuffer *hardware_buffer;  // owned; AHardwareBuffer_release() when done
    VkImage imported_image;            // imported from the buffer (multi-plane YCbCr)
    VkDeviceMemory imported_memory;
    VkImageView y_view;                // plane 0 view (R8_UNORM / R16_UNORM)
    VkImageView uv_view;               // plane 1 view (R8G8_UNORM / R16G16_UNORM)
    VkImage rgb_image;                 // bridge-owned, after YUV->RGB
    VkImageView rgb_view;
    VkDeviceMemory rgb_memory;
    VkImageLayout rgb_layout;          // layout the rgb_image is actually in
    uint32_t rgb_width;                // size the rgb_image was created at
    uint32_t rgb_height;
    VkDescriptorSet convert_set;       // Y + UV samplers + RGB storage image
    VkDescriptorSet external_convert_set;  // external-format sampler + RGB storage image
    uint64_t sequence;                 // strictly increasing
    int64_t presentation_time_us;      // from AMediaCodecBufferInfo
    uint32_t width;
    uint32_t height;
    int32_t ahb_format;                // AHARDWAREBUFFER_FORMAT_* of the buffer
    bool import_is_10bit;              // resolved at import time (see import_frame)
    bool import_is_external;           // imported via externalFormat + YCbCr conversion
                                       // (y_view is the converted view, uv_view is NULL)
    bool in_use;
} ZerofgFrameSlot;

// The bridge itself. Opaque to the decoder; all state lives in the .cc.
typedef struct ZerofgBridge ZerofgBridge;

// ---------------------------------------------------------------------------
// Lifecycle — called by video-decoder.c (see IMPLEMENTATION-PLAN.md Step 3)
// ---------------------------------------------------------------------------

// Create the bridge on the given window. Creates the Vulkan instance /
// device / queue, the swapchain on `window`, the YUV conversion pipeline
// and the ZeroFG Interpolator (Mode::kReallyZero, Backend::kAuto, retry
// kCompat once). Returns NULL on any failure — the caller must then
// use the stock path. `width`/`height` are the stream size (decoder
// target size); Resize() is called again on the first real frame if the
// output format differs.
ZerofgBridge *zerofg_bridge_create(ANativeWindow *window,
                                   uint32_t width, uint32_t height,
                                   const ZerofgBridgeConfig *config);

// Destroy everything: vkQueueWaitIdle, destroy Interpolator, swapchain,
// images, device, instance. Safe to call with NULL. Must be called
// before the decoder is killed, and when the Surface is removed.
void zerofg_bridge_destroy(ZerofgBridge *bridge);

// Turn frame generation on/off at runtime. Off does NOT destroy the
// bridge — it just stops generating and presents real frames only.
// Changing the toggle mid-stream takes effect on the next frame; the
// Settings UI tells Ashton it takes effect on the next connect.
ZerofgBridgeStatus zerofg_bridge_set_enabled(ZerofgBridge *bridge, bool enabled);
// Thread-safe (locks the bridge mutex); NULL bridge reads as disabled.
bool zerofg_bridge_is_enabled(const ZerofgBridge *bridge);

// Update display mode / overscan on a live bridge (feature 6): the
// Settings toggle applies mid-stream, so the next present blit uses
// the new values. Thread-safe (locks the bridge mutex; the blit
// reads the config under the same mutex in on_frame). Values are
// normalised exactly as at creation. NULL bridge is a no-op.
void zerofg_bridge_set_display_mode(ZerofgBridge *bridge, int display_mode,
                                    int overscan_percent);

// ---------------------------------------------------------------------------
// Frame path — called from the decoder output thread (one thread only)
// ---------------------------------------------------------------------------

// A decoded frame arrived. `hardware_buffer` must be non-NULL (NULL
// returns kUnsupported, nothing is released); ownership transfers to
// the bridge on entry in all other cases — it releases the buffer
// even when dropping the frame or failing open, so the caller must
// not release or reuse it after this call. `sequence` must be
// strictly increasing.
// `width`/`height`/`ahb_format` are the decoded frame's real size and
// AHARDWAREBUFFER_FORMAT_* (from AHardwareBuffer_describe, read by the
// decoder on the first frame). Supported buffers: NV12 / P010 plane
// formats, and vendor-private formats the driver exposes only as an
// externalFormat (sampled via VkSamplerYcbcrConversion — the S25+
// decoder's 0x7FA30C06 is this case); anything else fails open.
// This function: imports the buffer, converts YUV->RGB, runs ZeroFG
// Interpolate(prev, current, 0.5) when a pair is ready, and presents
// the generated frame then the real frame, in order (R, S, R, S).
// Returns kOk, or a failure status — on failure the decoder must fail
// open (destroy the bridge, back to stock path).
ZerofgBridgeStatus zerofg_bridge_on_frame(ZerofgBridge *bridge,
                                          AHardwareBuffer *hardware_buffer,
                                          uint64_t sequence,
                                          int64_t presentation_time_us,
                                          uint32_t width, uint32_t height,
                                          int32_t ahb_format);

// Called when the surface changes (rotation, new SurfaceView).
// Recreates the swapchain on the new window; does NOT recreate the
// device or the Interpolator. Returns kOk or a failure status.
ZerofgBridgeStatus zerofg_bridge_on_surface_changed(ZerofgBridge *bridge,
                                                    ANativeWindow *window);

// ---------------------------------------------------------------------------
// Diagnostics — what Ashton reports back from a test run
// ---------------------------------------------------------------------------

typedef struct ZerofgBridgeStats {
    uint64_t real_frames_received;
    uint64_t generated_frames_presented;
    uint64_t real_frames_presented;
    uint64_t generated_frames_skipped;  // S late / fence not ready: R shown on time
    uint64_t failures;                  // times the bridge failed open
    uint64_t last_generate_time_us;     // ZeroFG Interpolate + submit, last frame
    uint64_t max_generate_time_us;
    bool last_frame_was_scene_cut;      // ZeroFG detected a cut, showed the real frame whole
    // Feature 7 HUD values, computed by zerofg_bridge_stats() from
    // bridge EMAs/counters (not stored in the bridge's stats member).
    // -1 = no data yet / not applicable.
    double arrival_to_present_ms;  // EMA (alpha 0.1) of real-frame
                                   // arrival -> present-queued time
    double present_fps;            // 1 / EMA (alpha 0.1) of the
                                   // interval between successive
                                   // presents (generated + real)
    double adaptive_skip_percent;  // cumulative adaptive skips /
                                   // (generate decisions + adaptive
                                   // skips) x 100; -1 in Manual mode
                                   // or before the first pair
    double motion_value;           // Adaptive motion EMA in [0,1];
                                   // -1 when motion is unavailable or
                                   // no sample since the last reset
} ZerofgBridgeStats;

// Thread-safe snapshot (locks the bridge mutex); NULL bridge = zeroes.
ZerofgBridgeStats zerofg_bridge_stats(const ZerofgBridge *bridge);
const char *zerofg_bridge_status_string(ZerofgBridgeStatus status);

#ifdef __cplusplus
}
#endif
