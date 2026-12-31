// zerofg_bridge.cc — Chiaki Android <-> ZeroFG bridge, FINISHED CODE.
//
// Status (2026-12-09, second code pass): WRITTEN, NOT COMPILED, NOT
// TESTED. The TODOs from the first pass are implemented here:
//   - Vulkan device creation (instance 1.3, Android surface, physical
//     device + queue selection, synchronization2 +
//     shaderStorageImageExtendedFormats, Capabilities filled from what
//     was actually enabled)
//   - AHardwareBuffer import (vkGetAndroidHardwareBufferPropertiesANDROID,
//     dedicated import, presenter-proven pattern — do not query image
//     memory requirements on an unbound external AHB image)
//   - YUV -> RGB conversion (yuv2rgb.comp, BT.709 limited range,
//     NV12 + P010, plane views, recorded in the same command buffer
//     as the Interpolate call)
//   - Interpolate wiring (3 frame contexts, one fence per context,
//     sequence numbers, Resize on size/format change)
//   - Swapchain + simple pacer (present S, then R; one
//     vkQueuePresentKHR per output; never drop a real frame for a
//     generated one)
//   - Fail open everywhere (any VK_ERROR / ZeroFG failure destroys the
//     bridge and the decoder goes back to the stock path)
//
// What is deliberately NOT here (see IMPLEMENTATION-PLAN.md):
//   - ZeroFG's Independent Presenter (simple pacer first, measure it).
//   - GPU priority (add after the first working build).
//   - x3/x4 (x2 only).
// Async submission (2026-12-20 latency pass): convert+interpolate and
// present blits are submitted without fence waits; fences are waited
// only on ring/context/slot reuse. S/R presents are paced to even
// display intervals. Still not the Independent Presenter.
//
// Build notes:
//   - C++20 (ZeroFG declares cxx_std_20 PUBLIC). The rest of chiaki-jni
//     stays C; set the standard per-file in CMakeLists.txt.
//   - Link: zerofg::zerofg, vulkan, android, mediandk, log.
//   - The YUV shader is compiled at build time into "yuv2rgb_spirv.h"
//     (symbol chiaki_yuv2rgb_spv) by ZeroFG's
//     tools/compile_vulkan13_shader.py; see the CMake patch.
//   - Nothing in this file has been compiled. Expect the first real
//     build (GitHub Actions) to surface NDK / header mismatches; that
//     is normal. The highest-risk spots are called out with RISK notes.

#include "zerofg_bridge.h"

#include <zerofg/zerofg.h>

#include <android/log.h>
#include <vulkan/vulkan_android.h>

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "yuv2rgb_spirv.h"
#include "yuv2rgb_external_spirv.h"
#include "motion_diff_spirv.h"

#define ZFG_LOG_TAG "chiaki-zerofg"

// Session-log sink (see ZerofgBridgeConfig.log_fn). One bridge exists
// at a time, so file-scope state is fine. Set in zerofg_bridge_create
// BEFORE any Vulkan work so early failures are captured too; cleared
// in zerofg_bridge_destroy. Every ZFG_LOGI/ZFG_LOGE goes to logcat
// AND, when set, to Chiaki's session log with the same text — the
// session log is what Ashton can actually share from the phone.
static void (*g_log_fn)(void *user, int level, const char *msg) = nullptr;
static void *g_log_user = nullptr;

static void zfg_log(int level, const char *fmt, ...) {
    char buf[1024];  // timing line carries mode/motion/strategy fields
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    __android_log_print(level ? ANDROID_LOG_ERROR : ANDROID_LOG_INFO,
                        ZFG_LOG_TAG, "%s", buf);
    if (g_log_fn) g_log_fn(g_log_user, level, buf);
}

#define ZFG_LOGI(...) zfg_log(0, __VA_ARGS__)
#define ZFG_LOGE(...) zfg_log(1, __VA_ARGS__)

// AHardwareBuffer format constants (API 26+). The NDK header did not
// expose AHARDWAREBUFFER_FORMAT_YCbCr_420_888 in the GitHub build
// (runs #20/#21: use of undeclared identifier), so define the numeric
// values here if the header did not. 0x23 = YCbCr_420_888, 0x36 = P010.
#ifndef AHARDWAREBUFFER_FORMAT_YCbCr_420_888
#define AHARDWAREBUFFER_FORMAT_YCbCr_420_888 0x23
#endif
#ifndef AHARDWAREBUFFER_FORMAT_YCbCr_P010
#define AHARDWAREBUFFER_FORMAT_YCbCr_P010 0x36
#endif

// VK_KHR_present_id + VK_KHR_present_wait ABI, defined locally with
// Zfg-prefixed names so this compiles regardless of the NDK header
// vintage (the extensions are only USED if the driver enumerates
// them AND reports the features; see create_vulkan_device). Layouts
// and sType values are the ratified Khronos ones:
//   VkPresentIdKHR sType 1000294000,
//   VkPhysicalDevicePresentIdFeaturesKHR sType 1000294001,
//   VkPhysicalDevicePresentWaitFeaturesKHR sType 1000248000.
struct ZfgPresentIdKHR {
    VkStructureType sType;
    const void *pNext;
    uint32_t swapchainCount;
    const uint64_t *pPresentIds;
};
struct ZfgPhysicalDevicePresentIdFeaturesKHR {
    VkStructureType sType;
    void *pNext;
    VkBool32 presentId;
};
struct ZfgPhysicalDevicePresentWaitFeaturesKHR {
    VkStructureType sType;
    void *pNext;
    VkBool32 presentWait;
};
typedef VkResult (*ZfgPFN_vkWaitForPresentKHR)(VkDevice device,
                                               VkSwapchainKHR swapchain,
                                               uint64_t presentId,
                                               uint64_t timeout);

// VK_GOOGLE_display_timing ABI, defined locally for the same reason.
// VkPresentTimesInfoGOOGLE sType is the ratified 1000077000. Times
// (desiredPresentTime / actualPresentTime) are nanoseconds in the
// CLOCK_MONOTONIC domain on Android — the same clock steady_clock
// (now_us) reads — which is what makes scheduler deadlines directly
// usable as desiredPresentTime. That assumption is verified at
// runtime from past-presentation feedback: a wild desired-vs-actual
// offset disables display_timing and falls back to FIFO (see
// poll_display_timing), so a different clock domain can cost us the
// optimisation, never correctness.
struct ZfgRefreshCycleDurationGOOGLE {
    uint64_t refreshDuration;  // nanoseconds
};
struct ZfgPastPresentationTimingGOOGLE {
    uint32_t presentID;
    uint64_t desiredPresentTime;   // ns, as requested (0 = ASAP)
    uint64_t actualPresentTime;    // ns, when it hit the display (0 = never)
    uint64_t earliestPresentTime;  // ns
    uint64_t presentMargin;        // ns before vsync it must be queued by
};
struct ZfgPresentTimeGOOGLE {
    uint32_t presentID;
    uint64_t desiredPresentTime;  // ns
};
struct ZfgPresentTimesInfoGOOGLE {
    VkStructureType sType;
    const void *pNext;
    uint32_t swapchainCount;
    const ZfgPresentTimeGOOGLE *pTimes;
};
typedef VkResult (*ZfgPFN_vkGetRefreshCycleDurationGOOGLE)(
    VkDevice device, VkSwapchainKHR swapchain,
    ZfgRefreshCycleDurationGOOGLE *pRefreshCycleDuration);
typedef VkResult (*ZfgPFN_vkGetPastPresentationTimingGOOGLE)(
    VkDevice device, VkSwapchainKHR swapchain, uint32_t *pPresentationTimingCount,
    ZfgPastPresentationTimingGOOGLE *pPresentationTimings);

// ---------------------------------------------------------------------------
// Internal state
// ---------------------------------------------------------------------------

struct ZerofgBridge {
    ZerofgBridgeConfig config;

    ANativeWindow *window = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;

    // Vulkan (owned by the bridge).
    VkInstance instance = VK_NULL_HANDLE;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkPhysicalDevice physical_device = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t queue_family_index = 0;
    VkCommandPool command_pool = VK_NULL_HANDLE;

    // Entry points resolved explicitly (safer than relying on the NDK
    // loader to export the Android / surface functions).
    PFN_vkCreateAndroidSurfaceKHR vkCreateAndroidSurfaceKHR_ = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceSupportKHR vkGetPhysicalDeviceSurfaceSupportKHR_ = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR vkGetPhysicalDeviceSurfaceCapabilitiesKHR_ = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR vkGetPhysicalDeviceSurfaceFormatsKHR_ = nullptr;
    PFN_vkGetPhysicalDeviceSurfacePresentModesKHR vkGetPhysicalDeviceSurfacePresentModesKHR_ = nullptr;
    PFN_vkGetAndroidHardwareBufferPropertiesANDROID vkGetAndroidHardwareBufferPropertiesANDROID_ = nullptr;
    // Vulkan 1.1 core, but the Android loader only exports 1.0 entry
    // points directly (see create_vulkan_device), so resolve these
    // via vkGetDeviceProcAddr like everything else 1.1+.
    PFN_vkCreateSamplerYcbcrConversion vkCreateSamplerYcbcrConversion_ = nullptr;
    PFN_vkDestroySamplerYcbcrConversion vkDestroySamplerYcbcrConversion_ = nullptr;
    bool ycbcr_conversion_supported = false;

    // Swapchain on `window`.
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkFormat swapchain_format = VK_FORMAT_UNDEFINED;
    VkExtent2D swapchain_extent{0, 0};
    VkPresentModeKHR swapchain_present_mode = VK_PRESENT_MODE_FIFO_KHR;
    VkSurfaceTransformFlagBitsKHR swapchain_pre_transform =
        VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    VkSurfaceTransformFlagBitsKHR swapchain_current_transform =
        VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    std::vector<VkImage> swapchain_images;
    bool swapchain_stale = false;
    uint64_t swapchain_skips = 0;  // unchanged recreates skipped (see below)
    uint64_t swapchain_creates = 0;  // actual vkCreateSwapchainKHR successes
    uint64_t present_suboptimal = 0;  // VK_SUBOPTIMAL_KHR presents (see below)
    uint64_t present_out_of_date = 0;
    uint64_t acquire_suboptimal = 0;
    bool suboptimal_logged = false;
    // Present strategy (revised 2026-12-23 from Ashton's FIFO log
    // chiaki_session_2026-12-23_19-52-00): FIFO did align S/R to
    // vsync (S 17.1-17.4 / R 16.2-16.4 ms on screen) but the queue
    // cost real latency — caps min 4 / max 64 images, so even the
    // minimum FIFO queue is deep; acquire avg 1.5-2.7 ms (worst
    // ~15.8), present-wait avg 3.1-5.5 ms vs 0.06 ms under MAILBOX,
    // arrival->present avg 21-23 ms vs 18.2 ms (MAILBOX cadence)
    // and 16 ms (storm-fix). Ashton felt the extra lag. So:
    //   1. MAILBOX + VK_GOOGLE_display_timing (present on the S25+;
    //      present_wait is NOT): each output is queued slightly
    //      before its scheduler deadline with desiredPresentTime =
    //      deadline, spaced one step apart, so SurfaceFlinger
    //      latches S and R on successive vsyncs without a FIFO
    //      queue. Replacement risk is mitigated by the desired-time
    //      spacing plus submitting each frame only shortly before
    //      its own deadline (the previous frame has latched by
    //      then). Refresh duration + past-presentation feedback are
    //      logged so desired-vs-actual is visible in the session log.
    //   2. FIFO at the minimum image count (never min+1: min is
    //      already 4, capacity is not depth, and more capacity only
    //      lets the queue — and its latency — grow) when
    //      display_timing is absent or fails at runtime.
    //   3. MAILBOX without timing (previous cadence behaviour) only
    //      via the FIFO latency valve below.
    // prefer_mailbox is that valve, and it now only operates in the
    // FIFO fallback path: sustained slow acquires mean the FIFO
    // queue is building, so fall back to MAILBOX cadence rather
    // than add queue latency. present_wait (when offered) bounds
    // the R hold in the FIFO path; any failure disables it at
    // runtime. None of this is ever fatal / fail-open.
    enum class PresentStrategy { kMailboxDisplayTiming, kFifo, kMailboxPlain };
    PresentStrategy present_strategy = PresentStrategy::kFifo;
    bool display_timing_enabled = false;   // ext enabled + entry points resolved
    bool display_timing_disabled = false;  // runtime failure: FIFO fallback
    bool display_timing_fail_logged = false;
    ZfgPFN_vkGetRefreshCycleDurationGOOGLE vkGetRefreshCycleDurationGOOGLE_ = nullptr;
    ZfgPFN_vkGetPastPresentationTimingGOOGLE vkGetPastPresentationTimingGOOGLE_ = nullptr;
    uint64_t refresh_duration_us = 0;   // learned; 0 = unknown
    uint64_t dt_present_margin_us = 0;  // learned queue-by margin; 0 = unknown
    uint32_t next_dt_present_id = 0;    // VkPresentTimeGOOGLE presentID, from 1
    // Desired times of recent presents, to match past-presentation
    // feedback (actualPresentTime) against what we asked for.
    struct DesiredPresent { uint32_t id = 0; uint64_t desired_us = 0; };
    DesiredPresent desired_ring[128];
    uint32_t desired_ring_next = 0;
    uint64_t presents_since_dt_poll = 0;
    bool prefer_mailbox = false;
    uint64_t fifo_slow_acquires = 0;  // consecutive slow acquires
    // Presents since the valve latched to MAILBOX. The valve is
    // reversible: after kMailboxCooldownPresents the next present
    // retries FIFO (conditions may have changed), and a genuine
    // new-window surface change clears it immediately. Without
    // this, one slow patch latched MAILBOX for the whole session.
    uint64_t mailbox_presents = 0;
    static constexpr uint64_t kMailboxCooldownPresents = 1800;
    bool present_wait_enabled = false;
    ZfgPFN_vkWaitForPresentKHR vkWaitForPresentKHR_ = nullptr;
    uint64_t next_present_id = 0;  // monotonic; ids start at 1

    // Serialises on_frame (decoder thread) against on_surface_changed
    // (UI thread) and destroy. Previously a surface change could
    // vkQueueWaitIdle + recreate the swapchain while the decoder
    // thread was mid-present; with the skip-unchanged fast path the
    // common surfaceChanged call now just takes this lock, compares
    // caps, and returns.
    mutable std::mutex mutex;  // mutable: is_enabled/stats lock it too

    // YUV -> RGB conversion (yuv2rgb.comp).
    VkShaderModule convert_shader = VK_NULL_HANDLE;
    VkDescriptorSetLayout convert_layout = VK_NULL_HANDLE;
    VkPipelineLayout convert_pipeline_layout = VK_NULL_HANDLE;
    VkPipeline convert_pipeline = VK_NULL_HANDLE;
    VkDescriptorPool convert_pool = VK_NULL_HANDLE;
    VkDescriptorSet convert_sets[3] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkSampler convert_sampler = VK_NULL_HANDLE;

    // External-format YUV -> RGB conversion (yuv2rgb_external.comp).
    // Built lazily on the first frame whose buffer has no VkFormat,
    // only an externalFormat (vendor-private decoder format, e.g.
    // 0x7FA30C06 on the S25+): the YCbCr conversion + immutable
    // sampler must exist before the descriptor layout can be made,
    // and the externalFormat value is only known from a real frame.
    uint64_t external_format_value = 0;  // cached; 0 = not created yet
    VkSamplerYcbcrConversion external_conversion = VK_NULL_HANDLE;
    VkSampler external_sampler = VK_NULL_HANDLE;
    VkShaderModule external_shader = VK_NULL_HANDLE;
    VkDescriptorSetLayout external_layout = VK_NULL_HANDLE;
    VkPipelineLayout external_pipeline_layout = VK_NULL_HANDLE;
    VkPipeline external_pipeline = VK_NULL_HANDLE;
    VkDescriptorPool external_pool = VK_NULL_HANDLE;
    VkDescriptorSet external_convert_sets[3] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
    bool import_props_logged = false;  // log buffer props once, first frame

    // Adaptive motion estimate (motion_diff.comp): sampled mean
    // absolute RGB difference between prev and cur, computed in the
    // same submission as convert (+ Interpolate when generating).
    // One descriptor set + host-visible readback buffer per frame
    // context, so a set/buffer is only rewritten after that
    // context's fence has signalled (the existing reuse wait), and
    // the result is read back one frame later by waiting that
    // context's fence with a bounded timeout. Pipeline creation
    // failure degrades Adaptive to always-generate — it must never
    // fail the bridge open.
    bool motion_ok = false;
    bool motion_fail_logged = false;
    VkShaderModule motion_shader = VK_NULL_HANDLE;
    VkDescriptorSetLayout motion_layout = VK_NULL_HANDLE;
    VkPipelineLayout motion_pipeline_layout = VK_NULL_HANDLE;
    VkPipeline motion_pipeline = VK_NULL_HANDLE;
    VkDescriptorPool motion_pool = VK_NULL_HANDLE;
    VkDescriptorSet motion_sets[3] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkSampler motion_sampler = VK_NULL_HANDLE;
    VkBuffer motion_buffers[3] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkDeviceMemory motion_memory[3] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
    void *motion_mapped[3] = {nullptr, nullptr, nullptr};
    bool motion_pending[3] = {false, false, false};
    uint64_t motion_pending_seq[3] = {0, 0, 0};
    // Hysteresis state. Thresholds are on mean-abs-diff per channel
    // in [0,1] (see kMotionSkipEnter/Exit below); uncalibrated until
    // Ashton's logs show motion avg/max for spins vs normal play.
    float motion_ema = 0.0f;
    bool motion_ema_valid = false;
    bool adaptive_skipping = false;

    // ZeroFG.
    std::unique_ptr<zerofg::Interpolator> interpolator;
    bool interpolator_ready = false;
    VkFormat input_format = VK_FORMAT_R8G8B8A8_UNORM;  // RGB format after conversion
    VkFormat output_format = VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    VkImage generated_image = VK_NULL_HANDLE;
    VkDeviceMemory generated_memory = VK_NULL_HANDLE;
    VkImageView generated_view = VK_NULL_HANDLE;
    VkImageLayout generated_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    uint32_t generated_width = 0;
    uint32_t generated_height = 0;

    // Frame slots: ring of 3 (2 in flight + 1 spare). Only the two most
    // recent real frames are kept; older slots are released.
    static constexpr int kSlotCount = 3;
    ZerofgFrameSlot slots[kSlotCount];
    int slot_next = 0;
    uint64_t last_sequence = 0;
    bool have_previous = false;
    ZerofgFrameSlot *previous = nullptr;  // points into slots[], owned here
    ZerofgFrameSlot *current = nullptr;

    // Per-frame-context fences (one per Interpolator frame context).
    // Never reuse a context index until its fence has signalled.
    // v1 submits and waits on each fence before presenting, so a fence
    // is always signalled at the start of the next frame; the check in
    // on_frame() is a safety net, not the normal path.
    VkFence context_fences[3] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
    uint32_t context_next = 0;

    // Async present ring: 4 independent acquire/blit/present slots.
    // Each slot owns its command buffer, semaphore pair and fence;
    // the CPU only waits a slot's fence when the ring wraps back to
    // it (4 presents later), so steady-state presents never block on
    // the GPU. Binary semaphores are never reused while pending
    // because each slot's fence proves its last present finished
    // before the slot (and its semaphores) are used again.
    struct PresentSlot {
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkSemaphore image_available = VK_NULL_HANDLE;
        VkSemaphore render_finished = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        bool in_flight = false;
    };
    static constexpr int kPresentSlotCount = 4;
    PresentSlot present_slots[kPresentSlotCount];
    int present_next = 0;

    // Per-slot generate fence: the context fence of the submission
    // that last used this frame slot. Waited before the slot's
    // imported image / descriptor set / RGB image are touched again.
    VkFence slot_fences[kSlotCount] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkCommandBuffer context_cmds[3] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};

    // GPU timestamps: 4 queries per frame context (convert start/end,
    // interpolate end; query 3 spare). Read back when the context is
    // reused and its fence has signalled. Disabled if the queue
    // family reports timestampValidBits == 0.
    VkQueryPool timestamp_pool = VK_NULL_HANDLE;
    float timestamp_period_ns = 0.0f;
    bool timestamps_ok = false;
    bool context_timestamps_pending[3] = {false, false, false};

    // Timing window (reset every 300 presented real frames, logged
    // to the session log). All values microseconds unless noted.
    struct TimingWindow {
        uint64_t frames = 0;
        uint64_t convert_sum = 0, convert_max = 0, convert_n = 0;
        uint64_t interp_sum = 0, interp_max = 0, interp_n = 0;
        uint64_t present_wait_sum = 0, present_wait_max = 0;
        uint64_t arrival_present_sum = 0, arrival_present_max = 0;
        uint64_t interval_sum = 0, interval_n = 0;
        uint64_t pacing_sleep_sum = 0;
        // Present-to-present durations: how long S and R each sat
        // on screen before the next present replaced them. Even
        // x2 cadence = both ~interval/2. Uneven split (e.g. 19/14
        // ms at 30 fps in) reads as judder/ghosting on spins.
        uint64_t s_dur_sum = 0, s_dur_n = 0, s_dur_max_dev = 0;
        uint64_t r_dur_sum = 0, r_dur_n = 0, r_dur_max_dev = 0;
        // Acquire blocking alone (FIFO queue depth signal) and
        // present-wait feedback: time from S present until the
        // driver reports it displayed, plus timeouts.
        uint64_t acquire_sum = 0, acquire_max = 0, acquire_n = 0;
        uint64_t pw_display_sum = 0, pw_display_n = 0, pw_timeouts = 0;
        // Mode accounting for the window: generated vs skipped pairs
        // (manual credit skips and adaptive motion skips counted
        // separately), sampled motion, and display_timing feedback
        // (desired-vs-actual error, present margin, never-displayed).
        uint64_t pair_n = 0, gen_n = 0, manual_skip_n = 0, adaptive_skip_n = 0;
        uint64_t motion_sum_micro = 0, motion_n = 0, motion_timeouts = 0;
        float motion_max = 0.0f;
        int64_t dt_err_sum_us = 0;
        uint64_t dt_err_max_abs_us = 0, dt_n = 0, dt_never_displayed = 0;
        uint64_t dt_margin_sum_us = 0, dt_margin_n = 0;
    };
    TimingWindow timing;
    uint64_t last_arrival_us = 0;
    uint64_t interval_ema_us = 0;       // smoothed input frame interval
    uint64_t last_real_present_us = 0;  // when R was last queued to present
    uint64_t last_s_present_us = 0;     // when S was last queued to present
    // Output-deadline scheduler: deadline of the last output frame
    // (S or R). Next deadline = last + step, step = interval_ema /
    // multiplier, clamped to >= ready time; far-past deadlines snap
    // to now so a stall never makes us chase a stale grid. 0 = no
    // output yet / resync on next present.
    uint64_t last_output_deadline_us = 0;
    // Manual credit accumulator, in tenths: += (tenths - 10) per
    // pair interval, generate when >= 10 (then -= 10). Integer math
    // keeps 1.5x exactly every-other-pair with no float drift.
    int manual_credit_tenths = 0;

    bool failed_open = false;
    ZerofgBridgeStats stats;

    // Feature 7 HUD stats state (all guarded by mutex, like stats).
    // EMAs use alpha 0.1 (~last 20 frames) so the HUD reads recent
    // behaviour, not session averages. -1/0 = no sample yet.
    double arrival_present_ema_ms = -1.0;   // real arrival -> present queued
    double present_interval_ema_us = 0.0;   // successive presents (S + R)
    uint64_t last_any_present_us = 0;
    uint64_t cum_generate_decisions = 0;    // pairs where generation ran
    uint64_t cum_adaptive_skips = 0;        // pairs skipped for motion
};

// Push constants for yuv2rgb.comp. Must match the shader exactly
// (uint, uint, float x4 = 24 bytes).
struct YuvPushConstants {
    uint32_t width;
    uint32_t height;
    float y_black;
    float y_range;
    float uv_center;
    float uv_range;
};

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

static const char *vk_result_string(VkResult r) {
    switch (r) {
        case VK_SUCCESS: return "VK_SUCCESS";
        case VK_ERROR_OUT_OF_DATE_KHR: return "VK_ERROR_OUT_OF_DATE_KHR";
        case VK_SUBOPTIMAL_KHR: return "VK_SUBOPTIMAL_KHR";
        case VK_ERROR_OUT_OF_DEVICE_MEMORY: return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
        case VK_ERROR_OUT_OF_HOST_MEMORY: return "VK_ERROR_OUT_OF_HOST_MEMORY";
        case VK_ERROR_DEVICE_LOST: return "VK_ERROR_DEVICE_LOST";
        case VK_ERROR_FEATURE_NOT_PRESENT: return "VK_ERROR_FEATURE_NOT_PRESENT";
        case VK_ERROR_EXTENSION_NOT_PRESENT: return "VK_ERROR_EXTENSION_NOT_PRESENT";
        case VK_TIMEOUT: return "VK_TIMEOUT";
        default: return "VkResult (other)";
    }
}

const char *zerofg_bridge_status_string(ZerofgBridgeStatus status) {
    switch (status) {
        case ZerofgBridgeStatus::kOk: return "ok";
        case ZerofgBridgeStatus::kNotInitialised: return "not initialised (toggle off / no bridge)";
        case ZerofgBridgeStatus::kUnsupported: return "unsupported (device cannot run ZeroFG)";
        case ZerofgBridgeStatus::kVulkanError: return "Vulkan error";
        case ZerofgBridgeStatus::kZeroFgError: return "ZeroFG error";
        case ZerofgBridgeStatus::kOutOfMemory: return "out of memory";
    }
    return "unknown";
}

static uint64_t now_us() {
    using namespace std::chrono;
    return (uint64_t)duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

// Feature 7 HUD: record one queued present (generated or real) into
// the present-interval EMA behind present_fps. Intervals outside
// (0, 500 ms) are stalls/resyncs, not cadence: they reset the
// anchor without polluting the EMA.
static void note_present_for_stats(ZerofgBridge *b, uint64_t present_us) {
    if (b->last_any_present_us != 0 && present_us > b->last_any_present_us) {
        uint64_t interval = present_us - b->last_any_present_us;
        if (interval < 500000) {
            b->present_interval_ema_us = b->present_interval_ema_us == 0.0
                ? (double)interval
                : 0.9 * b->present_interval_ema_us + 0.1 * (double)interval;
        }
    }
    b->last_any_present_us = present_us;
}

// ---------------------------------------------------------------------------
// Mode / multiplier / output-deadline scheduler.
//
// Adaptive generates at 2.0x or not at all (motion skip); Manual
// generates at multiplier_tenths/10 (1.5x-2.0x) via the credit
// accumulator. Either way outputs are paced by one scheduler:
// step = interval_ema / multiplier, each output deadline =
// last_output_deadline + step, clamped to >= the time the frame is
// ready; a deadline more than a step in the past snaps to now (the
// grid resyncs instead of bursting to catch up). Manual 2.0x /
// Adaptive-generate reproduce the previous S-immediate, R-held-
// half-interval timing: last R was presented ~half an interval
// after its arrival, so S's deadline (last + step) lands on this
// frame's arrival and R's deadline is S + step. The generated
// frame's Interpolate phase is 1/multiplier (2.0x -> 0.5,
// 1.5x -> 0.667): the generated frame represents the instant one
// step after the previous real frame, which is exactly where the
// scheduler displays it in steady state.
// ---------------------------------------------------------------------------

// Tunable Adaptive thresholds on mean-abs-diff per channel in
// [0,1]: enter motion-skip above 0.08, leave it below 0.05
// (hysteresis so a borderline pan does not flap generate/skip every
// frame). EMA alpha 0.5 smooths one-frame spikes (a scene cut is a
// single huge diff; sustained spin stays high). Uncalibrated: the
// timing line logs motion avg/max so these can be tuned from
// Ashton's session logs. Static/slow content should sit near
// 0.00-0.03, a fast camera spin well above 0.08.
static constexpr float kMotionSkipEnter = 0.08f;
static constexpr float kMotionSkipExit = 0.05f;
static constexpr float kMotionEmaAlpha = 0.5f;

// Normalise display mode / overscan (feature 6), shared by bridge
// creation and the live mid-stream update: invalid mode = Fit,
// overscan <= 0 (zero-initialised legacy config) = 100, otherwise
// clamp 80..130.
static void normalize_display_config(int *display_mode, int *overscan_percent) {
    if (*display_mode < 0 || *display_mode > 3) *display_mode = 0;
    if (*overscan_percent <= 0) *overscan_percent = 100;
    if (*overscan_percent < 80) *overscan_percent = 80;
    if (*overscan_percent > 130) *overscan_percent = 130;
}

static bool bridge_manual_mode(const ZerofgBridge *b) {
    return b->config.mode == kZerofgModeManual;
}

// Effective multiplier in tenths: Adaptive is always 20 when
// generating; Manual clamps the config (0 => 20, range 15-20).
static uint32_t bridge_multiplier_tenths(const ZerofgBridge *b) {
    if (!bridge_manual_mode(b)) return 20;
    uint32_t t = b->config.multiplier_tenths;
    if (t == 0) t = 20;
    if (t < 15) t = 15;
    if (t > 20) t = 20;
    return t;
}

static float bridge_phase(const ZerofgBridge *b) {
    return 10.0f / (float)bridge_multiplier_tenths(b);  // 1 / multiplier
}

// Output step in us; 0 when the input interval is not learned yet.
static uint64_t bridge_step_us(const ZerofgBridge *b) {
    if (b->interval_ema_us == 0) return 0;
    return b->interval_ema_us * 10 / bridge_multiplier_tenths(b);
}

static const char *present_strategy_string(ZerofgBridge::PresentStrategy s) {
    switch (s) {
        case ZerofgBridge::PresentStrategy::kMailboxDisplayTiming:
            return "MAILBOX+display_timing";
        case ZerofgBridge::PresentStrategy::kFifo: return "FIFO";
        case ZerofgBridge::PresentStrategy::kMailboxPlain: return "MAILBOX";
    }
    return "unknown";
}

// Next output deadline for a frame ready at ready_us. Pacing only
// applies at stream rates where it helps (interval >= 25 ms, the
// previous hold's gate: above ~40 fps in, presents already fill the
// refresh and holding only adds latency); otherwise the frame is
// due immediately. The sleep a deadline can cause is capped at one
// step, so a burst of early arrivals can never block the decoder
// thread longer than that.
static uint64_t scheduler_deadline_us(ZerofgBridge *b, uint64_t ready_us) {
    uint64_t step = bridge_step_us(b);
    if (step == 0 || b->interval_ema_us < 25000 ||
        b->last_output_deadline_us == 0) {
        return ready_us;
    }
    uint64_t deadline = b->last_output_deadline_us + step;
    if (deadline < ready_us) {
        // Clamp to ready; if we are more than a step behind the
        // grid this is also the snap-to-now resync (the caller
        // stores this deadline as last_output, so the next output
        // is one step from here, not from the stale grid).
        deadline = ready_us;
    }
    if (deadline > ready_us + step) deadline = ready_us + step;
    return deadline;
}

// Sleep until deadline_us minus lead_us (lead is the display_timing
// early-queue margin; 0 for FIFO/plain MAILBOX, which present at
// the deadline). Records the sleep as pacing hold. Never sleeps
// past the deadline, and the caller caps deadlines so the sleep is
// at most one step.
static void wait_until_deadline(ZerofgBridge *b, uint64_t deadline_us,
                                uint64_t lead_us) {
    uint64_t target = deadline_us > lead_us ? deadline_us - lead_us : 0;
    uint64_t now = now_us();
    if (target > now) {
        uint64_t sleep_us = target - now;
        b->timing.pacing_sleep_sum += sleep_us;
        std::this_thread::sleep_for(std::chrono::microseconds(sleep_us));
    }
}

// Early-queue lead for display_timing presents: queue the buffer
// shortly before its desired time so SurfaceFlinger can latch it
// on the intended vsync, but not so early that the next output
// (one step later) can replace it in the mailbox before it latches.
// Uses the learned presentMargin when known, clamped to
// [1 ms, step/3]; 2 ms before anything is learned.
static uint64_t display_timing_lead_us(const ZerofgBridge *b) {
    if (b->present_strategy !=
        ZerofgBridge::PresentStrategy::kMailboxDisplayTiming) {
        return 0;
    }
    uint64_t lead = b->dt_present_margin_us ? b->dt_present_margin_us : 2000;
    if (lead < 1000) lead = 1000;
    uint64_t step = bridge_step_us(b);
    uint64_t cap = step ? step / 3 : 4000;
    if (cap < 1000) cap = 1000;
    if (lead > cap) lead = cap;
    return lead;
}

static uint32_t find_memory_type(ZerofgBridge *b, uint32_t type_bits,
                                 VkMemoryPropertyFlags properties) {
    VkPhysicalDeviceMemoryProperties mem_props = {};
    vkGetPhysicalDeviceMemoryProperties(b->physical_device, &mem_props);
    for (uint32_t i = 0; i < mem_props.memoryTypeCount; i++) {
        if ((type_bits & (1u << i)) &&
            (mem_props.memoryTypes[i].propertyFlags & properties) == properties) {
            return i;
        }
    }
    return UINT32_MAX;
}

// One barrier helper for the whole file. `old_layout` is the layout the
// image is actually in (tracked per image); the stage/access masks are
// chosen from the old/new layout pair. This is deliberately conservative:
// it over-synchronises rather than missing a hazard.
static void image_barrier(VkCommandBuffer cmd, VkImage image,
                          VkImageLayout old_layout, VkImageLayout new_layout) {
    if (old_layout == new_layout) return;
    VkPipelineStageFlags src_stage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    VkAccessFlags src_access = 0;
    switch (old_layout) {
        case VK_IMAGE_LAYOUT_UNDEFINED: break;
        case VK_IMAGE_LAYOUT_GENERAL:
            src_stage = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
            src_access = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            break;
        case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
            src_stage = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
            src_access = VK_ACCESS_SHADER_READ_BIT;
            break;
        case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
            src_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
            src_access = VK_ACCESS_TRANSFER_READ_BIT;
            break;
        case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
            src_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
            src_access = VK_ACCESS_TRANSFER_WRITE_BIT;
            break;
        default: break;
    }
    VkPipelineStageFlags dst_stage = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
    VkAccessFlags dst_access = 0;
    switch (new_layout) {
        case VK_IMAGE_LAYOUT_GENERAL:
            dst_stage = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
            dst_access = VK_ACCESS_SHADER_WRITE_BIT;
            break;
        case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
            dst_stage = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
            dst_access = VK_ACCESS_SHADER_READ_BIT;
            break;
        case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
            dst_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
            dst_access = VK_ACCESS_TRANSFER_READ_BIT;
            break;
        case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
            dst_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
            dst_access = VK_ACCESS_TRANSFER_WRITE_BIT;
            break;
        case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR:
            break;
        default: break;
    }
    VkImageMemoryBarrier barrier = {};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.srcAccessMask = src_access;
    barrier.dstAccessMask = dst_access;
    barrier.oldLayout = old_layout;
    barrier.newLayout = new_layout;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    barrier.subresourceRange.baseMipLevel = 0;
    barrier.subresourceRange.levelCount = 1;
    barrier.subresourceRange.baseArrayLayer = 0;
    barrier.subresourceRange.layerCount = 1;
    vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
}

static void destroy_image(ZerofgBridge *b, VkImage image, VkDeviceMemory memory, VkImageView view) {
    if (view != VK_NULL_HANDLE) vkDestroyImageView(b->device, view, nullptr);
    if (image != VK_NULL_HANDLE) vkDestroyImage(b->device, image, nullptr);
    if (memory != VK_NULL_HANDLE) vkFreeMemory(b->device, memory, nullptr);
}

static void release_slot(ZerofgBridge *b, ZerofgFrameSlot *slot) {
    if (!slot || !slot->in_use) return;
    // Order: views first, then image, then memory, then the buffer.
    // The RGB image is KEPT across slot reuse (record_convert only
    // recreates it on a size change): destroying + reallocating a
    // 720p/1080p image every frame was pure allocator churn in the
    // hot path. Caller must have waited the slot's generate fence
    // first (async path) so nothing in flight still reads it.
    // The descriptor set is pool-allocated and is NOT freed here; it is
    // re-written on the next use of this slot.
    if (slot->y_view != VK_NULL_HANDLE) vkDestroyImageView(b->device, slot->y_view, nullptr);
    if (slot->uv_view != VK_NULL_HANDLE) vkDestroyImageView(b->device, slot->uv_view, nullptr);
    if (slot->imported_image != VK_NULL_HANDLE) vkDestroyImage(b->device, slot->imported_image, nullptr);
    if (slot->imported_memory != VK_NULL_HANDLE) vkFreeMemory(b->device, slot->imported_memory, nullptr);
    if (slot->hardware_buffer) AHardwareBuffer_release(slot->hardware_buffer);
    VkImage rgb_image = slot->rgb_image;
    VkImageView rgb_view = slot->rgb_view;
    VkDeviceMemory rgb_memory = slot->rgb_memory;
    VkImageLayout rgb_layout = slot->rgb_layout;
    uint32_t rgb_width = slot->rgb_width;
    uint32_t rgb_height = slot->rgb_height;
    *slot = ZerofgFrameSlot{};
    slot->rgb_image = rgb_image;
    slot->rgb_view = rgb_view;
    slot->rgb_memory = rgb_memory;
    slot->rgb_layout = rgb_layout;
    slot->rgb_width = rgb_width;
    slot->rgb_height = rgb_height;
}

// Full teardown of a slot including its kept RGB image (destroy only).
static void destroy_slot(ZerofgBridge *b, ZerofgFrameSlot *slot) {
    release_slot(b, slot);
    destroy_image(b, slot->rgb_image, slot->rgb_memory, slot->rgb_view);
    slot->rgb_image = VK_NULL_HANDLE;
    slot->rgb_view = VK_NULL_HANDLE;
    slot->rgb_memory = VK_NULL_HANDLE;
}

// AHB format -> Vulkan multi-plane format + plane view formats.
// Returns false for anything we cannot convert (caller fails open).
struct AHBFormatInfo {
    VkFormat vk_format = VK_FORMAT_UNDEFINED;
    VkFormat plane0_format = VK_FORMAT_UNDEFINED;  // Y
    VkFormat plane1_format = VK_FORMAT_UNDEFINED;  // interleaved UV
    bool is_10bit = false;
};

static bool ahb_format_info(int32_t ahb_format, AHBFormatInfo *out) {
    if (ahb_format == AHARDWAREBUFFER_FORMAT_YCbCr_420_888) {
        out->vk_format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
        out->plane0_format = VK_FORMAT_R8_UNORM;
        out->plane1_format = VK_FORMAT_R8G8_UNORM;
        out->is_10bit = false;
        return true;
    }
#ifdef AHARDWAREBUFFER_FORMAT_YCbCr_P010
    if (ahb_format == AHARDWAREBUFFER_FORMAT_YCbCr_P010) {
        out->vk_format = VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16;
        out->plane0_format = VK_FORMAT_R16_UNORM;
        out->plane1_format = VK_FORMAT_R16G16_UNORM;
        out->is_10bit = true;
        return true;
    }
#endif
    return false;
}

// Vulkan format -> plane view formats. Same table as
// ahb_format_info(), keyed on the format the DRIVER reports for the
// buffer (see import_frame). Only 2-plane 4:2:0 formats: the
// conversion shader samples exactly two planes (Y + interleaved UV).
static bool vk_format_info(VkFormat vk_format, AHBFormatInfo *out) {
    if (vk_format == VK_FORMAT_G8_B8R8_2PLANE_420_UNORM) {
        out->vk_format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
        out->plane0_format = VK_FORMAT_R8_UNORM;
        out->plane1_format = VK_FORMAT_R8G8_UNORM;
        out->is_10bit = false;
        return true;
    }
    if (vk_format == VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16) {
        out->vk_format = VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16;
        out->plane0_format = VK_FORMAT_R16_UNORM;
        out->plane1_format = VK_FORMAT_R16G16_UNORM;
        out->is_10bit = true;
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Step 4.1 — Vulkan device. Follows INTEGRATION.md §1-2.
// ---------------------------------------------------------------------------

static ZerofgBridgeStatus create_swapchain(ZerofgBridge *b, VkSwapchainKHR old_swapchain);

static ZerofgBridgeStatus create_vulkan_device(ZerofgBridge *b) {
    VkApplicationInfo app = {};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "chiaki-zerofg";
    app.apiVersion = VK_API_VERSION_1_3;

    const char *instance_exts[] = {
        VK_KHR_SURFACE_EXTENSION_NAME,
        VK_KHR_ANDROID_SURFACE_EXTENSION_NAME,
    };
    VkInstanceCreateInfo ici = {};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = 2;
    ici.ppEnabledExtensionNames = instance_exts;

    VkResult r = vkCreateInstance(&ici, nullptr, &b->instance);
    if (r != VK_SUCCESS) {
        ZFG_LOGE("vkCreateInstance failed: %s", vk_result_string(r));
        return ZerofgBridgeStatus::kVulkanError;
    }

    // Resolve the instance-level entry points we need.
    b->vkCreateAndroidSurfaceKHR_ = reinterpret_cast<PFN_vkCreateAndroidSurfaceKHR>(
        vkGetInstanceProcAddr(b->instance, "vkCreateAndroidSurfaceKHR"));
    b->vkGetPhysicalDeviceSurfaceSupportKHR_ = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceSupportKHR>(
        vkGetInstanceProcAddr(b->instance, "vkGetPhysicalDeviceSurfaceSupportKHR"));
    b->vkGetPhysicalDeviceSurfaceCapabilitiesKHR_ = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR>(
        vkGetInstanceProcAddr(b->instance, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR"));
    b->vkGetPhysicalDeviceSurfaceFormatsKHR_ = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceFormatsKHR>(
        vkGetInstanceProcAddr(b->instance, "vkGetPhysicalDeviceSurfaceFormatsKHR"));
    b->vkGetPhysicalDeviceSurfacePresentModesKHR_ = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfacePresentModesKHR>(
        vkGetInstanceProcAddr(b->instance, "vkGetPhysicalDeviceSurfacePresentModesKHR"));
    if (!b->vkCreateAndroidSurfaceKHR_ || !b->vkGetPhysicalDeviceSurfaceSupportKHR_ ||
        !b->vkGetPhysicalDeviceSurfaceCapabilitiesKHR_ || !b->vkGetPhysicalDeviceSurfaceFormatsKHR_ ||
        !b->vkGetPhysicalDeviceSurfacePresentModesKHR_) {
        ZFG_LOGE("surface entry points missing from the Vulkan loader");
        return ZerofgBridgeStatus::kUnsupported;
    }

    VkAndroidSurfaceCreateInfoKHR surface_info = {};
    surface_info.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
    surface_info.window = b->window;
    r = b->vkCreateAndroidSurfaceKHR_(b->instance, &surface_info, nullptr, &b->surface);
    if (r != VK_SUCCESS) {
        ZFG_LOGE("vkCreateAndroidSurfaceKHR failed: %s", vk_result_string(r));
        return ZerofgBridgeStatus::kVulkanError;
    }

    // Physical device: first one with API >= 1.3, a graphics+compute
    // queue that can present on our surface, and the swapchain +
    // Android-external-memory device extensions.
    uint32_t pd_count = 0;
    vkEnumeratePhysicalDevices(b->instance, &pd_count, nullptr);
    if (pd_count == 0) return ZerofgBridgeStatus::kUnsupported;
    std::vector<VkPhysicalDevice> pds(pd_count);
    vkEnumeratePhysicalDevices(b->instance, &pd_count, pds.data());
    const char *device_exts[] = {
        VK_KHR_SWAPCHAIN_EXTENSION_NAME,
        VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME,
    };
    // Optional vsync-feedback extensions, checked on the chosen
    // device below. Names are string literals so this does not
    // depend on header vintage.
    bool ext_present_id = false, ext_present_wait = false;
    bool ext_display_timing = false, ext_present_timing = false;
    for (VkPhysicalDevice pd : pds) {
        VkPhysicalDeviceProperties props = {};
        vkGetPhysicalDeviceProperties(pd, &props);
        if (props.apiVersion < VK_API_VERSION_1_3) continue;

        uint32_t ext_count = 0;
        vkEnumerateDeviceExtensionProperties(pd, nullptr, &ext_count, nullptr);
        std::vector<VkExtensionProperties> exts(ext_count);
        vkEnumerateDeviceExtensionProperties(pd, nullptr, &ext_count, exts.data());
        bool have_swapchain = false, have_ahb = false;
        for (const auto &e : exts) {
            if (strcmp(e.extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME) == 0) have_swapchain = true;
            if (strcmp(e.extensionName, VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME) == 0) have_ahb = true;
        }
        if (!have_swapchain || !have_ahb) continue;

        uint32_t qf_count = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(pd, &qf_count, nullptr);
        std::vector<VkQueueFamilyProperties> qfs(qf_count);
        vkGetPhysicalDeviceQueueFamilyProperties(pd, &qf_count, qfs.data());
        for (uint32_t i = 0; i < qf_count; i++) {
            if ((qfs[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) !=
                (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) {
                continue;
            }
            VkBool32 present = VK_FALSE;
            if (b->vkGetPhysicalDeviceSurfaceSupportKHR_(pd, i, b->surface, &present) != VK_SUCCESS ||
                !present) {
                continue;
            }
            b->physical_device = pd;
            b->queue_family_index = i;
            break;
        }
        if (b->physical_device != VK_NULL_HANDLE) break;
    }
    if (b->physical_device == VK_NULL_HANDLE) {
        ZFG_LOGE("no physical device with Vulkan 1.3 + present + AHB import");
        return ZerofgBridgeStatus::kUnsupported;
    }

    {
        uint32_t ext_count = 0;
        vkEnumerateDeviceExtensionProperties(b->physical_device, nullptr, &ext_count, nullptr);
        std::vector<VkExtensionProperties> exts(ext_count);
        vkEnumerateDeviceExtensionProperties(b->physical_device, nullptr, &ext_count, exts.data());
        for (const auto &e : exts) {
            if (strcmp(e.extensionName, "VK_KHR_present_id") == 0) ext_present_id = true;
            if (strcmp(e.extensionName, "VK_KHR_present_wait") == 0) ext_present_wait = true;
            if (strcmp(e.extensionName, "VK_GOOGLE_display_timing") == 0) ext_display_timing = true;
            if (strcmp(e.extensionName, "VK_EXT_present_timing") == 0) ext_present_timing = true;
        }
        ZFG_LOGI("vsync feedback extensions: present_id %s present_wait %s "
                 "display_timing %s present_timing %s",
                 ext_present_id ? "yes" : "no", ext_present_wait ? "yes" : "no",
                 ext_display_timing ? "yes" : "no", ext_present_timing ? "yes" : "no");
    }

    // Check the YCbCr formats we need are samplable on this device.
    // (NV12 is the common case; P010 is checked too so a 10-bit stream
    // fails open at startup instead of mid-stream.)
    const VkFormat need_formats[] = {
        VK_FORMAT_G8_B8R8_2PLANE_420_UNORM,
        VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16,
    };
    for (VkFormat f : need_formats) {
        VkFormatProperties fp = {};
        vkGetPhysicalDeviceFormatProperties(b->physical_device, f, &fp);
        if ((fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) == 0) {
            ZFG_LOGE("YCbCr format %d is not samplable on this device", (int)f);
            return ZerofgBridgeStatus::kUnsupported;
        }
    }

    // Logical device: enable exactly what ZeroFG needs, and record
    // exactly what was enabled in zerofg::Capabilities (INTEGRATION.md §2).
    // Required: synchronization2 + shaderStorageImageExtendedFormats.
    // The subgroup fields in Capabilities are filled from the real
    // subgroup properties below; everything else stays at its default.
    VkPhysicalDeviceVulkan13Features features13 = {};
    features13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    features13.synchronization2 = VK_TRUE;
    // samplerYcbcrConversion (Vulkan 1.1 core feature): required to
    // sample decoder buffers the driver exposes only as an opaque
    // externalFormat (vendor-private format, no VkFormat). Enabled
    // below only if the device reports support; without it those
    // buffers fail open exactly as before.
    VkPhysicalDeviceSamplerYcbcrConversionFeatures ycbcr_features = {};
    ycbcr_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES;
    features13.pNext = &ycbcr_features;
    // Present-id/wait feature structs (local ABI types above).
    // Chained only when both extensions are enumerated; enabled
    // only when the driver reports both features supported.
    ZfgPhysicalDevicePresentIdFeaturesKHR present_id_features = {};
    present_id_features.sType = (VkStructureType)1000294001;
    ZfgPhysicalDevicePresentWaitFeaturesKHR present_wait_features = {};
    present_wait_features.sType = (VkStructureType)1000248000;
    const bool want_present_wait = ext_present_id && ext_present_wait;
    if (want_present_wait) {
        ycbcr_features.pNext = &present_id_features;
        present_id_features.pNext = &present_wait_features;
    }
    VkPhysicalDeviceFeatures2 features2 = {};
    features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    features2.pNext = &features13;
    features2.features.shaderStorageImageExtendedFormats = VK_TRUE;
    // Query what is actually supported first: if the driver does not
    // support what we ask for, device creation must fail (not silently
    // run with the feature off while Capabilities claims it is on).
    VkPhysicalDeviceVulkan13Features supported13 = {};
    supported13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    VkPhysicalDeviceSamplerYcbcrConversionFeatures supported_ycbcr = {};
    supported_ycbcr.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES;
    supported13.pNext = &supported_ycbcr;
    ZfgPhysicalDevicePresentIdFeaturesKHR supported_present_id = {};
    supported_present_id.sType = (VkStructureType)1000294001;
    ZfgPhysicalDevicePresentWaitFeaturesKHR supported_present_wait = {};
    supported_present_wait.sType = (VkStructureType)1000248000;
    if (want_present_wait) {
        supported_ycbcr.pNext = &supported_present_id;
        supported_present_id.pNext = &supported_present_wait;
    }
    VkPhysicalDeviceFeatures2 supported2 = {};
    supported2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    supported2.pNext = &supported13;
    // On Android the Vulkan loader only exports 1.0 entry points
    // directly; 1.1+ functions must be loaded via
    // vkGetInstanceProcAddr (linking them directly fails with
    // "undefined symbol" in runs #28/#29).
    PFN_vkGetPhysicalDeviceFeatures2 pfn_get_features2 =
        reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(
            vkGetInstanceProcAddr(b->instance, "vkGetPhysicalDeviceFeatures2"));
    if(!pfn_get_features2)
    {
        ZFG_LOGE("vkGetPhysicalDeviceFeatures2 not available");
        return ZerofgBridgeStatus::kUnsupported;
    }
    pfn_get_features2(b->physical_device, &supported2);
    if (!supported13.synchronization2 || !supported2.features.shaderStorageImageExtendedFormats) {
        ZFG_LOGE("device lacks synchronization2 or shaderStorageImageExtendedFormats");
        return ZerofgBridgeStatus::kUnsupported;
    }
    b->ycbcr_conversion_supported = supported_ycbcr.samplerYcbcrConversion == VK_TRUE;
    const bool present_wait_supported = want_present_wait &&
        supported_present_id.presentId == VK_TRUE &&
        supported_present_wait.presentWait == VK_TRUE;
    if (present_wait_supported) {
        present_id_features.presentId = VK_TRUE;
        present_wait_features.presentWait = VK_TRUE;
    } else if (want_present_wait) {
        // Extensions enumerated but features not supported: unchain
        // so device creation never asks for an unsupported feature.
        ycbcr_features.pNext = nullptr;
    }
    ZFG_LOGI("present_wait: %s", present_wait_supported ? "enabled" : "unavailable");
    // display_timing has no feature struct: enumerated = usable.
    // It is the preferred present strategy (MAILBOX + desired
    // present times); FIFO is the fallback when it is absent.
    ZFG_LOGI("display_timing: %s", ext_display_timing
                 ? "available, MAILBOX+desiredPresentTime preferred"
                 : "unavailable, FIFO fallback");
    ycbcr_features.samplerYcbcrConversion =
        b->ycbcr_conversion_supported ? VK_TRUE : VK_FALSE;
    ZFG_LOGI("samplerYcbcrConversion supported: %s",
             b->ycbcr_conversion_supported ? "yes" : "no");

    float queue_priority = 1.0f;
    VkDeviceQueueCreateInfo qci = {};
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = b->queue_family_index;
    qci.queueCount = 1;
    qci.pQueuePriorities = &queue_priority;
    std::vector<const char *> enabled_exts(device_exts, device_exts + 2);
    if (present_wait_supported) {
        enabled_exts.push_back("VK_KHR_present_id");
        enabled_exts.push_back("VK_KHR_present_wait");
    }
    if (ext_display_timing) enabled_exts.push_back("VK_GOOGLE_display_timing");
    VkDeviceCreateInfo dci = {};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.pNext = &features2;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = (uint32_t)enabled_exts.size();
    dci.ppEnabledExtensionNames = enabled_exts.data();
    r = vkCreateDevice(b->physical_device, &dci, nullptr, &b->device);
    bool optional_exts_enabled = dci.enabledExtensionCount > 2;
    if (r != VK_SUCCESS && optional_exts_enabled) {
        // Optional extensions must never cost us the bridge: retry
        // once without them (unchain features, base extensions).
        // Present strategy then falls back to FIFO.
        ZFG_LOGE("vkCreateDevice with optional present extensions failed: %s; "
                 "retrying without (FIFO fallback)",
                 vk_result_string(r));
        ycbcr_features.pNext = nullptr;
        dci.enabledExtensionCount = 2;
        r = vkCreateDevice(b->physical_device, &dci, nullptr, &b->device);
        if (r == VK_SUCCESS) optional_exts_enabled = false;
    }
    if (r != VK_SUCCESS) {
        ZFG_LOGE("vkCreateDevice failed: %s", vk_result_string(r));
        return ZerofgBridgeStatus::kVulkanError;
    }
    if (present_wait_supported && optional_exts_enabled) {
        b->vkWaitForPresentKHR_ = reinterpret_cast<ZfgPFN_vkWaitForPresentKHR>(
            vkGetDeviceProcAddr(b->device, "vkWaitForPresentKHR"));
        b->present_wait_enabled = b->vkWaitForPresentKHR_ != nullptr;
        if (!b->present_wait_enabled)
            ZFG_LOGE("vkWaitForPresentKHR missing despite extension; sleep pacing");
    }
    if (ext_display_timing && optional_exts_enabled) {
        b->vkGetRefreshCycleDurationGOOGLE_ =
            reinterpret_cast<ZfgPFN_vkGetRefreshCycleDurationGOOGLE>(
                vkGetDeviceProcAddr(b->device, "vkGetRefreshCycleDurationGOOGLE"));
        b->vkGetPastPresentationTimingGOOGLE_ =
            reinterpret_cast<ZfgPFN_vkGetPastPresentationTimingGOOGLE>(
                vkGetDeviceProcAddr(b->device, "vkGetPastPresentationTimingGOOGLE"));
        b->display_timing_enabled = b->vkGetRefreshCycleDurationGOOGLE_ != nullptr &&
                                    b->vkGetPastPresentationTimingGOOGLE_ != nullptr;
        if (!b->display_timing_enabled)
            ZFG_LOGE("display_timing entry points missing despite extension; "
                     "FIFO fallback");
    }
    vkGetDeviceQueue(b->device, b->queue_family_index, 0, &b->queue);

    // Device-level entry point for AHB import.
    b->vkGetAndroidHardwareBufferPropertiesANDROID_ =
        reinterpret_cast<PFN_vkGetAndroidHardwareBufferPropertiesANDROID>(
            vkGetDeviceProcAddr(b->device, "vkGetAndroidHardwareBufferPropertiesANDROID"));
    if (!b->vkGetAndroidHardwareBufferPropertiesANDROID_) {
        ZFG_LOGE("vkGetAndroidHardwareBufferPropertiesANDROID missing");
        return ZerofgBridgeStatus::kUnsupported;
    }
    b->vkCreateSamplerYcbcrConversion_ =
        reinterpret_cast<PFN_vkCreateSamplerYcbcrConversion>(
            vkGetDeviceProcAddr(b->device, "vkCreateSamplerYcbcrConversion"));
    b->vkDestroySamplerYcbcrConversion_ =
        reinterpret_cast<PFN_vkDestroySamplerYcbcrConversion>(
            vkGetDeviceProcAddr(b->device, "vkDestroySamplerYcbcrConversion"));
    if (!b->vkCreateSamplerYcbcrConversion_ || !b->vkDestroySamplerYcbcrConversion_) {
        // Not fatal: plane-format buffers still work. External-format
        // buffers will fail open with a clear log line.
        ZFG_LOGE("vkCreateSamplerYcbcrConversion missing; external-format buffers unsupported");
        b->ycbcr_conversion_supported = false;
    }

    VkCommandPoolCreateInfo pci = {};
    pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = b->queue_family_index;
    r = vkCreateCommandPool(b->device, &pci, nullptr, &b->command_pool);
    if (r != VK_SUCCESS) {
        ZFG_LOGE("vkCreateCommandPool failed: %s", vk_result_string(r));
        return ZerofgBridgeStatus::kVulkanError;
    }

    // One fence per frame context, created signalled so the first use
    // never waits. Present ring: one semaphore pair + fence per slot.
    for (int i = 0; i < 3; i++) {
        VkFenceCreateInfo fci = {};
        fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        r = vkCreateFence(b->device, &fci, nullptr, &b->context_fences[i]);
        if (r != VK_SUCCESS) return ZerofgBridgeStatus::kVulkanError;
    }
    VkSemaphoreCreateInfo sci = {};
    sci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    for (int i = 0; i < ZerofgBridge::kPresentSlotCount; i++) {
        auto &ps = b->present_slots[i];
        r = vkCreateSemaphore(b->device, &sci, nullptr, &ps.image_available);
        if (r != VK_SUCCESS) return ZerofgBridgeStatus::kVulkanError;
        r = vkCreateSemaphore(b->device, &sci, nullptr, &ps.render_finished);
        if (r != VK_SUCCESS) return ZerofgBridgeStatus::kVulkanError;
        VkFenceCreateInfo fci = {};
        fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        r = vkCreateFence(b->device, &fci, nullptr, &ps.fence);
        if (r != VK_SUCCESS) return ZerofgBridgeStatus::kVulkanError;
    }

    // GPU timestamp pool for convert/interpolate timing. Optional:
    // if the queue cannot timestamp, timing logs show convert/interp
    // as unavailable and everything else still works.
    {
        VkPhysicalDeviceProperties props = {};
        vkGetPhysicalDeviceProperties(b->physical_device, &props);
        b->timestamp_period_ns = props.limits.timestampPeriod;
        uint32_t qf_count = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(b->physical_device, &qf_count, nullptr);
        std::vector<VkQueueFamilyProperties> qfs(qf_count);
        vkGetPhysicalDeviceQueueFamilyProperties(b->physical_device, &qf_count, qfs.data());
        bool queue_timestamps = b->queue_family_index < qf_count &&
                                qfs[b->queue_family_index].timestampValidBits > 0;
        if (queue_timestamps && b->timestamp_period_ns > 0.0f) {
            VkQueryPoolCreateInfo qpci = {};
            qpci.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
            qpci.queryType = VK_QUERY_TYPE_TIMESTAMP;
            qpci.queryCount = 12;  // 3 contexts x 4
            if (vkCreateQueryPool(b->device, &qpci, nullptr, &b->timestamp_pool) == VK_SUCCESS) {
                b->timestamps_ok = true;
            }
        }
        ZFG_LOGI("GPU timestamps: %s (period %.1f ns)",
                 b->timestamps_ok ? "on" : "off", (double)b->timestamp_period_ns);
    }

    return ZerofgBridgeStatus::kOk;
}

// ---------------------------------------------------------------------------
// Step 4.2 — ZeroFG Interpolator. Real API usage; INTEGRATION.md §1-2.
// ---------------------------------------------------------------------------

static ZerofgBridgeStatus create_interpolator(ZerofgBridge *b) {
    zerofg::CreateInfo info;
    info.vulkan.instance = b->instance;
    info.vulkan.physical_device = b->physical_device;
    info.vulkan.device = b->device;
    info.vulkan.get_instance_proc_addr = vkGetInstanceProcAddr;
    info.mode = zerofg::Mode::kReallyZero;   // cheapest dense flow first
    info.backend = zerofg::Backend::kAuto;   // retry kCompat once on failure
    info.frame_context_count = b->config.frame_context_count;  // 3

    // Capabilities: filled from what create_vulkan_device() actually
    // enabled — never hard-coded "supported".
    info.capabilities.effective_api_version = VK_API_VERSION_1_3;
    info.capabilities.synchronization2_enabled = true;
    info.capabilities.shader_storage_image_extended_formats_enabled = true;
    // Subgroup facts, if the device reports them (optional; ZeroFG
    // treats 0 as "unknown" and does not use the fine pass).
    VkPhysicalDeviceSubgroupProperties subgroup = {};
    subgroup.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES;
    VkPhysicalDeviceProperties2 props2 = {};
    props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    props2.pNext = &subgroup;
    // Same proc-addr loading as Features2 above (see comment there):
    // subgroup info is optional, so if the function is unavailable
    // the subgroup fields just stay 0 = unknown.
    PFN_vkGetPhysicalDeviceProperties2 pfn_get_properties2 =
        reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
            vkGetInstanceProcAddr(b->instance, "vkGetPhysicalDeviceProperties2"));
    if(pfn_get_properties2)
        pfn_get_properties2(b->physical_device, &props2);
    if (subgroup.subgroupSize != 0) {
        info.capabilities.subgroup_size = subgroup.subgroupSize;
        info.capabilities.subgroup_supported_operations = subgroup.supportedOperations;
        info.capabilities.subgroup_supported_stages = subgroup.supportedStages;
    }

    zerofg::Status status = zerofg::Status::kSuccess;
    b->interpolator = zerofg::Interpolator::Create(info, &status);
    if (!b->interpolator) {
        if (status == zerofg::Status::kUnsupported) {
            // One retry on the portable backend, per INTEGRATION.md §1.
            info.backend = zerofg::Backend::kCompat;
            b->interpolator = zerofg::Interpolator::Create(info, &status);
        }
        if (!b->interpolator) {
            ZFG_LOGE("Interpolator::Create failed: %d", (int)status);
            return (status == zerofg::Status::kUnsupported)
                       ? ZerofgBridgeStatus::kUnsupported
                       : ZerofgBridgeStatus::kZeroFgError;
        }
    }
    b->interpolator_ready = false;
    // Ghosting note (2026-12-20): kReallyZero IS the ZeroFG 1.3
    // engine — HUD S.H.I.E.L.D., Motion R.A.N.G.E. (the character
    // halo fix) and Clean S.C.O.U.T. are always-on core mechanisms,
    // not CreateInfo knobs; there is no quality/perf field to tune
    // in the 1.3 API. Mode::kZero is the legacy 1.1 layered engine
    // (3-5x the GPU cost, worse lab scores than 1.2/1.3) — do not
    // switch to it for ghosting. Phase stays 0.5, input is the full
    // stream resolution (see generate_frame).
    ZFG_LOGI("interpolator ready: mode kReallyZero (ZeroFG 1.3 engine), "
             "backend %s, fg mode %s multiplier %.1fx phase %.3f, contexts %u",
             info.backend == zerofg::Backend::kCompat ? "kCompat" : "kAuto",
             bridge_manual_mode(b) ? "manual" : "adaptive",
             bridge_multiplier_tenths(b) / 10.0, (double)bridge_phase(b),
             info.frame_context_count);
    return ZerofgBridgeStatus::kOk;
}

// ---------------------------------------------------------------------------
// Swapchain. Created in create(), recreated in on_surface_changed()
// (only when extent/transform/format actually changed) and on
// VK_ERROR_OUT_OF_DATE_KHR. VK_SUBOPTIMAL_KHR alone never recreates:
// with preTransform=IDENTITY against a ROTATE_90 currentTransform the
// driver returns SUBOPTIMAL on EVERY present (Ashton's 2026-12-20
// 23:51 log: 10,242 recreates, skips 0, because SUBOPTIMAL set the
// stale flag and defeated the skip-unchanged check). SUBOPTIMAL means
// "presentable, but not optimal" — it can be presented indefinitely.
// ---------------------------------------------------------------------------

// display_timing runtime failure: disable it for the session (until
// a genuinely new window) and recreate as FIFO on the next present.
// Never fail-open: MAILBOX-without-timing / FIFO both still present.
static void disable_display_timing(ZerofgBridge *b, const char *reason) {
    if (!b->display_timing_fail_logged) {
        b->display_timing_fail_logged = true;
        ZFG_LOGE("display_timing failed (%s); falling back to FIFO", reason);
    }
    b->display_timing_disabled = true;
    if (b->present_strategy ==
        ZerofgBridge::PresentStrategy::kMailboxDisplayTiming) {
        b->present_strategy = ZerofgBridge::PresentStrategy::kMailboxPlain;
        b->swapchain_stale = true;  // next present recreates as FIFO
    }
}

// Learn the panel refresh duration from display_timing. Logged when
// it first appears or changes (panel rate switches 60/120 Hz), so
// the session log shows what grid desiredPresentTime anchors to.
static void query_refresh_duration(ZerofgBridge *b) {
    if (!b->display_timing_enabled || b->display_timing_disabled ||
        b->swapchain == VK_NULL_HANDLE ||
        !b->vkGetRefreshCycleDurationGOOGLE_) {
        return;
    }
    ZfgRefreshCycleDurationGOOGLE cycle = {};
    VkResult r = b->vkGetRefreshCycleDurationGOOGLE_(b->device, b->swapchain, &cycle);
    if (r != VK_SUCCESS) {
        disable_display_timing(b, "vkGetRefreshCycleDurationGOOGLE");
        return;
    }
    uint64_t refresh_us = cycle.refreshDuration / 1000;
    if (refresh_us < 1000 || refresh_us > 50000) {
        // Implausible refresh (1-50 ms covers 20-1000 Hz): treat as
        // a broken implementation rather than anchoring to nonsense.
        disable_display_timing(b, "implausible refresh duration");
        return;
    }
    if (b->refresh_duration_us == 0 ||
        (refresh_us > b->refresh_duration_us
             ? refresh_us - b->refresh_duration_us
             : b->refresh_duration_us - refresh_us) > 100) {
        ZFG_LOGI("display_timing refresh duration %.2f ms (%.1f Hz)",
                 refresh_us / 1000.0, 1000000.0 / (double)refresh_us);
    }
    b->refresh_duration_us = refresh_us;
}

// Poll past-presentation feedback: match actualPresentTime against
// the desired times we requested, learn presentMargin, and verify
// the clock domain. A desired-vs-actual offset over 500 ms cannot
// be vsync quantisation (refresh is <= 50 ms) — it means the
// driver's timestamps are not CLOCK_MONOTONIC, so desired times
// would be garbage: disable display_timing and fall back to FIFO.
static void poll_display_timing(ZerofgBridge *b) {
    if (b->present_strategy !=
            ZerofgBridge::PresentStrategy::kMailboxDisplayTiming ||
        !b->vkGetPastPresentationTimingGOOGLE_ ||
        b->swapchain == VK_NULL_HANDLE) {
        return;
    }
    uint32_t count = 0;
    VkResult r = b->vkGetPastPresentationTimingGOOGLE_(b->device, b->swapchain,
                                                       &count, nullptr);
    if (r != VK_SUCCESS && r != VK_INCOMPLETE) {
        disable_display_timing(b, "vkGetPastPresentationTimingGOOGLE");
        return;
    }
    if (count == 0) return;
    if (count > 256) count = 256;
    std::vector<ZfgPastPresentationTimingGOOGLE> timings(count);
    r = b->vkGetPastPresentationTimingGOOGLE_(b->device, b->swapchain, &count,
                                              timings.data());
    if (r != VK_SUCCESS && r != VK_INCOMPLETE) {
        disable_display_timing(b, "vkGetPastPresentationTimingGOOGLE");
        return;
    }
    for (uint32_t i = 0; i < count; i++) {
        const auto &t = timings[i];
        if (t.presentMargin > 0) {
            b->dt_present_margin_us = t.presentMargin / 1000;
            b->timing.dt_margin_sum_us += t.presentMargin / 1000;
            b->timing.dt_margin_n++;
        }
        // Match against the desired time we sent for this id.
        uint64_t desired_us = 0;
        for (const auto &d : b->desired_ring) {
            if (d.id == t.presentID && d.desired_us != 0) {
                desired_us = d.desired_us;
                break;
            }
        }
        if (desired_us == 0) continue;  // not ours / already aged out
        if (t.actualPresentTime == 0 || t.actualPresentTime == UINT64_MAX) {
            // Queued but never displayed (mailbox replacement), or
            // the driver's unknown sentinel.
            b->timing.dt_never_displayed++;
            continue;
        }
        int64_t err_us = (int64_t)(t.actualPresentTime / 1000) -
                         (int64_t)desired_us;
        if (err_us > 500000 || err_us < -500000) {
            disable_display_timing(b, "desired/actual clock mismatch");
            return;
        }
        b->timing.dt_err_sum_us += err_us;
        uint64_t abs_err = err_us < 0 ? (uint64_t)-err_us : (uint64_t)err_us;
        if (abs_err > b->timing.dt_err_max_abs_us)
            b->timing.dt_err_max_abs_us = abs_err;
        b->timing.dt_n++;
    }
}

static ZerofgBridgeStatus create_swapchain(ZerofgBridge *b, VkSwapchainKHR old_swapchain) {
    // Guard: after a failed surface change surface/swapchain are
    // null; querying caps on a null surface (or creating on a null
    // device/window) is invalid. Fail instead — callers fail open.
    if (!b || b->surface == VK_NULL_HANDLE || b->device == VK_NULL_HANDLE ||
        b->physical_device == VK_NULL_HANDLE || !b->window ||
        !b->vkGetPhysicalDeviceSurfaceCapabilitiesKHR_ ||
        !b->vkGetPhysicalDeviceSurfaceFormatsKHR_ ||
        !b->vkGetPhysicalDeviceSurfacePresentModesKHR_) {
        ZFG_LOGE("create_swapchain: null surface/device/window; failing open");
        if (b && b->device != VK_NULL_HANDLE && old_swapchain != VK_NULL_HANDLE)
            vkDestroySwapchainKHR(b->device, old_swapchain, nullptr);
        return ZerofgBridgeStatus::kVulkanError;
    }
    VkSurfaceCapabilitiesKHR caps = {};
    VkResult r = b->vkGetPhysicalDeviceSurfaceCapabilitiesKHR_(b->physical_device, b->surface, &caps);
    if (r != VK_SUCCESS) {
        ZFG_LOGE("create_swapchain: vkGetPhysicalDeviceSurfaceCapabilitiesKHR failed: %s",
                 vk_result_string(r));
        // Never leak the old swapchain: a leaked swapchain stays
        // connected to the window's BufferQueue and blocks the
        // fail-open stock decoder from ever showing a picture.
        if (old_swapchain != VK_NULL_HANDLE) vkDestroySwapchainKHR(b->device, old_swapchain, nullptr);
        return ZerofgBridgeStatus::kVulkanError;
    }

    uint32_t format_count = 0;
    b->vkGetPhysicalDeviceSurfaceFormatsKHR_(b->physical_device, b->surface, &format_count, nullptr);
    if (format_count == 0) {
        ZFG_LOGE("create_swapchain: surface reports no formats");
        if (old_swapchain != VK_NULL_HANDLE) vkDestroySwapchainKHR(b->device, old_swapchain, nullptr);
        return ZerofgBridgeStatus::kUnsupported;
    }
    std::vector<VkSurfaceFormatKHR> formats(format_count);
    b->vkGetPhysicalDeviceSurfaceFormatsKHR_(b->physical_device, b->surface, &format_count, formats.data());
    VkSurfaceFormatKHR chosen = formats[0];
    for (const auto &f : formats) {
        if (f.format == VK_FORMAT_B8G8R8A8_UNORM && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
            chosen = f;
            break;
        }
        if (f.format == VK_FORMAT_R8G8B8A8_UNORM && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
            chosen = f;
        }
    }

    uint32_t mode_count = 0;
    b->vkGetPhysicalDeviceSurfacePresentModesKHR_(b->physical_device, b->surface, &mode_count, nullptr);
    std::vector<VkPresentModeKHR> modes(mode_count);
    b->vkGetPhysicalDeviceSurfacePresentModesKHR_(b->physical_device, b->surface, &mode_count, modes.data());
    // Present strategy (see bridge fields for the log evidence):
    // MAILBOX + display_timing desiredPresentTime when available,
    // else FIFO at minimum image count, else MAILBOX cadence only
    // via the FIFO latency valve (prefer_mailbox, which is only set
    // in the FIFO fallback path).
    bool mailbox_available = false;
    for (VkPresentModeKHR m : modes) {
        if (m == VK_PRESENT_MODE_MAILBOX_KHR) mailbox_available = true;
    }
    VkPresentModeKHR present_mode = VK_PRESENT_MODE_FIFO_KHR;  // always available
    ZerofgBridge::PresentStrategy strategy =
        ZerofgBridge::PresentStrategy::kFifo;
    if (mailbox_available && b->display_timing_enabled &&
        !b->display_timing_disabled && !b->prefer_mailbox) {
        present_mode = VK_PRESENT_MODE_MAILBOX_KHR;
        strategy = ZerofgBridge::PresentStrategy::kMailboxDisplayTiming;
    } else if (mailbox_available && b->prefer_mailbox) {
        present_mode = VK_PRESENT_MODE_MAILBOX_KHR;
        strategy = ZerofgBridge::PresentStrategy::kMailboxPlain;
    }

    VkExtent2D extent = caps.currentExtent;
    if (extent.width == UINT32_MAX) {
        // Surface size not fixed by the platform: use the window size,
        // clamped to the surface's min/max.
        int32_t w = ANativeWindow_getWidth(b->window);
        int32_t h = ANativeWindow_getHeight(b->window);
        extent.width = std::clamp<uint32_t>((uint32_t)(w > 0 ? w : (int)b->width), caps.minImageExtent.width,
                                            caps.maxImageExtent.width);
        extent.height = std::clamp<uint32_t>((uint32_t)(h > 0 ? h : (int)b->height), caps.minImageExtent.height,
                                             caps.maxImageExtent.height);
    }

    // Image count: FIFO requests the minimum — on the S25+ that is
    // already 4 (max 64), so min+1 would only grow queue capacity
    // in exactly the direction Ashton's log showed adding latency
    // (capacity is not depth, but a paced producer should never be
    // given room to queue ~1 frame more than the panel drains).
    // MAILBOX keeps min+1: one image displayed, one queued with a
    // future desiredPresentTime, one being blitted into, plus
    // headroom so acquire never phase-locks against vsync.
    // Drivers may still hand back more images than requested.
    uint32_t image_count = present_mode == VK_PRESENT_MODE_FIFO_KHR
        ? caps.minImageCount : caps.minImageCount + 1;
    if (caps.maxImageCount > 0 && image_count > caps.maxImageCount) image_count = caps.maxImageCount;
    if (image_count == 0) image_count = 1;

    // Orientation: render in window orientation and let the compositor
    // rotate for display (preTransform = IDENTITY). The previous code
    // set preTransform = caps.currentTransform, which promises the
    // image is ALREADY rotated by that transform — but present_image()
    // blits unrotated. In landscape currentTransform is ROTATE_90/270
    // on a portrait-native panel, so the compositor displayed the
    // landscape frame rotated into a vertical, cropped/zoomed picture
    // (Ashton's 2026-12-20 test). IDENTITY costs a compositor rotation
    // but is correct in both orientations; rendering pre-rotated for
    // the perf win would need a rotated blit, not worth it here.
    VkSurfaceTransformFlagBitsKHR pre_transform = caps.currentTransform;
    if (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) {
        pre_transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    } else {
        ZFG_LOGI("create_swapchain: IDENTITY transform not supported (supported 0x%x), "
                 "falling back to currentTransform 0x%x",
                 (unsigned)caps.supportedTransforms, (unsigned)caps.currentTransform);
    }
    // Skip-unchanged fast path. surfaceChanged fires constantly in
    // landscape on the S25+ (Ashton's 2026-12-20 log: ~2 identical
    // recreates per real frame, 11k+ in one session), each one a
    // vkQueueWaitIdle + destroy/create in the middle of playback —
    // a hitch and latency source all by itself. If the existing
    // swapchain already matches extent/format/mode/transforms and
    // is not stale, keep it and return. Rotation changes the
    // extent/transform, so real changes still recreate below.
    if (old_swapchain != VK_NULL_HANDLE && !b->swapchain_stale &&
        extent.width == b->swapchain_extent.width &&
        extent.height == b->swapchain_extent.height &&
        chosen.format == b->swapchain_format &&
        present_mode == b->swapchain_present_mode &&
        pre_transform == b->swapchain_pre_transform &&
        caps.currentTransform == b->swapchain_current_transform) {
        b->swapchain = old_swapchain;
        b->present_strategy = strategy;
        b->swapchain_skips++;
        if (strategy ==
                ZerofgBridge::PresentStrategy::kMailboxDisplayTiming &&
            b->refresh_duration_us == 0) {
            query_refresh_duration(b);
        }
        if (b->swapchain_skips == 1 || b->swapchain_skips % 1000 == 0) {
            ZFG_LOGI("create_swapchain: unchanged (%ux%u), skipping recreate (skips %llu)",
                     extent.width, extent.height,
                     (unsigned long long)b->swapchain_skips);
        }
        return ZerofgBridgeStatus::kOk;
    }

    // Real recreate: drain the queue first so no async present blit
    // is still reading/writing the old swapchain's images when it is
    // retired/destroyed. Rare now (rotation, OUT_OF_DATE), so the
    // wait is acceptable; the per-frame path above never waits.
    if (old_swapchain != VK_NULL_HANDLE && b->queue != VK_NULL_HANDLE) {
        vkQueueWaitIdle(b->queue);
    }

    ZFG_LOGI("create_swapchain: stream %ux%u window %dx%d currentExtent %ux%u extent %ux%u "
             "currentTransform 0x%x preTransform 0x%x supportedTransforms 0x%x recreate=%d",
             b->width, b->height, ANativeWindow_getWidth(b->window),
             ANativeWindow_getHeight(b->window), caps.currentExtent.width,
             caps.currentExtent.height, extent.width, extent.height,
             (unsigned)caps.currentTransform, (unsigned)pre_transform,
             (unsigned)caps.supportedTransforms, old_swapchain != VK_NULL_HANDLE ? 1 : 0);

    VkSwapchainCreateInfoKHR sci = {};
    sci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    sci.surface = b->surface;
    sci.minImageCount = image_count;
    sci.imageFormat = chosen.format;
    sci.imageColorSpace = chosen.colorSpace;
    sci.imageExtent = extent;
    sci.imageArrayLayers = 1;
    sci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    sci.preTransform = pre_transform;
    sci.compositeAlpha = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    sci.presentMode = present_mode;
    sci.clipped = VK_TRUE;
    sci.oldSwapchain = old_swapchain;
    r = vkCreateSwapchainKHR(b->device, &sci, nullptr, &b->swapchain);
    if (r != VK_SUCCESS) {
        ZFG_LOGE("vkCreateSwapchainKHR failed: %s (extent %ux%u format %d mode %d)",
                 vk_result_string(r), extent.width, extent.height,
                 (int)chosen.format, (int)present_mode);
        b->swapchain = VK_NULL_HANDLE;
        // Destroy the old swapchain too (see above): leaking it keeps
        // the window connected to Vulkan and the fail-open stock
        // decoder then renders into a window it cannot own — black
        // screen even after fail-open (seen 2026-12-20).
        if (old_swapchain != VK_NULL_HANDLE) vkDestroySwapchainKHR(b->device, old_swapchain, nullptr);
        return ZerofgBridgeStatus::kVulkanError;
    }
    if (old_swapchain != VK_NULL_HANDLE) vkDestroySwapchainKHR(b->device, old_swapchain, nullptr);

    b->swapchain_format = chosen.format;
    b->swapchain_extent = extent;
    b->swapchain_present_mode = present_mode;
    b->present_strategy = strategy;
    b->swapchain_pre_transform = pre_transform;
    b->swapchain_current_transform = caps.currentTransform;
    uint32_t count = 0;
    vkGetSwapchainImagesKHR(b->device, b->swapchain, &count, nullptr);
    b->swapchain_images.resize(count);
    vkGetSwapchainImagesKHR(b->device, b->swapchain, &count, b->swapchain_images.data());
    b->swapchain_stale = false;
    b->swapchain_creates++;
    ZFG_LOGI("swapchain created: %ux%u format %d mode %d (%s) images %u (caps min %u max %u) "
             "fg mode %s multiplier %.1fx",
             extent.width, extent.height, (int)chosen.format, (int)present_mode,
             present_strategy_string(strategy),
             count, caps.minImageCount, caps.maxImageCount,
             bridge_manual_mode(b) ? "manual" : "adaptive",
             bridge_multiplier_tenths(b) / 10.0);
    if (strategy == ZerofgBridge::PresentStrategy::kMailboxDisplayTiming) {
        query_refresh_duration(b);
    }
    return ZerofgBridgeStatus::kOk;
}

// ---------------------------------------------------------------------------
// YUV -> RGB conversion pipeline (yuv2rgb.comp).
// ---------------------------------------------------------------------------

static ZerofgBridgeStatus create_convert_pipeline(ZerofgBridge *b) {
    // The SPIR-V header is generated at build time by ZeroFG's
    // tools/compile_vulkan13_shader.py (see the CMake patch). The
    // script emits only the array (no _size variable — ZeroFG's own
    // code uses sizeof(array) too), so codeSize is sizeof() of it.
    VkShaderModuleCreateInfo smci = {};
    smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smci.codeSize = sizeof(chiaki_yuv2rgb_spv);
    smci.pCode = chiaki_yuv2rgb_spv;
    VkResult r = vkCreateShaderModule(b->device, &smci, nullptr, &b->convert_shader);
    if (r != VK_SUCCESS) {
        ZFG_LOGE("convert shader module failed: %s", vk_result_string(r));
        return ZerofgBridgeStatus::kVulkanError;
    }

    VkDescriptorSetLayoutBinding bindings[3] = {};
    bindings[0].binding = 0;
    bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bindings[0].descriptorCount = 1;
    bindings[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    bindings[1].binding = 1;
    bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bindings[1].descriptorCount = 1;
    bindings[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    bindings[2].binding = 2;
    bindings[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    bindings[2].descriptorCount = 1;
    bindings[2].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    VkDescriptorSetLayoutCreateInfo dlci = {};
    dlci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dlci.bindingCount = 3;
    dlci.pBindings = bindings;
    r = vkCreateDescriptorSetLayout(b->device, &dlci, nullptr, &b->convert_layout);
    if (r != VK_SUCCESS) return ZerofgBridgeStatus::kVulkanError;

    VkPushConstantRange push = {};
    push.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    push.offset = 0;
    push.size = sizeof(YuvPushConstants);
    VkPipelineLayoutCreateInfo plci = {};
    plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &b->convert_layout;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &push;
    r = vkCreatePipelineLayout(b->device, &plci, nullptr, &b->convert_pipeline_layout);
    if (r != VK_SUCCESS) return ZerofgBridgeStatus::kVulkanError;

    VkComputePipelineCreateInfo cpci = {};
    cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.stage.module = b->convert_shader;
    cpci.stage.pName = "main";
    cpci.layout = b->convert_pipeline_layout;
    r = vkCreateComputePipelines(b->device, VK_NULL_HANDLE, 1, &cpci, nullptr, &b->convert_pipeline);
    if (r != VK_SUCCESS) {
        ZFG_LOGE("convert compute pipeline failed: %s", vk_result_string(r));
        return ZerofgBridgeStatus::kVulkanError;
    }

    VkSamplerCreateInfo sci = {};
    sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sci.magFilter = VK_FILTER_NEAREST;
    sci.minFilter = VK_FILTER_NEAREST;
    sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    r = vkCreateSampler(b->device, &sci, nullptr, &b->convert_sampler);
    if (r != VK_SUCCESS) return ZerofgBridgeStatus::kVulkanError;

    VkDescriptorPoolSize pool_sizes[2] = {};
    pool_sizes[0].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    pool_sizes[0].descriptorCount = 6;  // 2 per set x 3 sets
    pool_sizes[1].type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    pool_sizes[1].descriptorCount = 3;  // 1 per set x 3 sets
    VkDescriptorPoolCreateInfo dpci = {};
    dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpci.maxSets = 3;
    dpci.poolSizeCount = 2;
    dpci.pPoolSizes = pool_sizes;
    r = vkCreateDescriptorPool(b->device, &dpci, nullptr, &b->convert_pool);
    if (r != VK_SUCCESS) return ZerofgBridgeStatus::kVulkanError;

    VkDescriptorSetLayout layouts[3] = {b->convert_layout, b->convert_layout, b->convert_layout};
    VkDescriptorSetAllocateInfo dsai = {};
    dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsai.descriptorPool = b->convert_pool;
    dsai.descriptorSetCount = 3;
    dsai.pSetLayouts = layouts;
    r = vkAllocateDescriptorSets(b->device, &dsai, b->convert_sets);
    if (r != VK_SUCCESS) return ZerofgBridgeStatus::kVulkanError;
    for (int i = 0; i < 3; i++) b->slots[i].convert_set = b->convert_sets[i];

    return ZerofgBridgeStatus::kOk;
}

// ---------------------------------------------------------------------------
// External-format YUV -> RGB pipeline (yuv2rgb_external.comp).
//
// For decoder buffers with no VkFormat, only an opaque externalFormat
// (vendor-private gralloc format 0x7FA30C06 on Ashton's S25+ — the
// driver reported "format undefined" on 2026-12-20, which is why the
// plane path can never import them). The GPU converts YCbCr -> RGB
// in hardware via a VkSamplerYcbcrConversion built from the driver's
// suggested model/range/offsets. Built lazily on the first such
// frame because the externalFormat value comes from the buffer
// itself; cached afterwards (it cannot change mid-stream — if it
// somehow does, we fail open rather than rebuild under live slots).
// ---------------------------------------------------------------------------

static ZerofgBridgeStatus ensure_external_pipeline(
    ZerofgBridge *b, const VkAndroidHardwareBufferFormatPropertiesANDROID *format_props) {
    if (b->external_pipeline != VK_NULL_HANDLE) {
        if (b->external_format_value == format_props->externalFormat)
            return ZerofgBridgeStatus::kOk;
        ZFG_LOGE("externalFormat changed mid-stream (0x%llx -> 0x%llx); failing open",
                 (unsigned long long)b->external_format_value,
                 (unsigned long long)format_props->externalFormat);
        return ZerofgBridgeStatus::kUnsupported;
    }
    if (!b->ycbcr_conversion_supported) {
        ZFG_LOGE("external-format buffer but samplerYcbcrConversion unsupported on this device");
        return ZerofgBridgeStatus::kUnsupported;
    }
    if ((format_props->formatFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) == 0) {
        ZFG_LOGE("external format 0x%llx is not samplable (formatFeatures 0x%x)",
                 (unsigned long long)format_props->externalFormat,
                 (unsigned)format_props->formatFeatures);
        return ZerofgBridgeStatus::kUnsupported;
    }
    // Chroma filtering: LINEAR only if the driver advertises it for
    // YCbCr conversion; the sampler's mag/min filter must match the
    // conversion's chromaFilter.
    VkFilter chroma_filter =
        (format_props->formatFeatures &
         VK_FORMAT_FEATURE_SAMPLED_IMAGE_YCBCR_CONVERSION_LINEAR_FILTER_BIT)
            ? VK_FILTER_LINEAR
            : VK_FILTER_NEAREST;

    VkExternalFormatANDROID external_format = {};
    external_format.sType = VK_STRUCTURE_TYPE_EXTERNAL_FORMAT_ANDROID;
    external_format.externalFormat = format_props->externalFormat;
    VkSamplerYcbcrConversionCreateInfo conversion_info = {};
    conversion_info.sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_CREATE_INFO;
    conversion_info.pNext = &external_format;
    conversion_info.format = VK_FORMAT_UNDEFINED;  // external format instead
    conversion_info.ycbcrModel = format_props->suggestedYcbcrModel;
    conversion_info.ycbcrRange = format_props->suggestedYcbcrRange;
    conversion_info.components = format_props->samplerYcbcrConversionComponents;
    conversion_info.xChromaOffset = format_props->suggestedXChromaOffset;
    conversion_info.yChromaOffset = format_props->suggestedYChromaOffset;
    conversion_info.chromaFilter = chroma_filter;
    conversion_info.forceExplicitReconstruction = VK_FALSE;
    VkResult r = b->vkCreateSamplerYcbcrConversion_(b->device, &conversion_info, nullptr,
                                                    &b->external_conversion);
    if (r != VK_SUCCESS) {
        ZFG_LOGE("vkCreateSamplerYcbcrConversion failed: %s (externalFormat 0x%llx)",
                 vk_result_string(r), (unsigned long long)format_props->externalFormat);
        return ZerofgBridgeStatus::kVulkanError;
    }

    VkSamplerYcbcrConversionInfo sampler_conversion = {};
    sampler_conversion.sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO;
    sampler_conversion.conversion = b->external_conversion;
    VkSamplerCreateInfo sci = {};
    sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sci.pNext = &sampler_conversion;
    sci.magFilter = chroma_filter;
    sci.minFilter = chroma_filter;
    sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    r = vkCreateSampler(b->device, &sci, nullptr, &b->external_sampler);
    if (r != VK_SUCCESS) {
        ZFG_LOGE("external sampler creation failed: %s", vk_result_string(r));
        return ZerofgBridgeStatus::kVulkanError;
    }

    VkShaderModuleCreateInfo smci = {};
    smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smci.codeSize = sizeof(chiaki_yuv2rgb_external_spv);
    smci.pCode = chiaki_yuv2rgb_external_spv;
    r = vkCreateShaderModule(b->device, &smci, nullptr, &b->external_shader);
    if (r != VK_SUCCESS) {
        ZFG_LOGE("external convert shader module failed: %s", vk_result_string(r));
        return ZerofgBridgeStatus::kVulkanError;
    }

    // Binding 0 carries the conversion sampler as an IMMUTABLE
    // sampler (required for YCbCr conversion). Binding 2 is the RGB
    // storage image, same as the plane path; there is no binding 1.
    VkDescriptorSetLayoutBinding bindings[2] = {};
    bindings[0].binding = 0;
    bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bindings[0].descriptorCount = 1;
    bindings[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    bindings[0].pImmutableSamplers = &b->external_sampler;
    bindings[1].binding = 2;
    bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    bindings[1].descriptorCount = 1;
    bindings[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    VkDescriptorSetLayoutCreateInfo dlci = {};
    dlci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dlci.bindingCount = 2;
    dlci.pBindings = bindings;
    r = vkCreateDescriptorSetLayout(b->device, &dlci, nullptr, &b->external_layout);
    if (r != VK_SUCCESS) {
        ZFG_LOGE("external descriptor layout failed: %s", vk_result_string(r));
        return ZerofgBridgeStatus::kVulkanError;
    }

    VkPushConstantRange push = {};
    push.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    push.offset = 0;
    push.size = sizeof(YuvPushConstants);
    VkPipelineLayoutCreateInfo plci = {};
    plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &b->external_layout;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &push;
    r = vkCreatePipelineLayout(b->device, &plci, nullptr, &b->external_pipeline_layout);
    if (r != VK_SUCCESS) {
        ZFG_LOGE("external pipeline layout failed: %s", vk_result_string(r));
        return ZerofgBridgeStatus::kVulkanError;
    }

    VkComputePipelineCreateInfo cpci = {};
    cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.stage.module = b->external_shader;
    cpci.stage.pName = "main";
    cpci.layout = b->external_pipeline_layout;
    r = vkCreateComputePipelines(b->device, VK_NULL_HANDLE, 1, &cpci, nullptr,
                                 &b->external_pipeline);
    if (r != VK_SUCCESS) {
        ZFG_LOGE("external convert compute pipeline failed: %s", vk_result_string(r));
        return ZerofgBridgeStatus::kVulkanError;
    }

    VkDescriptorPoolSize pool_sizes[2] = {};
    pool_sizes[0].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    pool_sizes[0].descriptorCount = 3;  // 1 per set x 3 sets
    pool_sizes[1].type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    pool_sizes[1].descriptorCount = 3;
    VkDescriptorPoolCreateInfo dpci = {};
    dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpci.maxSets = 3;
    dpci.poolSizeCount = 2;
    dpci.pPoolSizes = pool_sizes;
    r = vkCreateDescriptorPool(b->device, &dpci, nullptr, &b->external_pool);
    if (r != VK_SUCCESS) {
        ZFG_LOGE("external descriptor pool failed: %s", vk_result_string(r));
        return ZerofgBridgeStatus::kVulkanError;
    }

    VkDescriptorSetLayout layouts[3] = {b->external_layout, b->external_layout,
                                        b->external_layout};
    VkDescriptorSetAllocateInfo dsai = {};
    dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsai.descriptorPool = b->external_pool;
    dsai.descriptorSetCount = 3;
    dsai.pSetLayouts = layouts;
    r = vkAllocateDescriptorSets(b->device, &dsai, b->external_convert_sets);
    if (r != VK_SUCCESS) {
        ZFG_LOGE("external descriptor sets failed: %s", vk_result_string(r));
        return ZerofgBridgeStatus::kVulkanError;
    }
    for (int i = 0; i < 3; i++) b->slots[i].external_convert_set = b->external_convert_sets[i];

    b->external_format_value = format_props->externalFormat;
    ZFG_LOGI("external-format pipeline ready: externalFormat 0x%llx model %d range %d "
             "chromaFilter %d formatFeatures 0x%x",
             (unsigned long long)format_props->externalFormat,
             (int)format_props->suggestedYcbcrModel, (int)format_props->suggestedYcbcrRange,
             (int)chroma_filter, (unsigned)format_props->formatFeatures);
    return ZerofgBridgeStatus::kOk;
}

// ---------------------------------------------------------------------------
// Image helpers: bridge-owned RGB image, generated image.
// ---------------------------------------------------------------------------

static ZerofgBridgeStatus create_rgb_image(ZerofgBridge *b, ZerofgFrameSlot *slot) {
    destroy_image(b, slot->rgb_image, slot->rgb_memory, slot->rgb_view);
    slot->rgb_image = VK_NULL_HANDLE;
    slot->rgb_memory = VK_NULL_HANDLE;
    slot->rgb_view = VK_NULL_HANDLE;

    VkImageCreateInfo ici = {};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = b->input_format;
    ici.extent = {slot->width, slot->height, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkResult r = vkCreateImage(b->device, &ici, nullptr, &slot->rgb_image);
    if (r != VK_SUCCESS) return ZerofgBridgeStatus::kVulkanError;
    VkMemoryRequirements req = {};
    vkGetImageMemoryRequirements(b->device, slot->rgb_image, &req);
    uint32_t mem_type = find_memory_type(b, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mem_type == UINT32_MAX) return ZerofgBridgeStatus::kUnsupported;
    VkMemoryAllocateInfo mai = {};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = mem_type;
    r = vkAllocateMemory(b->device, &mai, nullptr, &slot->rgb_memory);
    if (r != VK_SUCCESS) return ZerofgBridgeStatus::kVulkanError;
    r = vkBindImageMemory(b->device, slot->rgb_image, slot->rgb_memory, 0);
    if (r != VK_SUCCESS) return ZerofgBridgeStatus::kVulkanError;
    VkImageViewCreateInfo vci = {};
    vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vci.image = slot->rgb_image;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = b->input_format;
    vci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vci.subresourceRange.levelCount = 1;
    vci.subresourceRange.layerCount = 1;
    r = vkCreateImageView(b->device, &vci, nullptr, &slot->rgb_view);
    if (r != VK_SUCCESS) return ZerofgBridgeStatus::kVulkanError;
    slot->rgb_width = slot->width;
    slot->rgb_height = slot->height;
    return ZerofgBridgeStatus::kOk;
}

static ZerofgBridgeStatus ensure_generated_image(ZerofgBridge *b, uint32_t width, uint32_t height) {
    if (b->generated_image != VK_NULL_HANDLE && b->generated_width == width &&
        b->generated_height == height) {
        return ZerofgBridgeStatus::kOk;
    }
    destroy_image(b, b->generated_image, b->generated_memory, b->generated_view);
    b->generated_image = VK_NULL_HANDLE;
    b->generated_memory = VK_NULL_HANDLE;
    b->generated_view = VK_NULL_HANDLE;
    b->generated_layout = VK_IMAGE_LAYOUT_UNDEFINED;

    VkImageCreateInfo ici = {};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = b->output_format;
    ici.extent = {width, height, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkResult r = vkCreateImage(b->device, &ici, nullptr, &b->generated_image);
    if (r != VK_SUCCESS) return ZerofgBridgeStatus::kVulkanError;
    VkMemoryRequirements req = {};
    vkGetImageMemoryRequirements(b->device, b->generated_image, &req);
    uint32_t mem_type = find_memory_type(b, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mem_type == UINT32_MAX) return ZerofgBridgeStatus::kUnsupported;
    VkMemoryAllocateInfo mai = {};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = mem_type;
    r = vkAllocateMemory(b->device, &mai, nullptr, &b->generated_memory);
    if (r != VK_SUCCESS) return ZerofgBridgeStatus::kVulkanError;
    r = vkBindImageMemory(b->device, b->generated_image, b->generated_memory, 0);
    if (r != VK_SUCCESS) return ZerofgBridgeStatus::kVulkanError;
    VkImageViewCreateInfo vci = {};
    vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vci.image = b->generated_image;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = b->output_format;
    vci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vci.subresourceRange.levelCount = 1;
    vci.subresourceRange.layerCount = 1;
    r = vkCreateImageView(b->device, &vci, nullptr, &b->generated_view);
    if (r != VK_SUCCESS) return ZerofgBridgeStatus::kVulkanError;
    b->generated_width = width;
    b->generated_height = height;
    return ZerofgBridgeStatus::kOk;
}

// Resize the Interpolator + generated image when the size changes.
// Called outside the hot path in spirit — in practice it runs on the
// first frame and on any size change only.
static ZerofgBridgeStatus ensure_size(ZerofgBridge *b, uint32_t width, uint32_t height) {
    if (b->interpolator_ready && b->width == width && b->height == height) {
        return ZerofgBridgeStatus::kOk;
    }
    // Size change: the stored pair is at the old size and must not
    // be interpolated against a new-size frame. Invalidate it so
    // this frame presents real-only; pairing resumes from here.
    if (b->interpolator_ready && b->have_previous) {
        ZFG_LOGI("ensure_size: size change %ux%u -> %ux%u; dropping stale pair",
                 b->width, b->height, width, height);
    }
    if (b->interpolator_ready) {
        b->have_previous = false;
        b->previous = nullptr;
        b->current = nullptr;
    }
    // Size change reallocates the generated image + interpolator
    // resources; with async submission, drain first so nothing in
    // flight still references the old ones. First frame / rare.
    if (b->queue != VK_NULL_HANDLE) vkQueueWaitIdle(b->queue);
    ZerofgBridgeStatus st = ensure_generated_image(b, width, height);
    if (st != ZerofgBridgeStatus::kOk) return st;
    zerofg::Status rs = b->interpolator->Resize(width, height, b->input_format, b->output_format);
    if (rs != zerofg::Status::kSuccess) {
        ZFG_LOGE("Interpolator::Resize failed: %d", (int)rs);
        return ZerofgBridgeStatus::kZeroFgError;
    }
    b->width = width;
    b->height = height;
    b->interpolator_ready = true;
    return ZerofgBridgeStatus::kOk;
}

// ---------------------------------------------------------------------------
// Step 4.3 — AHardwareBuffer -> VkImage import.
//
// Pattern follows ZeroFG's presenter handoff (zerofg_device_handoff.inc):
// query the buffer properties, import with a dedicated allocation, and
// do NOT query image memory requirements on an unbound external AHB
// image — use props.allocationSize and the first set bit of
// props.memoryTypeBits. Format resolution, in order:
//   1. Driver reports a 2-plane VkFormat -> plane views + yuv2rgb.comp.
//   2. Driver reports UNDEFINED + externalFormat -> VkSamplerYcbcr-
//      Conversion sampling + yuv2rgb_external.comp. This is the
//      S25+ decoder case (vendor format 0x7FA30C06, confirmed in
//      Ashton's 2026-12-20 session log: "driver format undefined").
//   3. Gralloc-number table (ahb_format_info) as last resort.
// ---------------------------------------------------------------------------

static ZerofgBridgeStatus import_frame(ZerofgBridge *b, ZerofgFrameSlot *slot) {
    // The gralloc format number is NOT the source of truth: on many
    // phones the decoder hands out a vendor-private format (0x7FA30C06
    // on Ashton's S25+, which rejected every frame as "unsupported"
    // on 2026-12-10) while the driver happily reports a standard
    // 2-plane Vulkan format for the same buffer. Query the driver
    // first; only fall back to the gralloc-number table when it
    // reports UNDEFINED. Both numbers are logged on failure so the
    // next unknown format is diagnosable from the log alone.
    VkAndroidHardwareBufferFormatPropertiesANDROID format_props = {};
    format_props.sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID;
    VkAndroidHardwareBufferPropertiesANDROID props = {};
    props.sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID;
    props.pNext = &format_props;
    VkResult r = b->vkGetAndroidHardwareBufferPropertiesANDROID_(b->device, slot->hardware_buffer, &props);
    if (r != VK_SUCCESS) {
        ZFG_LOGE("vkGetAndroidHardwareBufferPropertiesANDROID failed: %s", vk_result_string(r));
        return ZerofgBridgeStatus::kVulkanError;
    }
    if (!b->import_props_logged) {
        // Once per session: everything needed to diagnose the next
        // unknown decoder format from the session log alone.
        b->import_props_logged = true;
        ZFG_LOGI("import_frame props: ahbFormat %d (0x%x) driverFormat %d "
                 "externalFormat 0x%llx formatFeatures 0x%x model %d range %d "
                 "xChromaOffset %d yChromaOffset %d allocSize %llu",
                 (int)slot->ahb_format, (unsigned)slot->ahb_format,
                 (int)format_props.format,
                 (unsigned long long)format_props.externalFormat,
                 (unsigned)format_props.formatFeatures,
                 (int)format_props.suggestedYcbcrModel,
                 (int)format_props.suggestedYcbcrRange,
                 (int)format_props.suggestedXChromaOffset,
                 (int)format_props.suggestedYChromaOffset,
                 (unsigned long long)props.allocationSize);
    }
    AHBFormatInfo fmt = {};
    VkFormat image_format = format_props.format;
    bool external = false;
    if (image_format != VK_FORMAT_UNDEFINED) {
        if (!vk_format_info(image_format, &fmt)) {
            ZFG_LOGE("import_frame: unsupported Vulkan format %d for AHB format %d (0x%x), "
                     "externalFormat 0x%llx formatFeatures 0x%x",
                     (int)image_format, (int)slot->ahb_format, (unsigned)slot->ahb_format,
                     (unsigned long long)format_props.externalFormat,
                     (unsigned)format_props.formatFeatures);
            return ZerofgBridgeStatus::kUnsupported;
        }
    } else if (format_props.externalFormat != 0) {
        // No VkFormat, only an opaque external format: the vendor-
        // private decoder buffer case (0x7FA30C06 on the S25+).
        // Sample it through a VkSamplerYcbcrConversion; the GPU
        // does YCbCr -> RGB in hardware (see ensure_external_pipeline).
        external = true;
        ZerofgBridgeStatus st = ensure_external_pipeline(b, &format_props);
        if (st != ZerofgBridgeStatus::kOk) return st;
    } else if (!ahb_format_info(slot->ahb_format, &fmt)) {
        ZFG_LOGE("import_frame: unsupported AHB format %d (0x%x) (driver format undefined, "
                 "externalFormat 0, formatFeatures 0x%x)",
                 (int)slot->ahb_format, (unsigned)slot->ahb_format,
                 (unsigned)format_props.formatFeatures);
        return ZerofgBridgeStatus::kUnsupported;
    } else {
        image_format = fmt.vk_format;
    }
    slot->import_is_10bit = external ? false : fmt.is_10bit;
    slot->import_is_external = external;

    VkExternalMemoryImageCreateInfo external_memory = {};
    external_memory.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
    external_memory.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;
    VkExternalFormatANDROID external_format = {};
    external_format.sType = VK_STRUCTURE_TYPE_EXTERNAL_FORMAT_ANDROID;
    external_format.externalFormat = format_props.externalFormat;
    if (external) external_memory.pNext = &external_format;
    VkImageCreateInfo ici = {};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.pNext = &external_memory;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = external ? VK_FORMAT_UNDEFINED : image_format;
    ici.extent = {slot->width, slot->height, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    r = vkCreateImage(b->device, &ici, nullptr, &slot->imported_image);
    if (r != VK_SUCCESS) {
        ZFG_LOGE("import vkCreateImage failed: %s (external %d format %d)",
                 vk_result_string(r), external ? 1 : 0, (int)ici.format);
        return ZerofgBridgeStatus::kVulkanError;
    }

    uint32_t memory_type = 0;
    while (memory_type < 32 && !(props.memoryTypeBits & (1u << memory_type))) memory_type++;
    if (memory_type == 32) return ZerofgBridgeStatus::kUnsupported;
    VkMemoryDedicatedAllocateInfo dedicated = {};
    dedicated.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    dedicated.image = slot->imported_image;
    VkImportAndroidHardwareBufferInfoANDROID import = {};
    import.sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID;
    import.pNext = &dedicated;
    import.buffer = slot->hardware_buffer;
    VkMemoryAllocateInfo mai = {};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.pNext = &import;
    mai.allocationSize = props.allocationSize;
    mai.memoryTypeIndex = memory_type;
    r = vkAllocateMemory(b->device, &mai, nullptr, &slot->imported_memory);
    if (r != VK_SUCCESS) {
        ZFG_LOGE("import vkAllocateMemory failed: %s", vk_result_string(r));
        return ZerofgBridgeStatus::kVulkanError;
    }
    r = vkBindImageMemory(b->device, slot->imported_image, slot->imported_memory, 0);
    if (r != VK_SUCCESS) {
        ZFG_LOGE("import vkBindImageMemory failed: %s", vk_result_string(r));
        return ZerofgBridgeStatus::kVulkanError;
    }

    if (external) {
        // One converted view: format UNDEFINED, conversion attached.
        // Stored in y_view; uv_view stays NULL on this path.
        VkSamplerYcbcrConversionInfo view_conversion = {};
        view_conversion.sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO;
        view_conversion.conversion = b->external_conversion;
        VkImageViewCreateInfo vci = {};
        vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vci.pNext = &view_conversion;
        vci.image = slot->imported_image;
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = VK_FORMAT_UNDEFINED;
        vci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        vci.subresourceRange.levelCount = 1;
        vci.subresourceRange.layerCount = 1;
        r = vkCreateImageView(b->device, &vci, nullptr, &slot->y_view);
        if (r != VK_SUCCESS) {
            ZFG_LOGE("external-format view failed: %s", vk_result_string(r));
            return ZerofgBridgeStatus::kVulkanError;
        }
        return ZerofgBridgeStatus::kOk;
    }

    // Plane views: Y (plane 0) and interleaved UV (plane 1). These are
    // what the conversion shader samples.
    VkImageViewCreateInfo vci = {};
    vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vci.image = slot->imported_image;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = fmt.plane0_format;
    vci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_PLANE_0_BIT;
    vci.subresourceRange.levelCount = 1;
    vci.subresourceRange.layerCount = 1;
    r = vkCreateImageView(b->device, &vci, nullptr, &slot->y_view);
    if (r != VK_SUCCESS) {
        ZFG_LOGE("Y plane view failed: %s", vk_result_string(r));
        return ZerofgBridgeStatus::kVulkanError;
    }
    vci.format = fmt.plane1_format;
    vci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_PLANE_1_BIT;
    r = vkCreateImageView(b->device, &vci, nullptr, &slot->uv_view);
    if (r != VK_SUCCESS) {
        ZFG_LOGE("UV plane view failed: %s", vk_result_string(r));
        return ZerofgBridgeStatus::kVulkanError;
    }
    return ZerofgBridgeStatus::kOk;
}

// ---------------------------------------------------------------------------
// Step 4.4 — YUV -> RGB conversion, recorded into `cmd`.
// The descriptor set is (re)written for this slot's plane views +
// RGB storage image; push constants carry the limited-range BT.709
// parameters for the slot's format (8-bit or 10-bit).
// ---------------------------------------------------------------------------

static ZerofgBridgeStatus record_convert(ZerofgBridge *b, ZerofgFrameSlot *slot, VkCommandBuffer cmd) {
    if (slot->rgb_width != slot->width || slot->rgb_height != slot->height) {
        ZerofgBridgeStatus st = create_rgb_image(b, slot);
        if (st != ZerofgBridgeStatus::kOk) return st;
        slot->rgb_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    }

    if (slot->import_is_external) {
        // External-format path: binding 0 is the converted view with
        // the immutable conversion sampler (the sampler in the write
        // is ignored for immutable bindings; set it anyway), binding
        // 2 is the RGB storage image. No binding 1.
        VkDescriptorImageInfo in_info = {};
        in_info.sampler = b->external_sampler;
        in_info.imageView = slot->y_view;
        in_info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        VkDescriptorImageInfo out_info = {};
        out_info.imageView = slot->rgb_view;
        out_info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        VkWriteDescriptorSet writes[2] = {};
        writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[0].dstSet = slot->external_convert_set;
        writes[0].dstBinding = 0;
        writes[0].descriptorCount = 1;
        writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[0].pImageInfo = &in_info;
        writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[1].dstSet = slot->external_convert_set;
        writes[1].dstBinding = 2;
        writes[1].descriptorCount = 1;
        writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        writes[1].pImageInfo = &out_info;
        vkUpdateDescriptorSets(b->device, 2, writes, 0, nullptr);
    } else {
    VkDescriptorImageInfo y_info = {};
    y_info.sampler = b->convert_sampler;
    y_info.imageView = slot->y_view;
    y_info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkDescriptorImageInfo uv_info = {};
    uv_info.sampler = b->convert_sampler;
    uv_info.imageView = slot->uv_view;
    uv_info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkDescriptorImageInfo out_info = {};
    out_info.imageView = slot->rgb_view;
    out_info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    VkWriteDescriptorSet writes[3] = {};
    writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[0].dstSet = slot->convert_set;
    writes[0].dstBinding = 0;
    writes[0].descriptorCount = 1;
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writes[0].pImageInfo = &y_info;
    writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[1].dstSet = slot->convert_set;
    writes[1].dstBinding = 1;
    writes[1].descriptorCount = 1;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writes[1].pImageInfo = &uv_info;
    writes[2].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[2].dstSet = slot->convert_set;
    writes[2].dstBinding = 2;
    writes[2].descriptorCount = 1;
    writes[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    writes[2].pImageInfo = &out_info;
    vkUpdateDescriptorSets(b->device, 3, writes, 0, nullptr);
    }

    // Imported image: UNDEFINED -> SHADER_READ_ONLY. RGB image: its
    // tracked layout -> GENERAL (storage write).
    image_barrier(cmd, slot->imported_image, VK_IMAGE_LAYOUT_UNDEFINED,
                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    image_barrier(cmd, slot->rgb_image, slot->rgb_layout, VK_IMAGE_LAYOUT_GENERAL);
    slot->rgb_layout = VK_IMAGE_LAYOUT_GENERAL;

    // Bit depth comes from the format the frame was actually imported
    // with (see import_frame), not the gralloc format number: on some
    // phones the two disagree.
    YuvPushConstants pc = {};
    pc.width = slot->width;
    pc.height = slot->height;
    if (slot->import_is_10bit) {
        pc.y_black = 64.0f / 1023.0f;
        pc.y_range = 876.0f / 1023.0f;
        pc.uv_center = 512.0f / 1023.0f;
        pc.uv_range = 896.0f / 1023.0f;
    } else {
        pc.y_black = 16.0f / 255.0f;
        pc.y_range = 219.0f / 255.0f;
        pc.uv_center = 128.0f / 255.0f;
        pc.uv_range = 224.0f / 255.0f;
    }
    if (slot->import_is_external) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, b->external_pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                b->external_pipeline_layout,
                                0, 1, &slot->external_convert_set, 0, nullptr);
        vkCmdPushConstants(cmd, b->external_pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT,
                           0, sizeof(pc), &pc);
    } else {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, b->convert_pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, b->convert_pipeline_layout,
                                0, 1, &slot->convert_set, 0, nullptr);
        vkCmdPushConstants(cmd, b->convert_pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT,
                           0, sizeof(pc), &pc);
    }
    vkCmdDispatch(cmd, (slot->width + 15) / 16, (slot->height + 15) / 16, 1);

    // RGB image is now ready to be sampled by ZeroFG.
    image_barrier(cmd, slot->rgb_image, VK_IMAGE_LAYOUT_GENERAL,
                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    slot->rgb_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    return ZerofgBridgeStatus::kOk;
}

// ---------------------------------------------------------------------------
// Adaptive motion estimate (motion_diff.comp).
//
// Recorded in the frame submission after convert, before (or instead
// of) Interpolate: prev is barriered to SHADER_READ_ONLY_OPTIMAL —
// the same barrier generate_frame records, so when generating this
// is a no-op for it, and when skipping, prev is left in
// SHADER_READ_ONLY with rgb_layout tracked correctly for its next
// use (present as R barriers from the tracked layout; next frame's
// motion/generate barriers from it too). Cur is already
// SHADER_READ_ONLY from convert. The result is read back one frame
// later (collect_motion_results), so the generate/skip decision for
// a pair uses the previous pair's motion — one pair of lag, which
// the EMA + hysteresis absorb. Any failure here degrades Adaptive
// to always-generate; it never fails the bridge open.
// ---------------------------------------------------------------------------

struct MotionPushConstants {
    uint32_t width;
    uint32_t height;
    uint32_t grid_x;
    uint32_t grid_y;
};
static constexpr uint32_t kMotionGridX = 128;
static constexpr uint32_t kMotionGridY = 72;

// Returns true when the pipeline is usable. On any failure logs
// once, leaves partial handles for destroy to clean up, and
// returns false (Adaptive then always generates).
static bool create_motion_pipeline(ZerofgBridge *b) {
    auto fail = [b](const char *what, VkResult r) {
        if (!b->motion_fail_logged) {
            b->motion_fail_logged = true;
            ZFG_LOGE("motion pipeline: %s failed: %s; adaptive will always generate",
                     what, vk_result_string(r));
        }
        b->motion_ok = false;
        return false;
    };
    VkShaderModuleCreateInfo smci = {};
    smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smci.codeSize = sizeof(chiaki_motion_diff_spv);
    smci.pCode = chiaki_motion_diff_spv;
    VkResult r = vkCreateShaderModule(b->device, &smci, nullptr, &b->motion_shader);
    if (r != VK_SUCCESS) return fail("shader module", r);

    VkDescriptorSetLayoutBinding bindings[3] = {};
    bindings[0].binding = 0;
    bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bindings[0].descriptorCount = 1;
    bindings[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    bindings[1].binding = 1;
    bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bindings[1].descriptorCount = 1;
    bindings[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    bindings[2].binding = 2;
    bindings[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    bindings[2].descriptorCount = 1;
    bindings[2].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    VkDescriptorSetLayoutCreateInfo dlci = {};
    dlci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dlci.bindingCount = 3;
    dlci.pBindings = bindings;
    r = vkCreateDescriptorSetLayout(b->device, &dlci, nullptr, &b->motion_layout);
    if (r != VK_SUCCESS) return fail("descriptor layout", r);

    VkPushConstantRange push = {};
    push.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    push.offset = 0;
    push.size = sizeof(MotionPushConstants);
    VkPipelineLayoutCreateInfo plci = {};
    plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &b->motion_layout;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &push;
    r = vkCreatePipelineLayout(b->device, &plci, nullptr, &b->motion_pipeline_layout);
    if (r != VK_SUCCESS) return fail("pipeline layout", r);

    VkComputePipelineCreateInfo cpci = {};
    cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.stage.module = b->motion_shader;
    cpci.stage.pName = "main";
    cpci.layout = b->motion_pipeline_layout;
    r = vkCreateComputePipelines(b->device, VK_NULL_HANDLE, 1, &cpci, nullptr,
                                 &b->motion_pipeline);
    if (r != VK_SUCCESS) return fail("compute pipeline", r);

    VkSamplerCreateInfo sci = {};
    sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sci.magFilter = VK_FILTER_NEAREST;
    sci.minFilter = VK_FILTER_NEAREST;
    sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    r = vkCreateSampler(b->device, &sci, nullptr, &b->motion_sampler);
    if (r != VK_SUCCESS) return fail("sampler", r);

    VkDescriptorPoolSize pool_sizes[2] = {};
    pool_sizes[0].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    pool_sizes[0].descriptorCount = 6;  // 2 per set x 3 contexts
    pool_sizes[1].type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    pool_sizes[1].descriptorCount = 3;  // 1 per set x 3 contexts
    VkDescriptorPoolCreateInfo dpci = {};
    dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpci.maxSets = 3;
    dpci.poolSizeCount = 2;
    dpci.pPoolSizes = pool_sizes;
    r = vkCreateDescriptorPool(b->device, &dpci, nullptr, &b->motion_pool);
    if (r != VK_SUCCESS) return fail("descriptor pool", r);

    VkDescriptorSetLayout layouts[3] = {b->motion_layout, b->motion_layout,
                                        b->motion_layout};
    VkDescriptorSetAllocateInfo dsai = {};
    dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsai.descriptorPool = b->motion_pool;
    dsai.descriptorSetCount = 3;
    dsai.pSetLayouts = layouts;
    r = vkAllocateDescriptorSets(b->device, &dsai, b->motion_sets);
    if (r != VK_SUCCESS) return fail("descriptor sets", r);

    // One host-visible coherent readback buffer per frame context
    // (16 bytes: uint sum + padding), persistently mapped. Coherent
    // is required so the CPU read needs no invalidate; if no such
    // memory type exists, degrade instead of failing open.
    for (int i = 0; i < 3; i++) {
        VkBufferCreateInfo bci = {};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = 16;
        bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                    VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        r = vkCreateBuffer(b->device, &bci, nullptr, &b->motion_buffers[i]);
        if (r != VK_SUCCESS) return fail("readback buffer", r);
        VkMemoryRequirements req = {};
        vkGetBufferMemoryRequirements(b->device, b->motion_buffers[i], &req);
        uint32_t mem_type = find_memory_type(
            b, req.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (mem_type == UINT32_MAX) return fail("host-coherent memory", VK_ERROR_OUT_OF_DEVICE_MEMORY);
        VkMemoryAllocateInfo mai = {};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = mem_type;
        r = vkAllocateMemory(b->device, &mai, nullptr, &b->motion_memory[i]);
        if (r != VK_SUCCESS) return fail("readback memory", r);
        r = vkBindBufferMemory(b->device, b->motion_buffers[i],
                               b->motion_memory[i], 0);
        if (r != VK_SUCCESS) return fail("bind readback memory", r);
        r = vkMapMemory(b->device, b->motion_memory[i], 0, 16, 0,
                        &b->motion_mapped[i]);
        if (r != VK_SUCCESS) return fail("map readback memory", r);
        memset(b->motion_mapped[i], 0, 16);
    }
    b->motion_ok = true;
    ZFG_LOGI("motion pipeline ready: grid %ux%u, skip enter %.3f exit %.3f",
             kMotionGridX, kMotionGridY, (double)kMotionSkipEnter,
             (double)kMotionSkipExit);
    return true;
}

// Record the motion dispatch for (prev, cur) into cmd, using this
// context's descriptor set + readback buffer. Safe to update the
// set here: on_frame waited this context's fence before recording,
// so its previous submission (3 frames ago) is complete.
static void record_motion(ZerofgBridge *b, ZerofgFrameSlot *prev,
                          ZerofgFrameSlot *cur, VkCommandBuffer cmd,
                          uint32_t context_index) {
    VkDescriptorImageInfo prev_info = {};
    prev_info.sampler = b->motion_sampler;
    prev_info.imageView = prev->rgb_view;
    prev_info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkDescriptorImageInfo cur_info = {};
    cur_info.sampler = b->motion_sampler;
    cur_info.imageView = cur->rgb_view;
    cur_info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkDescriptorBufferInfo buf_info = {};
    buf_info.buffer = b->motion_buffers[context_index];
    buf_info.offset = 0;
    buf_info.range = 16;
    VkWriteDescriptorSet writes[3] = {};
    writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[0].dstSet = b->motion_sets[context_index];
    writes[0].dstBinding = 0;
    writes[0].descriptorCount = 1;
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writes[0].pImageInfo = &prev_info;
    writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[1].dstSet = b->motion_sets[context_index];
    writes[1].dstBinding = 1;
    writes[1].descriptorCount = 1;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writes[1].pImageInfo = &cur_info;
    writes[2].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[2].dstSet = b->motion_sets[context_index];
    writes[2].dstBinding = 2;
    writes[2].descriptorCount = 1;
    writes[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[2].pBufferInfo = &buf_info;
    vkUpdateDescriptorSets(b->device, 3, writes, 0, nullptr);

    // Prev may be in TRANSFER_SRC_OPTIMAL (presented as R last
    // frame); cur is SHADER_READ_ONLY from convert. Barrier both to
    // SHADER_READ_ONLY and track it — generate_frame's identical
    // barriers become no-ops, and on a skip the tracked layout is
    // still truthful for present/next-frame use.
    image_barrier(cmd, prev->rgb_image, prev->rgb_layout,
                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    prev->rgb_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    image_barrier(cmd, cur->rgb_image, cur->rgb_layout,
                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    cur->rgb_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    // Clear the accumulator, then dispatch. Fill (transfer) ->
    // compute atomicAdd -> host read barriers bracket the dispatch.
    vkCmdFillBuffer(cmd, b->motion_buffers[context_index], 0, 4, 0);
    VkMemoryBarrier barrier = {};
    barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &barrier,
                         0, nullptr, 0, nullptr);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, b->motion_pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                            b->motion_pipeline_layout, 0, 1,
                            &b->motion_sets[context_index], 0, nullptr);
    MotionPushConstants pc = {};
    pc.width = cur->width;
    pc.height = cur->height;
    pc.grid_x = kMotionGridX;
    pc.grid_y = kMotionGridY;
    vkCmdPushConstants(cmd, b->motion_pipeline_layout,
                       VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
    vkCmdDispatch(cmd, (kMotionGridX + 15) / 16, (kMotionGridY + 15) / 16, 1);
    barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &barrier, 0,
                         nullptr, 0, nullptr);
    b->motion_pending[context_index] = true;
    b->motion_pending_seq[context_index] = cur->sequence;
}

// Read back any completed motion results (oldest first), updating
// the EMA + hysteresis. Waits the oldest pending context's fence
// with a bounded 2 ms timeout: in steady state that submission
// finished long ago (it was submitted a full input interval
// earlier), so the wait is ~0; on timeout the last EMA/hysteresis
// state is used for this frame's decision and the result is
// collected next frame. Never fails open.
static void collect_motion_results(ZerofgBridge *b) {
    if (!b->motion_ok) return;
    for (;;) {
        int oldest = -1;
        for (int i = 0; i < 3; i++) {
            if (!b->motion_pending[i]) continue;
            if (oldest < 0 ||
                b->motion_pending_seq[i] < b->motion_pending_seq[oldest]) {
                oldest = i;
            }
        }
        if (oldest < 0) return;
        VkResult wr = vkWaitForFences(b->device, 1,
                                      &b->context_fences[oldest], VK_TRUE,
                                      2000000ull);  // 2 ms bound
        if (wr == VK_TIMEOUT) {
            b->timing.motion_timeouts++;
            return;  // use last value; retry next frame
        }
        if (wr != VK_SUCCESS) {
            if (!b->motion_fail_logged) {
                b->motion_fail_logged = true;
                ZFG_LOGE("motion readback fence wait failed: %s; adaptive "
                         "will always generate",
                         vk_result_string(wr));
            }
            b->motion_ok = false;
            b->adaptive_skipping = false;
            for (int i = 0; i < 3; i++) b->motion_pending[i] = false;
            return;
        }
        uint32_t sum = 0;
        memcpy(&sum, b->motion_mapped[oldest], sizeof(sum));
        b->motion_pending[oldest] = false;
        // Shader accumulates per-sample mean-abs-diff x 65535 over
        // the full grid; normalise back to [0,1].
        float mean = (float)sum /
                     (65535.0f * (float)(kMotionGridX * kMotionGridY));
        if (mean > 1.0f) mean = 1.0f;
        b->timing.motion_sum_micro += (uint64_t)(mean * 1000000.0f);
        b->timing.motion_n++;
        if (mean > b->timing.motion_max) b->timing.motion_max = mean;
        b->motion_ema = b->motion_ema_valid
            ? (1.0f - kMotionEmaAlpha) * b->motion_ema +
                  kMotionEmaAlpha * mean
            : mean;
        b->motion_ema_valid = true;
        if (!b->adaptive_skipping && b->motion_ema > kMotionSkipEnter) {
            b->adaptive_skipping = true;
            ZFG_LOGI("adaptive: motion %.3f > %.3f, skipping generation "
                     "(real frames only, low latency)",
                     (double)b->motion_ema, (double)kMotionSkipEnter);
        } else if (b->adaptive_skipping && b->motion_ema < kMotionSkipExit) {
            b->adaptive_skipping = false;
            ZFG_LOGI("adaptive: motion %.3f < %.3f, generating x2 again",
                     (double)b->motion_ema, (double)kMotionSkipExit);
        }
    }
}

// ---------------------------------------------------------------------------
// Step 4.5 — Interpolate. Real ZeroFG API usage.
// ---------------------------------------------------------------------------

static ZerofgBridgeStatus generate_frame(ZerofgBridge *b,
                                         ZerofgFrameSlot *prev,
                                         ZerofgFrameSlot *cur,
                                         VkCommandBuffer cmd,
                                         uint32_t context_index,
                                         float phase) {
    // Generated image must be in GENERAL for ZeroFG's declared layout.
    image_barrier(cmd, b->generated_image, b->generated_layout, VK_IMAGE_LAYOUT_GENERAL);
    b->generated_layout = VK_IMAGE_LAYOUT_GENERAL;
    // Prev was presented as R last frame, so present_image left it
    // in TRANSFER_SRC_OPTIMAL (tracked in prev->rgb_layout), but
    // Interpolate is told SHADER_READ_ONLY_OPTIMAL below. Barrier
    // it back first or the declared layout is a lie (validation
    // error / undefined sampling on some drivers). Cur was just
    // converted into SHADER_READ_ONLY, so its barrier is a no-op
    // today and stays correct if that ever changes.
    image_barrier(cmd, prev->rgb_image, prev->rgb_layout,
                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    prev->rgb_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    image_barrier(cmd, cur->rgb_image, cur->rgb_layout,
                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    cur->rgb_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    zerofg::Image previous = {};
    previous.image = prev->rgb_image;
    previous.view = prev->rgb_view;
    previous.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    previous.format = b->input_format;
    previous.width = prev->width;
    previous.height = prev->height;
    previous.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    previous.sequence = prev->sequence;

    zerofg::Image current = {};
    current.image = cur->rgb_image;
    current.view = cur->rgb_view;
    current.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    current.format = b->input_format;
    current.width = cur->width;
    current.height = cur->height;
    current.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    current.sequence = cur->sequence;

    zerofg::Image output = {};
    output.image = b->generated_image;
    output.view = b->generated_view;
    output.layout = VK_IMAGE_LAYOUT_GENERAL;
    output.format = b->output_format;
    output.width = cur->width;
    output.height = cur->height;
    output.usage = VK_IMAGE_USAGE_STORAGE_BIT;

    // One thread only: Interpolator is not thread-safe. on_frame() is
    // called from the decoder output thread only — enforce that by
    // construction (no other caller exists).
    // Phase = 1/multiplier (0.5 at x2, 0.667 at 1.5x): ZeroFG
    // accepts arbitrary phase in (0,1), and the generated frame
    // represents the instant one scheduler step after prev. Keep
    // both real frames alive until the submission using this
    // context has completed (fence, in on_frame()).
    zerofg::Status st = b->interpolator->Interpolate(
        cmd, context_index, previous, current, phase, output);
    if (st != zerofg::Status::kSuccess) {
        ZFG_LOGE("Interpolator::Interpolate failed: %d", (int)st);
        return ZerofgBridgeStatus::kZeroFgError;
    }
    return ZerofgBridgeStatus::kOk;
}

// ---------------------------------------------------------------------------
// Step 4.6 — Present (simple pacer).
//
// Blits one source image into the next swapchain image and presents it.
// One vkQueuePresentKHR per output: present S, then R, in order.
// Async: submits are not fence-waited here (see present ring); the
// caller paces R to the midpoint between real frames so S and R get
// even display time instead of R replacing S in the MAILBOX before
// S is ever shown (uneven cadence reads as ghosting/judder).
// On VK_ERROR_OUT_OF_DATE_KHR the swapchain is recreated and the
// present is retried once. SUBOPTIMAL is counted and otherwise
// ignored (see create_swapchain comment): recreating for it caused
// a ~2x/frame recreate storm with vkQueueWaitIdle each time.
// This is NOT the Independent Presenter: no pacing clock, no vsync
// lattice, no display-cap learning. Measure the simple pacer first;
// add the Presenter only if it stutters or judders.
// ---------------------------------------------------------------------------

// Display modes (feature 6): compute the present blit's src/dst
// rects. Pure integer/float math, no Vulkan types, so it can be
// unit-checked standalone.
//   mode 0 Fit:     letterbox, preserve aspect (default)
//   mode 1 Zoom:    fill the extent, crop the overflow
//   mode 2 Stretch: full extent, aspect not preserved
//   mode 3 Compact: Fit scaled 0.85, centred
// overscan_percent (80..130) then scales the result about the
// centre. Where the scaled dst would exceed the swapchain extent,
// the src is centre-cropped by the overflow fraction instead (dst
// offsets must stay inside the extent for Vulkan validity); where
// it is smaller, dst shrinks and the caller clears black first.
// Default Fit/100 with the layout shaping the surface to the video
// aspect gives dst = full extent, src = full frame: identical to
// the pre-feature blit. The transposed case (swapchain portrait vs
// stream landscape or vice versa — transient rotation extent)
// letterboxes under Fit/Compact, crops under Zoom, and Stretch
// falls back to Fit there so a rotation transient never stretches
// the frame sideways (the old transposed guard's behaviour).
struct PresentBlitRect {
    int32_t src_x0, src_y0, src_x1, src_y1;
    int32_t dst_x0, dst_y0, dst_x1, dst_y1;
    bool needs_clear;  // dst does not cover the full extent
};
static PresentBlitRect compute_present_blit_rect(uint32_t width, uint32_t height,
                                                 uint32_t extent_w, uint32_t extent_h,
                                                 int display_mode,
                                                 int overscan_percent) {
    PresentBlitRect r = {0, 0, (int32_t)width, (int32_t)height,
                         0, 0, (int32_t)extent_w, (int32_t)extent_h, false};
    if (width == 0 || height == 0 || extent_w == 0 || extent_h == 0)
        return r;
    if (display_mode < 0 || display_mode > 3) display_mode = 0;
    if (overscan_percent <= 0) overscan_percent = 100;
    if (overscan_percent < 80) overscan_percent = 80;
    if (overscan_percent > 130) overscan_percent = 130;
    const bool transposed = (width >= height) != (extent_w >= extent_h);
    if (transposed && display_mode == 2) display_mode = 0;  // Stretch -> Fit
    float dw, dh;
    if (display_mode == 2) {
        dw = (float)extent_w;
        dh = (float)extent_h;
    } else {
        float sx = (float)extent_w / (float)width;
        float sy = (float)extent_h / (float)height;
        float scale = (display_mode == 1) ? std::max(sx, sy)   // Zoom
                                          : std::min(sx, sy);  // Fit/Compact
        if (display_mode == 3) scale *= 0.85f;
        dw = width * scale;
        dh = height * scale;
    }
    const float overscan = overscan_percent / 100.0f;
    dw *= overscan;
    dh *= overscan;
    // Overflow past the extent becomes a centred src crop.
    float src_w = (float)width, src_h = (float)height;
    if (dw > (float)extent_w) {
        src_w = width * ((float)extent_w / dw);
        dw = (float)extent_w;
    }
    if (dh > (float)extent_h) {
        src_h = height * ((float)extent_h / dh);
        dh = (float)extent_h;
    }
    auto clamp_i = [](int32_t v, int32_t lo, int32_t hi) {
        return v < lo ? lo : (v > hi ? hi : v);
    };
    int32_t dst_w = clamp_i((int32_t)(dw + 0.5f), 1, (int32_t)extent_w);
    int32_t dst_h = clamp_i((int32_t)(dh + 0.5f), 1, (int32_t)extent_h);
    r.dst_x0 = ((int32_t)extent_w - dst_w) / 2;
    r.dst_y0 = ((int32_t)extent_h - dst_h) / 2;
    r.dst_x1 = r.dst_x0 + dst_w;
    r.dst_y1 = r.dst_y0 + dst_h;
    int32_t crop_w = clamp_i((int32_t)(src_w + 0.5f), 1, (int32_t)width);
    int32_t crop_h = clamp_i((int32_t)(src_h + 0.5f), 1, (int32_t)height);
    r.src_x0 = ((int32_t)width - crop_w) / 2;
    r.src_y0 = ((int32_t)height - crop_h) / 2;
    r.src_x1 = r.src_x0 + crop_w;
    r.src_y1 = r.src_y0 + crop_h;
    r.needs_clear = dst_w < (int32_t)extent_w || dst_h < (int32_t)extent_h;
    return r;
}

// Returns kOk with *dropped_out=true when the acquire timed out and
// this one present was dropped (not a failure: do not fail open,
// but do not count it as presented either). desired_present_us is
// the scheduler deadline for this output; it is sent as
// VkPresentTimeGOOGLE.desiredPresentTime only under the
// MAILBOX+display_timing strategy (ignored otherwise, and ignored
// if a swapchain recreate inside this call changes strategy).
static ZerofgBridgeStatus present_image(ZerofgBridge *b, VkImage src_image,
                                        VkImageLayout *src_layout, uint32_t width, uint32_t height,
                                        uint64_t *present_id_out = nullptr,
                                        bool *dropped_out = nullptr,
                                        uint64_t desired_present_us = 0) {
    if (present_id_out) *present_id_out = 0;
    if (dropped_out) *dropped_out = false;
    for (int attempt = 0; attempt < 2; attempt++) {
        if (b->swapchain_stale || b->swapchain == VK_NULL_HANDLE) {
            VkSwapchainKHR old = b->swapchain;
            b->swapchain = VK_NULL_HANDLE;
            ZerofgBridgeStatus st = create_swapchain(b, old);
            if (st != ZerofgBridgeStatus::kOk) return st;
        }

        // Async ring slot: only wait when the ring wraps back to a
        // slot whose previous present may still be in flight (4
        // presents ago — in steady state it has long finished, so
        // this wait is ~0 and is measured into present-wait timing).
        auto &ps = b->present_slots[b->present_next];
        b->present_next = (b->present_next + 1) % ZerofgBridge::kPresentSlotCount;
        if (ps.in_flight) {
            uint64_t wait_t0 = now_us();
            VkResult wr = vkWaitForFences(b->device, 1, &ps.fence, VK_TRUE, 100000000ull);
            uint64_t wait_dt = now_us() - wait_t0;
            b->timing.present_wait_sum += wait_dt;
            if (wait_dt > b->timing.present_wait_max) b->timing.present_wait_max = wait_dt;
            if (wr == VK_TIMEOUT) {
                ZFG_LOGE("present slot fence timed out");
                return ZerofgBridgeStatus::kVulkanError;
            }
            if (wr != VK_SUCCESS) return ZerofgBridgeStatus::kVulkanError;
            ps.in_flight = false;
            if (ps.cmd != VK_NULL_HANDLE) {
                vkFreeCommandBuffers(b->device, b->command_pool, 1, &ps.cmd);
                ps.cmd = VK_NULL_HANDLE;
            }
        }
        vkResetFences(b->device, 1, &ps.fence);

        uint32_t image_index = 0;
        uint64_t acquire_t0 = now_us();
        VkResult r = vkAcquireNextImageKHR(b->device, b->swapchain, 1000000000ull,
                                           ps.image_available, VK_NULL_HANDLE, &image_index);
        uint64_t acquire_dt = now_us() - acquire_t0;
        b->timing.present_wait_sum += acquire_dt;
        if (acquire_dt > b->timing.present_wait_max) b->timing.present_wait_max = acquire_dt;
        b->timing.acquire_sum += acquire_dt;
        b->timing.acquire_n++;
        if (acquire_dt > b->timing.acquire_max) b->timing.acquire_max = acquire_dt;
        // FIFO latency safety valve (FIFO fallback path only — under
        // MAILBOX+display_timing there is no FIFO queue to drain):
        // sustained slow acquires mean presents are queueing faster
        // than the panel drains them, so queue latency is building.
        // Fall back to MAILBOX cadence rather than trade ghosting
        // for lag. ~90 presents = ~1.5 s at 60/s.
        if (b->present_strategy == ZerofgBridge::PresentStrategy::kFifo &&
            !b->prefer_mailbox) {
            if (acquire_dt > 12000) {
                if (++b->fifo_slow_acquires >= 90) {
                    b->prefer_mailbox = true;
                    b->mailbox_presents = 0;
                    b->swapchain_stale = true;
                    ZFG_LOGI("FIFO acquires blocking sustainedly (last %.2f ms); "
                             "falling back to MAILBOX to cap latency",
                             acquire_dt / 1000.0);
                }
            } else {
                b->fifo_slow_acquires = 0;
            }
        }
        if (r == VK_ERROR_OUT_OF_DATE_KHR) {
            b->present_out_of_date++;
            b->swapchain_stale = true;
            continue;
        }
        if (r == VK_SUBOPTIMAL_KHR) b->acquire_suboptimal++;
        if (r == VK_TIMEOUT) {
            // FIFO queue full for a whole second (compositor
            // stalled): drop this one present instead of failing
            // open. Semaphore was not signalled, slot stays clean.
            ZFG_LOGE("vkAcquireNextImageKHR timed out; dropping present");
            if (dropped_out) *dropped_out = true;
            return ZerofgBridgeStatus::kOk;
        }
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
            ZFG_LOGE("vkAcquireNextImageKHR failed: %s", vk_result_string(r));
            return ZerofgBridgeStatus::kVulkanError;
        }

        VkCommandBufferAllocateInfo acbi = {};
        acbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        acbi.commandPool = b->command_pool;
        acbi.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        acbi.commandBufferCount = 1;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        r = vkAllocateCommandBuffers(b->device, &acbi, &cmd);
        if (r != VK_SUCCESS) return ZerofgBridgeStatus::kVulkanError;
        VkCommandBufferBeginInfo begin = {};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(cmd, &begin);
        VkImage swap_image = b->swapchain_images[image_index];
        image_barrier(cmd, swap_image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        image_barrier(cmd, src_image, *src_layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        *src_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        // Display mode + overscan (feature 6) own the aspect here:
        // with frame generation on, the layout gives the bridge the
        // full surface and this blit letterboxes / crops / stretches
        // / shrinks per the setting (see compute_present_blit_rect).
        // Same single blit as before, no extra pass; a black clear
        // is recorded first only when the dst leaves bars.
        PresentBlitRect rect = compute_present_blit_rect(
            width, height, b->swapchain_extent.width,
            b->swapchain_extent.height, b->config.display_mode,
            b->config.overscan_percent);
        if (rect.needs_clear) {
            VkClearColorValue black = {{0.0f, 0.0f, 0.0f, 1.0f}};
            VkImageSubresourceRange range = {};
            range.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            range.levelCount = 1;
            range.layerCount = 1;
            vkCmdClearColorImage(cmd, swap_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                 &black, 1, &range);
        }
        VkImageBlit blit = {};
        blit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        blit.srcSubresource.layerCount = 1;
        blit.srcOffsets[0].x = rect.src_x0;
        blit.srcOffsets[0].y = rect.src_y0;
        blit.srcOffsets[1].x = rect.src_x1;
        blit.srcOffsets[1].y = rect.src_y1;
        blit.srcOffsets[1].z = 1;
        blit.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        blit.dstSubresource.layerCount = 1;
        blit.dstOffsets[0].x = rect.dst_x0;
        blit.dstOffsets[0].y = rect.dst_y0;
        blit.dstOffsets[1].x = rect.dst_x1;
        blit.dstOffsets[1].y = rect.dst_y1;
        blit.dstOffsets[1].z = 1;
        vkCmdBlitImage(cmd, src_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       swap_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       1, &blit, VK_FILTER_LINEAR);
        image_barrier(cmd, swap_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                      VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        vkEndCommandBuffer(cmd);

        // Submit and present WITHOUT waiting. Ordering safety: this
        // blit is submitted to the same queue after the
        // convert+interpolate submission that produced src_image,
        // so GPU execution is ordered; the layout barrier above
        // (compute/transfer write -> transfer read, chosen from the
        // tracked src layout) provides the memory dependency. The
        // present waits render_finished; the slot fence (signalled
        // when the blit completes) is only waited on ring reuse.
        VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        VkSubmitInfo submit = {};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.waitSemaphoreCount = 1;
        submit.pWaitSemaphores = &ps.image_available;
        submit.pWaitDstStageMask = &wait_stage;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmd;
        submit.signalSemaphoreCount = 1;
        submit.pSignalSemaphores = &ps.render_finished;
        r = vkQueueSubmit(b->queue, 1, &submit, ps.fence);
        if (r != VK_SUCCESS) {
            vkFreeCommandBuffers(b->device, b->command_pool, 1, &cmd);
            return ZerofgBridgeStatus::kVulkanError;
        }
        ps.cmd = cmd;
        ps.in_flight = true;

        VkPresentInfoKHR present = {};
        present.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
        present.waitSemaphoreCount = 1;
        present.pWaitSemaphores = &ps.render_finished;
        present.swapchainCount = 1;
        present.pSwapchains = &b->swapchain;
        present.pImageIndices = &image_index;
        // Present id for vkWaitForPresentKHR feedback (only when
        // the extension+feature are enabled, and only used to bound
        // the R hold in the FIFO path). Ids increase monotonically
        // for the life of the bridge, which also satisfies a
        // recreated swapchain.
        uint64_t present_id = 0;
        ZfgPresentIdKHR present_id_info = {};
        if (b->present_wait_enabled) {
            present_id = ++b->next_present_id;
            present_id_info.sType = (VkStructureType)1000294000;
            present_id_info.swapchainCount = 1;
            present_id_info.pPresentIds = &present_id;
            present.pNext = &present_id_info;
        }
        // display_timing: desiredPresentTime = scheduler deadline
        // (CLOCK_MONOTONIC ns, same clock as now_us). Chained ahead
        // of the present-id struct when both are active. The id is
        // recorded in the desired ring so past-presentation
        // feedback can be matched against what we asked for.
        ZfgPresentTimeGOOGLE present_time = {};
        ZfgPresentTimesInfoGOOGLE present_times_info = {};
        if (b->present_strategy ==
                ZerofgBridge::PresentStrategy::kMailboxDisplayTiming &&
            desired_present_us != 0) {
            present_time.presentID = ++b->next_dt_present_id;
            present_time.desiredPresentTime = desired_present_us * 1000ull;
            present_times_info.sType = (VkStructureType)1000077000;
            present_times_info.pNext = present.pNext;
            present_times_info.swapchainCount = 1;
            present_times_info.pTimes = &present_time;
            present.pNext = &present_times_info;
            auto &slot = b->desired_ring[b->desired_ring_next];
            slot.id = present_time.presentID;
            slot.desired_us = desired_present_us;
            b->desired_ring_next =
                (b->desired_ring_next + 1) % 128;
        }
        r = vkQueuePresentKHR(b->queue, &present);
        if ((r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) && present_id_out)
            *present_id_out = present_id;
        if (r == VK_ERROR_OUT_OF_DATE_KHR) {
            b->present_out_of_date++;
            b->swapchain_stale = true;
            continue;
        }
        if (r == VK_SUBOPTIMAL_KHR) {
            // Expected every present with IDENTITY preTransform vs
            // ROTATE_90 currentTransform. Do NOT mark stale: that
            // recreated the swapchain (with vkQueueWaitIdle) before
            // the next present, ~2x/frame, defeating skip-unchanged.
            b->present_suboptimal++;
            if (!b->suboptimal_logged) {
                b->suboptimal_logged = true;
                ZFG_LOGI("present: VK_SUBOPTIMAL_KHR (expected with identity "
                         "preTransform; presenting on, no recreate)");
            }
        }
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
            ZFG_LOGE("vkQueuePresentKHR failed: %s", vk_result_string(r));
            return ZerofgBridgeStatus::kVulkanError;
        }
        // MAILBOX cooldown (FIFO fallback path only): after enough
        // plain-MAILBOX presents, retry FIFO once (next present
        // recreates via swapchain_stale). If acquires block
        // sustainedly again the valve re-latches after 90 slow
        // acquires, so worst case is a brief FIFO probe every
        // ~1800 presents, not permanent MAILBOX. Under
        // display_timing prefer_mailbox is never set, so this
        // cannot fire there.
        if (b->prefer_mailbox &&
            b->present_strategy ==
                ZerofgBridge::PresentStrategy::kMailboxPlain &&
            ++b->mailbox_presents >= ZerofgBridge::kMailboxCooldownPresents) {
            b->prefer_mailbox = false;
            b->fifo_slow_acquires = 0;
            b->mailbox_presents = 0;
            b->swapchain_stale = true;
            ZFG_LOGI("MAILBOX cooldown over (%llu presents); retrying FIFO",
                     (unsigned long long)ZerofgBridge::kMailboxCooldownPresents);
        }
        return ZerofgBridgeStatus::kOk;
    }
    return ZerofgBridgeStatus::kVulkanError;
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

ZerofgBridge *zerofg_bridge_create(ANativeWindow *window,
                                   uint32_t width, uint32_t height,
                                   const ZerofgBridgeConfig *config) {
    if (!window || !config || !config->enabled) return nullptr;
    // Install the session-log sink first so even device-creation
    // failures land in Chiaki's session log, not only logcat.
    g_log_fn = config->log_fn;
    g_log_user = config->log_user;
    ZFG_LOGI("zerofg_bridge_create: starting (%ux%u, window %dx%d)", width, height,
             ANativeWindow_getWidth(window), ANativeWindow_getHeight(window));
    ZerofgBridge *b = new ZerofgBridge();
    b->config = *config;
    normalize_display_config(&b->config.display_mode,
                             &b->config.overscan_percent);
    b->window = window;
    b->width = width;
    b->height = height;

    ZerofgBridgeStatus st = create_vulkan_device(b);
    if (st != ZerofgBridgeStatus::kOk) {
        ZFG_LOGE("zerofg_bridge_create: Vulkan device failed: %s",
                 zerofg_bridge_status_string(st));
        zerofg_bridge_destroy(b);
        return nullptr;
    }
    st = create_interpolator(b);
    if (st != ZerofgBridgeStatus::kOk) {
        ZFG_LOGE("zerofg_bridge_create: Interpolator failed: %s",
                 zerofg_bridge_status_string(st));
        zerofg_bridge_destroy(b);
        return nullptr;
    }
    st = create_convert_pipeline(b);
    if (st != ZerofgBridgeStatus::kOk) {
        ZFG_LOGE("zerofg_bridge_create: convert pipeline failed: %s",
                 zerofg_bridge_status_string(st));
        zerofg_bridge_destroy(b);
        return nullptr;
    }
    // Motion pipeline is optional: failure degrades Adaptive to
    // always-generate, it never fails the bridge open.
    create_motion_pipeline(b);
    st = create_swapchain(b, VK_NULL_HANDLE);
    if (st != ZerofgBridgeStatus::kOk) {
        ZFG_LOGE("zerofg_bridge_create: swapchain failed: %s",
                 zerofg_bridge_status_string(st));
        zerofg_bridge_destroy(b);
        return nullptr;
    }
    ZFG_LOGI("zerofg_bridge_create: bridge created (%ux%u) fg mode %s "
             "multiplier %.1fx phase %.3f strategy %s motion %s "
             "display_mode %d overscan %d%%",
             width, height, bridge_manual_mode(b) ? "manual" : "adaptive",
             bridge_multiplier_tenths(b) / 10.0, (double)bridge_phase(b),
             present_strategy_string(b->present_strategy),
             b->motion_ok ? "on" : "off (adaptive always generates)",
             b->config.display_mode, b->config.overscan_percent);
    return b;
}

void zerofg_bridge_destroy(ZerofgBridge *bridge) {
    if (!bridge) return;
    ZerofgBridge *b = bridge;
    std::unique_lock<std::mutex> lock(b->mutex);  // unique_lock: unlock() before delete below
    if (b->device != VK_NULL_HANDLE && b->queue != VK_NULL_HANDLE) {
        vkQueueWaitIdle(b->queue);
    }
    // Slots first (they own images that may be in flight on the queue;
    // the wait above guarantees nothing is running).
    for (int i = 0; i < ZerofgBridge::kSlotCount; i++) destroy_slot(b, &b->slots[i]);
    destroy_image(b, b->generated_image, b->generated_memory, b->generated_view);
    if (b->convert_pool != VK_NULL_HANDLE) vkDestroyDescriptorPool(b->device, b->convert_pool, nullptr);
    if (b->convert_sampler != VK_NULL_HANDLE) vkDestroySampler(b->device, b->convert_sampler, nullptr);
    if (b->convert_pipeline != VK_NULL_HANDLE) vkDestroyPipeline(b->device, b->convert_pipeline, nullptr);
    if (b->convert_pipeline_layout != VK_NULL_HANDLE) {
        vkDestroyPipelineLayout(b->device, b->convert_pipeline_layout, nullptr);
    }
    if (b->convert_layout != VK_NULL_HANDLE) {
        vkDestroyDescriptorSetLayout(b->device, b->convert_layout, nullptr);
    }
    if (b->convert_shader != VK_NULL_HANDLE) vkDestroyShaderModule(b->device, b->convert_shader, nullptr);
    // Motion pipeline (may be partially built if creation degraded).
    if (b->motion_pool != VK_NULL_HANDLE) vkDestroyDescriptorPool(b->device, b->motion_pool, nullptr);
    if (b->motion_sampler != VK_NULL_HANDLE) vkDestroySampler(b->device, b->motion_sampler, nullptr);
    if (b->motion_pipeline != VK_NULL_HANDLE) vkDestroyPipeline(b->device, b->motion_pipeline, nullptr);
    if (b->motion_pipeline_layout != VK_NULL_HANDLE) {
        vkDestroyPipelineLayout(b->device, b->motion_pipeline_layout, nullptr);
    }
    if (b->motion_layout != VK_NULL_HANDLE) {
        vkDestroyDescriptorSetLayout(b->device, b->motion_layout, nullptr);
    }
    if (b->motion_shader != VK_NULL_HANDLE) vkDestroyShaderModule(b->device, b->motion_shader, nullptr);
    for (int i = 0; i < 3; i++) {
        if (b->motion_mapped[i]) vkUnmapMemory(b->device, b->motion_memory[i]);
        if (b->motion_buffers[i] != VK_NULL_HANDLE) vkDestroyBuffer(b->device, b->motion_buffers[i], nullptr);
        if (b->motion_memory[i] != VK_NULL_HANDLE) vkFreeMemory(b->device, b->motion_memory[i], nullptr);
    }
    // External-format pipeline (may never have been built). Sampler
    // before conversion: the sampler references the conversion.
    if (b->external_pool != VK_NULL_HANDLE) vkDestroyDescriptorPool(b->device, b->external_pool, nullptr);
    if (b->external_pipeline != VK_NULL_HANDLE) vkDestroyPipeline(b->device, b->external_pipeline, nullptr);
    if (b->external_pipeline_layout != VK_NULL_HANDLE) {
        vkDestroyPipelineLayout(b->device, b->external_pipeline_layout, nullptr);
    }
    if (b->external_layout != VK_NULL_HANDLE) {
        vkDestroyDescriptorSetLayout(b->device, b->external_layout, nullptr);
    }
    if (b->external_shader != VK_NULL_HANDLE) vkDestroyShaderModule(b->device, b->external_shader, nullptr);
    if (b->external_sampler != VK_NULL_HANDLE) vkDestroySampler(b->device, b->external_sampler, nullptr);
    if (b->external_conversion != VK_NULL_HANDLE &&
        b->vkDestroySamplerYcbcrConversion_) {
        b->vkDestroySamplerYcbcrConversion_(b->device, b->external_conversion, nullptr);
    }
    b->interpolator.reset();
    if (b->swapchain != VK_NULL_HANDLE) vkDestroySwapchainKHR(b->device, b->swapchain, nullptr);
    for (int i = 0; i < 3; i++) {
        if (b->context_fences[i] != VK_NULL_HANDLE) vkDestroyFence(b->device, b->context_fences[i], nullptr);
    }
    for (int i = 0; i < ZerofgBridge::kPresentSlotCount; i++) {
        auto &ps = b->present_slots[i];
        if (ps.image_available != VK_NULL_HANDLE) vkDestroySemaphore(b->device, ps.image_available, nullptr);
        if (ps.render_finished != VK_NULL_HANDLE) vkDestroySemaphore(b->device, ps.render_finished, nullptr);
        if (ps.fence != VK_NULL_HANDLE) vkDestroyFence(b->device, ps.fence, nullptr);
    }
    if (b->timestamp_pool != VK_NULL_HANDLE) vkDestroyQueryPool(b->device, b->timestamp_pool, nullptr);
    for (int i = 0; i < 3; i++) {
        if (b->context_cmds[i] != VK_NULL_HANDLE) {
            vkFreeCommandBuffers(b->device, b->command_pool, 1, &b->context_cmds[i]);
        }
    }
    for (int i = 0; i < ZerofgBridge::kPresentSlotCount; i++) {
        if (b->present_slots[i].cmd != VK_NULL_HANDLE) {
            vkFreeCommandBuffers(b->device, b->command_pool, 1, &b->present_slots[i].cmd);
        }
    }
    if (b->command_pool != VK_NULL_HANDLE) vkDestroyCommandPool(b->device, b->command_pool, nullptr);
    if (b->device != VK_NULL_HANDLE) vkDestroyDevice(b->device, nullptr);
    if (b->surface != VK_NULL_HANDLE) vkDestroySurfaceKHR(b->instance, b->surface, nullptr);
    if (b->instance != VK_NULL_HANDLE) vkDestroyInstance(b->instance, nullptr);
    lock.unlock();  // mutex lives inside the bridge; release before delete
    delete b;
    g_log_fn = nullptr;
    g_log_user = nullptr;
}

ZerofgBridgeStatus zerofg_bridge_set_enabled(ZerofgBridge *bridge, bool enabled) {
    if (!bridge) return ZerofgBridgeStatus::kNotInitialised;
    std::lock_guard<std::mutex> lock(bridge->mutex);
    bridge->config.enabled = enabled;
    // When disabled mid-stream, on_frame() releases buffers and presents
    // nothing; the decoder's fail-open path (video-decoder.c) must then
    // restart the decoder in stock mode. The Settings UI tells Ashton
    // the toggle takes effect on the next connect, so this path is a
    // safety net, not the normal flow.
    return ZerofgBridgeStatus::kOk;
}

bool zerofg_bridge_is_enabled(const ZerofgBridge *bridge) {
    if (!bridge) return false;
    std::lock_guard<std::mutex> lock(bridge->mutex);
    return bridge->config.enabled;
}

void zerofg_bridge_set_display_mode(ZerofgBridge *bridge, int display_mode,
                                    int overscan_percent) {
    if (!bridge) return;
    normalize_display_config(&display_mode, &overscan_percent);
    std::lock_guard<std::mutex> lock(bridge->mutex);
    if (bridge->config.display_mode == display_mode &&
        bridge->config.overscan_percent == overscan_percent)
        return;
    bridge->config.display_mode = display_mode;
    bridge->config.overscan_percent = overscan_percent;
    ZFG_LOGI("display mode updated live: mode %d overscan %d%%",
             display_mode, overscan_percent);
}

ZerofgBridgeStatus zerofg_bridge_on_frame(ZerofgBridge *bridge,
                                          AHardwareBuffer *hardware_buffer,
                                          uint64_t sequence,
                                          int64_t presentation_time_us,
                                          uint32_t width, uint32_t height,
                                          int32_t ahb_format) {
    if (!bridge) return ZerofgBridgeStatus::kNotInitialised;
    if (!hardware_buffer) {
        // Nothing to release; ownership never transferred.
        ZFG_LOGE("on_frame: null hardware_buffer");
        return ZerofgBridgeStatus::kUnsupported;
    }
    std::lock_guard<std::mutex> lock(bridge->mutex);
    const uint64_t arrival_us = now_us();
    if (bridge->failed_open) {
        AHardwareBuffer_release(hardware_buffer);
        return ZerofgBridgeStatus::kZeroFgError;
    }
    if (!bridge->config.enabled) {
        // Toggle off: the decoder should not be calling us, but if it
        // does, release the buffer and do nothing.
        AHardwareBuffer_release(hardware_buffer);
        return ZerofgBridgeStatus::kOk;
    }
    if (width == 0 || height == 0) {
        AHardwareBuffer_release(hardware_buffer);
        return ZerofgBridgeStatus::kUnsupported;
    }
    if (sequence <= bridge->last_sequence && bridge->last_sequence != 0) {
        // Out-of-order / duplicate frame: drop it, keep the last pair.
        AHardwareBuffer_release(hardware_buffer);
        return ZerofgBridgeStatus::kOk;
    }

    bridge->stats.real_frames_received++;

    // Input interval (for pacing + timing log). EMA so one network
    // hiccup does not wreck the pace; clamped to sane stream rates.
    if (bridge->last_arrival_us != 0) {
        uint64_t interval = arrival_us - bridge->last_arrival_us;
        // Stale pair: after a long arrival gap (stall, scene jump,
        // reconnect) the stored previous frame is too old to
        // interpolate against this one — it would smear across the
        // gap. Drop the pair so this frame presents real-only, and
        // do not learn the gap as the frame interval. Only once
        // the EMA is established, so startup jitter cannot trip it.
        uint64_t gap_limit = bridge->interval_ema_us * 2;
        if (gap_limit < 80000) gap_limit = 80000;
        if (bridge->interval_ema_us != 0 && interval > gap_limit) {
            if (bridge->have_previous) {
                ZFG_LOGI("on_frame: arrival gap %.1f ms (limit %.1f ms); "
                         "dropping stale pair, real-only frame",
                         interval / 1000.0, gap_limit / 1000.0);
            }
            bridge->have_previous = false;
            bridge->previous = nullptr;
            bridge->current = nullptr;
            // Resync pacing state across the gap: scheduler grid,
            // manual credit and adaptive motion state all describe
            // the pre-gap stream and would mis-pace/mis-skip the
            // first frames after it.
            bridge->last_output_deadline_us = 0;
            bridge->manual_credit_tenths = 0;
            bridge->adaptive_skipping = false;
            bridge->motion_ema_valid = false;
            for (int i = 0; i < 3; i++) bridge->motion_pending[i] = false;
        } else if (interval >= 4000 && interval <= 100000) {
            bridge->interval_ema_us = bridge->interval_ema_us == 0
                ? interval
                : (bridge->interval_ema_us * 7 + interval) / 8;
            bridge->timing.interval_sum += interval;
            bridge->timing.interval_n++;
        }
    }
    bridge->last_arrival_us = arrival_us;

    // Take the next slot, releasing the oldest one in the ring.
    // Async: the slot's last submission (3 frames ago) must be done
    // before its imported image/descriptor set are touched. Wait its
    // fence — in steady state it signalled long ago, so this is ~0;
    // the wait is measured into present-wait timing either way.
    const int slot_index = bridge->slot_next;
    bridge->slot_next = (bridge->slot_next + 1) % ZerofgBridge::kSlotCount;
    ZerofgFrameSlot *slot = &bridge->slots[slot_index];
    if (slot->in_use && bridge->slot_fences[slot_index] != VK_NULL_HANDLE) {
        uint64_t wait_t0 = now_us();
        VkResult wr = vkWaitForFences(bridge->device, 1,
                                      &bridge->slot_fences[slot_index],
                                      VK_TRUE, 50000000ull);  // 50 ms
        uint64_t wait_dt = now_us() - wait_t0;
        bridge->timing.present_wait_sum += wait_dt;
        if (wait_dt > bridge->timing.present_wait_max) {
            bridge->timing.present_wait_max = wait_dt;
        }
        if (wr != VK_SUCCESS) {
            ZFG_LOGE("on_frame: slot %d fence wait failed: %s",
                     slot_index, vk_result_string(wr));
            AHardwareBuffer_release(hardware_buffer);
            bridge->failed_open = true;
            bridge->stats.failures++;
            return ZerofgBridgeStatus::kVulkanError;
        }
    }
    release_slot(bridge, slot);
    slot->hardware_buffer = hardware_buffer;
    slot->sequence = sequence;
    slot->presentation_time_us = presentation_time_us;
    slot->width = width;
    slot->height = height;
    slot->ahb_format = ahb_format;
    slot->convert_set = bridge->convert_sets[slot_index];
    slot->external_convert_set = bridge->external_convert_sets[slot_index];
    slot->in_use = true;

    ZerofgBridgeStatus st = import_frame(bridge, slot);
    if (st != ZerofgBridgeStatus::kOk) goto fail;
    st = ensure_size(bridge, width, height);
    if (st != ZerofgBridgeStatus::kOk) goto fail;

    // Record convert (+ Interpolate when a pair is ready) into one
    // command buffer and submit WITHOUT waiting (async). The context
    // fence is waited only when this context is reused 3 frames
    // later; slot fences above guarantee image/descriptor lifetime.
    // Present blits submitted after this on the same queue are
    // GPU-ordered behind it (see present_image).
    {
        const uint32_t context_index = bridge->context_next;
        VkFence fence = bridge->context_fences[context_index];
        // Reuse: previous submission on this context must be done
        // before ZeroFG reuses its internal resources / we free its
        // command buffer / read its timestamps.
        uint64_t wait_t0 = now_us();
        VkResult fr = vkWaitForFences(bridge->device, 1, &fence, VK_TRUE, 50000000ull);
        uint64_t wait_dt = now_us() - wait_t0;
        bridge->timing.present_wait_sum += wait_dt;
        if (wait_dt > bridge->timing.present_wait_max) {
            bridge->timing.present_wait_max = wait_dt;
        }
        if (fr != VK_SUCCESS) {
            ZFG_LOGE("on_frame: context %u fence wait failed: %s",
                     context_index, vk_result_string(fr));
            st = ZerofgBridgeStatus::kVulkanError;
            goto fail;
        }
        if (bridge->context_cmds[context_index] != VK_NULL_HANDLE) {
            vkFreeCommandBuffers(bridge->device, bridge->command_pool, 1,
                                 &bridge->context_cmds[context_index]);
            bridge->context_cmds[context_index] = VK_NULL_HANDLE;
        }
        // Collect GPU timestamps from that context's last submission.
        if (bridge->timestamps_ok && bridge->context_timestamps_pending[context_index]) {
            uint64_t ts[4] = {0, 0, 0, 0};
            VkResult qr = vkGetQueryPoolResults(
                bridge->device, bridge->timestamp_pool, context_index * 4, 4,
                sizeof(ts), ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT);
            if (qr == VK_SUCCESS && ts[1] >= ts[0]) {
                uint64_t convert_us = (uint64_t)((ts[1] - ts[0]) *
                                      (double)bridge->timestamp_period_ns / 1000.0);
                bridge->timing.convert_sum += convert_us;
                bridge->timing.convert_n++;
                if (convert_us > bridge->timing.convert_max) {
                    bridge->timing.convert_max = convert_us;
                }
                if (ts[2] >= ts[1] && ts[2] != ts[1]) {
                    uint64_t interp_us = (uint64_t)((ts[2] - ts[1]) *
                                          (double)bridge->timestamp_period_ns / 1000.0);
                    bridge->timing.interp_sum += interp_us;
                    bridge->timing.interp_n++;
                    if (interp_us > bridge->timing.interp_max) {
                        bridge->timing.interp_max = interp_us;
                    }
                    bridge->stats.last_generate_time_us = convert_us + interp_us;
                    if (convert_us + interp_us > bridge->stats.max_generate_time_us) {
                        bridge->stats.max_generate_time_us = convert_us + interp_us;
                    }
                }
            }
            bridge->context_timestamps_pending[context_index] = false;
        }
        // Collect motion readback before this context's fence is
        // reset: the previous pair's result (1 frame old, fence
        // already signalled in steady state) drives this frame's
        // adaptive generate/skip decision below. Bounded wait,
        // never fail-open (see collect_motion_results).
        if (!bridge_manual_mode(bridge)) collect_motion_results(bridge);
        vkResetFences(bridge->device, 1, &fence);

        VkCommandBufferAllocateInfo acbi = {};
        acbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        acbi.commandPool = bridge->command_pool;
        acbi.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        acbi.commandBufferCount = 1;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        if (vkAllocateCommandBuffers(bridge->device, &acbi, &cmd) != VK_SUCCESS) {
            st = ZerofgBridgeStatus::kVulkanError;
            goto fail;
        }
        VkCommandBufferBeginInfo begin = {};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(cmd, &begin);
        const bool use_ts = bridge->timestamps_ok;
        if (use_ts) {
            vkCmdResetQueryPool(cmd, bridge->timestamp_pool, context_index * 4, 4);
            vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                bridge->timestamp_pool, context_index * 4 + 0);
        }
        st = record_convert(bridge, slot, cmd);
        if (st != ZerofgBridgeStatus::kOk) {
            vkEndCommandBuffer(cmd);
            vkFreeCommandBuffers(bridge->device, bridge->command_pool, 1, &cmd);
            goto fail;
        }
        if (use_ts) {
            vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                bridge->timestamp_pool, context_index * 4 + 1);
        }

        bool have_pair = bridge->have_previous && bridge->previous != nullptr;
        if (have_pair && (bridge->previous->width != width ||
                          bridge->previous->height != height)) {
            ZFG_LOGI("on_frame: previous frame %ux%u vs current %ux%u; "
                     "dropping stale pair, real-only frame",
                     bridge->previous->width, bridge->previous->height,
                     width, height);
            bridge->have_previous = false;
            bridge->previous = nullptr;
            bridge->current = nullptr;
            have_pair = false;
            bridge->last_output_deadline_us = 0;
            bridge->manual_credit_tenths = 0;
            bridge->adaptive_skipping = false;
            bridge->motion_ema_valid = false;
            for (int i = 0; i < 3; i++) bridge->motion_pending[i] = false;
        }
        // Generate/skip decision for this pair.
        //   Manual: credit += (multiplier - 1) per pair interval
        //     (integer tenths); generate when credit >= 1.0.
        //     2.0x generates every pair, 1.5x every other pair.
        //   Adaptive: collect the previous pair's motion result
        //     (bounded fence wait, never fail-open) and skip while
        //     the hysteresis state says motion is high. Motion is
        //     still measured on skipped pairs so exit is detected.
        bool generate = false;
        bool manual_skip = false;
        bool adaptive_skip = false;
        if (have_pair) {
            bridge->timing.pair_n++;
            if (bridge_manual_mode(bridge)) {
                bridge->manual_credit_tenths +=
                    (int)bridge_multiplier_tenths(bridge) - 10;
                if (bridge->manual_credit_tenths >= 10) {
                    bridge->manual_credit_tenths -= 10;
                    generate = true;
                } else {
                    manual_skip = true;
                    bridge->timing.manual_skip_n++;
                }
            } else {
                // Motion was collected above, before the context
                // fence reset.
                if (bridge->motion_ok && bridge->adaptive_skipping) {
                    adaptive_skip = true;
                    bridge->timing.adaptive_skip_n++;
                    bridge->cum_adaptive_skips++;
                } else {
                    generate = true;
                }
            }
            if (generate) {
                bridge->timing.gen_n++;
                bridge->cum_generate_decisions++;
            }
        }
        if (have_pair && !bridge_manual_mode(bridge) && bridge->motion_ok) {
            record_motion(bridge, bridge->previous, slot, cmd, context_index);
        }
        if (generate) {
            st = generate_frame(bridge, bridge->previous, slot, cmd, context_index,
                                bridge_phase(bridge));
            if (st != ZerofgBridgeStatus::kOk) {
                vkEndCommandBuffer(cmd);
                vkFreeCommandBuffers(bridge->device, bridge->command_pool, 1, &cmd);
                goto fail;
            }
        }
        if (use_ts) {
            vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                bridge->timestamp_pool, context_index * 4 + 2);
            vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                                bridge->timestamp_pool, context_index * 4 + 3);
        }
        vkEndCommandBuffer(cmd);
        VkSubmitInfo submit = {};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmd;
        VkResult sr = vkQueueSubmit(bridge->queue, 1, &submit, fence);
        if (sr != VK_SUCCESS) {
            vkFreeCommandBuffers(bridge->device, bridge->command_pool, 1, &cmd);
            st = ZerofgBridgeStatus::kVulkanError;
            goto fail;
        }
        bridge->context_cmds[context_index] = cmd;
        bridge->context_timestamps_pending[context_index] = use_ts;
        bridge->slot_fences[slot_index] = fence;
        bridge->context_next = (context_index + 1) % 3;

        // Present via the output-deadline scheduler (see helpers):
        // S first (when generated), then R, each at its deadline =
        // last_output + step, clamped to ready time. Under
        // MAILBOX+display_timing each present is queued a lead
        // before its deadline with desiredPresentTime = deadline;
        // under FIFO/plain MAILBOX we sleep to the deadline and
        // present then. Adaptive skip and no-pair frames present R
        // immediately and resync the scheduler — that immediacy is
        // the latency win of skipping. Manual-skip R still goes
        // through the scheduler (it is the next output), with the
        // deadline clamped to arrival when last+step is already
        // past and the next deadline taken from the actual.
        // R's deadline is hard-capped at arrival + step + 2 ms in
        // every paced path: pacing must never chase a late display
        // grid into extra latency (the FIFO log's lesson).
        const uint64_t step_us = bridge_step_us(bridge);
        uint64_t s_present_id = 0;
        bool s_dropped = false;
        uint64_t s_present_us = 0;
        if (generate) {
            uint64_t s_deadline = scheduler_deadline_us(bridge, now_us());
            wait_until_deadline(bridge, s_deadline,
                                display_timing_lead_us(bridge));
            st = present_image(bridge, bridge->generated_image,
                               &bridge->generated_layout, width, height,
                               &s_present_id, &s_dropped, s_deadline);
            if (st != ZerofgBridgeStatus::kOk) goto fail;
            s_present_us = now_us();
            if (s_dropped) {
                // S never reached the screen: count it skipped,
                // present R immediately, resync the scheduler.
                bridge->stats.generated_frames_skipped++;
                bridge->last_output_deadline_us = 0;
            } else {
                bridge->stats.generated_frames_presented++;
                bridge->last_output_deadline_us = s_deadline;
                note_present_for_stats(bridge, s_present_us);
            }
            // R sat on screen from its present until S replaced it.
            // Deviation is measured against the scheduler step
            // (interval/multiplier), the even-cadence target.
            if (!s_dropped && bridge->last_real_present_us != 0 &&
                step_us != 0 && bridge->interval_ema_us >= 25000) {
                uint64_t dur = s_present_us - bridge->last_real_present_us;
                uint64_t dev = dur > step_us ? dur - step_us : step_us - dur;
                bridge->timing.r_dur_sum += dur;
                bridge->timing.r_dur_n++;
                if (dev > bridge->timing.r_dur_max_dev) bridge->timing.r_dur_max_dev = dev;
            }
            bridge->last_s_present_us = s_dropped ? 0 : s_present_us;
        }

        bool r_dropped = false;
        (void)manual_skip;  // paced path below covers generate + manual skip
        uint64_t r_deadline = now_us();
        if (adaptive_skip || !have_pair || s_dropped) {
            // Immediate R: adaptive skip's whole point is showing
            // the real frame with no pacing hold; no-pair (first /
            // stale / resize) and dropped-S likewise resync.
            r_deadline = now_us();
        } else {
            // Generated pair or manual skip: R is the next output.
            r_deadline = scheduler_deadline_us(bridge, now_us());
            if (step_us != 0) {
                uint64_t cap = arrival_us + step_us + 2000;
                if (r_deadline > cap) r_deadline = cap;
            }
            // present_wait (FIFO path only): wait for S to be
            // displayed, but bounded by the R deadline minus 1 ms
            // so it can only consume part of the pacing sleep,
            // never extend it past the cap. A late display is
            // logged via pw-display and otherwise ignored — we do
            // not chase it. Error disables present_wait.
            if (generate && !s_dropped && bridge->present_wait_enabled &&
                bridge->present_strategy ==
                    ZerofgBridge::PresentStrategy::kFifo &&
                s_present_id != 0 && bridge->swapchain != VK_NULL_HANDLE) {
                uint64_t now = now_us();
                uint64_t bound = r_deadline > 1000 ? r_deadline - 1000 : 0;
                if (bound > now) {
                    VkResult wr = bridge->vkWaitForPresentKHR_(
                        bridge->device, bridge->swapchain, s_present_id,
                        (bound - now) * 1000ull);
                    uint64_t displayed_us = now_us();
                    if (wr == VK_SUCCESS) {
                        bridge->timing.pw_display_sum +=
                            displayed_us - s_present_us;
                        bridge->timing.pw_display_n++;
                        bridge->timing.pacing_sleep_sum +=
                            displayed_us - now;
                    } else if (wr == VK_TIMEOUT) {
                        bridge->timing.pw_timeouts++;
                        bridge->timing.pacing_sleep_sum +=
                            displayed_us - now;
                    } else {
                        ZFG_LOGE("vkWaitForPresentKHR failed: %s; disabling, "
                                 "sleep pacing",
                                 vk_result_string(wr));
                        bridge->present_wait_enabled = false;
                    }
                }
            }
            wait_until_deadline(bridge, r_deadline,
                                display_timing_lead_us(bridge));
        }
        st = present_image(bridge, slot->rgb_image, &slot->rgb_layout, width, height,
                           nullptr, &r_dropped, r_deadline);
        if (st != ZerofgBridgeStatus::kOk) goto fail;
        uint64_t r_present_us = now_us();
        if (!r_dropped) {
            bridge->stats.real_frames_presented++;
            bridge->last_real_present_us = r_present_us;
            note_present_for_stats(bridge, r_present_us);
            // Next deadline is taken from the actual output: the
            // deadline we paced to, or now for immediate presents
            // (adaptive skip / no-pair resync). If acquire blocked
            // well past the deadline (FIFO queue), resync to now
            // rather than bursting the next outputs to catch up.
            bridge->last_output_deadline_us =
                (r_present_us > r_deadline + step_us && step_us != 0)
                    ? r_present_us
                    : r_deadline;
        } else {
            bridge->last_output_deadline_us = 0;
        }
        // S sat on screen from its present until R replaced it.
        if (!r_dropped && generate && bridge->last_s_present_us != 0 &&
            step_us != 0 && bridge->interval_ema_us >= 25000) {
            uint64_t dur = r_present_us - bridge->last_s_present_us;
            uint64_t dev = dur > step_us ? dur - step_us : step_us - dur;
            bridge->timing.s_dur_sum += dur;
            bridge->timing.s_dur_n++;
            if (dev > bridge->timing.s_dur_max_dev) bridge->timing.s_dur_max_dev = dev;
        }
        // display_timing feedback: poll past-presentation timings
        // every 30 real frames (cheap, and the entries accumulate
        // in the driver between polls).
        if (++bridge->presents_since_dt_poll >= 30) {
            bridge->presents_since_dt_poll = 0;
            poll_display_timing(bridge);
        }

        uint64_t arrival_present = r_present_us - arrival_us;
        bridge->timing.arrival_present_sum += arrival_present;
        if (arrival_present > bridge->timing.arrival_present_max) {
            bridge->timing.arrival_present_max = arrival_present;
        }
        // Feature 7 HUD EMA (same arrival->present sample as the
        // timing window, but recent-weighted and only for frames
        // that actually presented).
        if (!r_dropped) {
            double sample_ms = arrival_present / 1000.0;
            bridge->arrival_present_ema_ms =
                bridge->arrival_present_ema_ms < 0.0
                    ? sample_ms
                    : 0.9 * bridge->arrival_present_ema_ms + 0.1 * sample_ms;
        }
        bridge->timing.frames++;
        if (bridge->timing.frames >= 300) {
            // Refresh duration can change mid-session (panel rate
            // switch); relearn it once per timing window.
            if (bridge->present_strategy ==
                ZerofgBridge::PresentStrategy::kMailboxDisplayTiming) {
                query_refresh_duration(bridge);
                poll_display_timing(bridge);
            }
            auto &t = bridge->timing;
            auto avg_ms = [](uint64_t sum, uint64_t n) {
                return n ? (double)sum / (double)n / 1000.0 : 0.0;
            };
            ZFG_LOGI("timing (%llu frames): input %.1f fps, convert avg %.2f worst %.2f ms, "
                     "interpolate avg %.2f worst %.2f ms, present-wait avg %.2f worst %.2f ms, "
                     "arrival->present avg %.2f worst %.2f ms, pacing hold avg %.2f ms, "
                     "S on-screen avg %.2f maxdev %.2f ms, R on-screen avg %.2f maxdev %.2f ms, "
                     "mode %d acquire avg %.2f worst %.2f ms, pw-display avg %.2f ms "
                     "timeouts %llu, swapchain skips %llu creates %llu, present suboptimal %llu "
                     "out-of-date %llu, acquire suboptimal %llu, "
                     "fg %s mult %.1f gen %llu skip-manual %llu skip-adaptive %llu (%.1f%% of pairs) "
                     "motion avg %.3f max %.3f timeouts %llu, strategy %s refresh %.2f ms "
                     "dt-err avg %.2f max %.2f ms n %llu margin %.2f ms never-displayed %llu",
                     (unsigned long long)t.frames,
                     t.interval_n ? 1000000.0 / avg_ms(t.interval_sum, t.interval_n) / 1000.0 : 0.0,
                     avg_ms(t.convert_sum, t.convert_n), t.convert_max / 1000.0,
                     avg_ms(t.interp_sum, t.interp_n), t.interp_max / 1000.0,
                     avg_ms(t.present_wait_sum, t.frames), t.present_wait_max / 1000.0,
                     avg_ms(t.arrival_present_sum, t.frames), t.arrival_present_max / 1000.0,
                     avg_ms(t.pacing_sleep_sum, t.frames),
                     avg_ms(t.s_dur_sum, t.s_dur_n), t.s_dur_max_dev / 1000.0,
                     avg_ms(t.r_dur_sum, t.r_dur_n), t.r_dur_max_dev / 1000.0,
                     (int)bridge->swapchain_present_mode,
                     avg_ms(t.acquire_sum, t.acquire_n), t.acquire_max / 1000.0,
                     avg_ms(t.pw_display_sum, t.pw_display_n),
                     (unsigned long long)t.pw_timeouts,
                     (unsigned long long)bridge->swapchain_skips,
                     (unsigned long long)bridge->swapchain_creates,
                     (unsigned long long)bridge->present_suboptimal,
                     (unsigned long long)bridge->present_out_of_date,
                     (unsigned long long)bridge->acquire_suboptimal,
                     bridge_manual_mode(bridge) ? "manual" : "adaptive",
                     bridge_multiplier_tenths(bridge) / 10.0,
                     (unsigned long long)t.gen_n,
                     (unsigned long long)t.manual_skip_n,
                     (unsigned long long)t.adaptive_skip_n,
                     t.pair_n ? 100.0 * (double)t.adaptive_skip_n /
                                    (double)t.pair_n
                              : 0.0,
                     t.motion_n ? (double)t.motion_sum_micro /
                                      (double)t.motion_n / 1000000.0
                                : 0.0,
                     (double)t.motion_max,
                     (unsigned long long)t.motion_timeouts,
                     present_strategy_string(bridge->present_strategy),
                     bridge->refresh_duration_us / 1000.0,
                     t.dt_n ? (double)t.dt_err_sum_us / (double)t.dt_n / 1000.0
                            : 0.0,
                     t.dt_err_max_abs_us / 1000.0,
                     (unsigned long long)t.dt_n,
                     avg_ms(t.dt_margin_sum_us, t.dt_margin_n),
                     (unsigned long long)t.dt_never_displayed);
            bridge->timing = ZerofgBridge::TimingWindow{};
        }
    }

    // Shift the pair: previous <- current, current <- new slot.
    bridge->previous = bridge->current;
    bridge->current = slot;
    bridge->have_previous = (bridge->previous != nullptr);
    bridge->last_sequence = sequence;
    return ZerofgBridgeStatus::kOk;

fail:
    // Fail open: mark the bridge dead. The decoder must destroy it and
    // go back to the stock MediaCodec -> Surface path for the rest of
    // the session. Log the reason; do not retry in the same session.
    bridge->failed_open = true;
    bridge->stats.failures++;
    ZFG_LOGE("zerofg_bridge_on_frame: failing open (%s)",
             zerofg_bridge_status_string(st));
    return st;
}

ZerofgBridgeStatus zerofg_bridge_on_surface_changed(ZerofgBridge *bridge,
                                                    ANativeWindow *window) {
    if (!bridge) return ZerofgBridgeStatus::kNotInitialised;
    if (!window) return ZerofgBridgeStatus::kUnsupported;
    std::lock_guard<std::mutex> lock(bridge->mutex);

    if (window == bridge->window && bridge->surface != VK_NULL_HANDLE) {
        // Same window again. This is the NORMAL startup path, not an
        // error: SurfaceHolder.surfaceChanged fires repeatedly (first
        // layout, aspect adjust, ...) with the same Surface, and the
        // decoder forwards every call here. The old code destroyed
        // the VkSurfaceKHR while its swapchain was still alive and
        // then passed that swapchain as oldSwapchain for a brand-new
        // surface — invalid (oldSwapchain must come from the SAME
        // surface), so vkCreateSwapchainKHR failed, frame-gen failed
        // open before streaming even started, and the leaked old
        // swapchain kept the window so even the stock picture never
        // showed (Ashton's 2026-12-20 log). Keep the surface; just
        // recreate the swapchain on it (picks up any size change).
        // No vkQueueWaitIdle here: create_swapchain's skip-unchanged
        // fast path returns immediately when nothing changed (the
        // overwhelmingly common case — this fired ~2x/frame in
        // landscape), and it drains the queue itself only when a
        // real recreate is needed.
        VkSwapchainKHR old = bridge->swapchain;
        bridge->swapchain = VK_NULL_HANDLE;
        ZerofgBridgeStatus st = create_swapchain(bridge, old);
        if (st != ZerofgBridgeStatus::kOk) {
            // Fail open for the session: without this, on_frame
            // would keep presenting into a dead swapchain/surface.
            bridge->failed_open = true;
            bridge->stats.failures++;
            ZFG_LOGE("on_surface_changed: swapchain recreate failed (%s); failing open",
                     zerofg_bridge_status_string(st));
        }
        return st;
    }

    // Genuinely new window: destroy swapchain BEFORE its surface
    // (Vulkan requires this order), then create the new surface and
    // a fresh swapchain with no oldSwapchain (it belonged to the old
    // surface and cannot be reused).
    ZFG_LOGI("on_surface_changed: new window (%dx%d), recreating surface + swapchain",
             ANativeWindow_getWidth(window), ANativeWindow_getHeight(window));
    // New window = new display conditions: clear the FIFO latency
    // valve so the fresh swapchain starts from the preferred
    // strategy again, and reset pacing/adaptive/display-timing
    // state learned on the old display. (Not done on the
    // same-window path above: that fires ~2x/frame and would
    // defeat the valve and recreate-storm the swapchain.)
    if (bridge->prefer_mailbox) {
        ZFG_LOGI("on_surface_changed: clearing MAILBOX fallback, retrying FIFO");
    }
    bridge->prefer_mailbox = false;
    bridge->fifo_slow_acquires = 0;
    bridge->mailbox_presents = 0;
    bridge->last_output_deadline_us = 0;
    bridge->manual_credit_tenths = 0;
    bridge->adaptive_skipping = false;
    bridge->motion_ema_valid = false;
    for (int i = 0; i < 3; i++) bridge->motion_pending[i] = false;
    bridge->display_timing_disabled = false;
    bridge->display_timing_fail_logged = false;
    bridge->refresh_duration_us = 0;
    bridge->dt_present_margin_us = 0;
    for (auto &d : bridge->desired_ring) d = ZerofgBridge::DesiredPresent{};
    if (bridge->device != VK_NULL_HANDLE && bridge->queue != VK_NULL_HANDLE)
        vkQueueWaitIdle(bridge->queue);
    bridge->window = window;
    if (bridge->swapchain != VK_NULL_HANDLE) {
        vkDestroySwapchainKHR(bridge->device, bridge->swapchain, nullptr);
        bridge->swapchain = VK_NULL_HANDLE;
    }
    if (bridge->surface != VK_NULL_HANDLE) {
        vkDestroySurfaceKHR(bridge->instance, bridge->surface, nullptr);
        bridge->surface = VK_NULL_HANDLE;
    }
    VkAndroidSurfaceCreateInfoKHR surface_info = {};
    surface_info.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
    surface_info.window = window;
    VkResult r = bridge->vkCreateAndroidSurfaceKHR_(bridge->instance, &surface_info, nullptr,
                                                    &bridge->surface);
    if (r != VK_SUCCESS) {
        ZFG_LOGE("on_surface_changed: vkCreateAndroidSurfaceKHR failed: %s", vk_result_string(r));
        // Surface/swapchain are null now; latch failed_open so
        // on_frame early-rejects (releasing its buffer) instead of
        // querying a null surface in create_swapchain.
        bridge->failed_open = true;
        bridge->stats.failures++;
        return ZerofgBridgeStatus::kVulkanError;
    }
    ZerofgBridgeStatus st = create_swapchain(bridge, VK_NULL_HANDLE);
    if (st != ZerofgBridgeStatus::kOk) {
        bridge->failed_open = true;
        bridge->stats.failures++;
        ZFG_LOGE("on_surface_changed: swapchain create failed (%s); failing open",
                 zerofg_bridge_status_string(st));
    }
    return st;
}

ZerofgBridgeStats zerofg_bridge_stats(const ZerofgBridge *bridge) {
    ZerofgBridgeStats out = {};
    out.arrival_to_present_ms = -1.0;
    out.present_fps = -1.0;
    out.adaptive_skip_percent = -1.0;
    out.motion_value = -1.0;
    if (!bridge) return out;
    std::lock_guard<std::mutex> lock(bridge->mutex);
    out = bridge->stats;
    out.arrival_to_present_ms = bridge->arrival_present_ema_ms;
    out.present_fps = bridge->present_interval_ema_us > 0.0
        ? 1000000.0 / bridge->present_interval_ema_us
        : -1.0;
    // Cumulative adaptive skip share; Manual never motion-skips, so
    // the value is not applicable there (not a misleading 0%).
    uint64_t pair_decisions =
        bridge->cum_generate_decisions + bridge->cum_adaptive_skips;
    out.adaptive_skip_percent =
        (!bridge_manual_mode(bridge) && pair_decisions > 0)
            ? 100.0 * (double)bridge->cum_adaptive_skips /
                  (double)pair_decisions
            : -1.0;
    out.motion_value = (bridge->motion_ok && bridge->motion_ema_valid)
        ? (double)bridge->motion_ema
        : -1.0;
    return out;
}
