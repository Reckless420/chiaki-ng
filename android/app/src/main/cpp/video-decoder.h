// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

#ifndef CHIAKI_JNI_VIDEO_DECODER_H
#define CHIAKI_JNI_VIDEO_DECODER_H

#include <jni.h>

#include <chiaki/thread.h>
#include <chiaki/log.h>

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

typedef struct AMediaCodec AMediaCodec;
typedef struct ANativeWindow ANativeWindow;
#ifdef CHIAKI_ZEROFG_ENABLED
// The ZeroFG bridge (integration-skeleton/zerofg_bridge.h). Opaque here.
struct ZerofgBridge;
typedef struct AImageReader AImageReader;
#endif

typedef struct android_chiaki_video_decoder_t
{
	ChiakiLog *log;
	ChiakiMutex codec_mutex;
	AMediaCodec *codec;
	ANativeWindow *window;
	uint64_t timestamp_cur;
	ChiakiThread output_thread;
	bool shutdown_output; // output thread should exit; set by kill_decoder, cleared only when a new decoder starts
	// Set under codec_mutex by kill_decoder / surface-removed / fini
	// before the output thread is joined; fail_open re-checks it under
	// the mutex and aborts its restart if set, so a shutdown can never
	// race a fail-open restart into resurrecting a dead decoder.
	// Cleared only in set_surface when a fresh decoder is started.
	bool shutting_down;
	// A fresh codec has no reference frames: the next video_sample
	// that reaches a live codec returns false once, which makes the
	// session report a corrupt frame and request a new keyframe/IDR
	// (see ChiakiVideoSampleCallback in chiaki/session.h). Set on
	// fail-open restart and on surface-recreate restart.
	bool need_idr;
	bool decoder_started_once; // distinguishes first start from a recreate restart
	int32_t target_width;
	int32_t target_height;
	ChiakiCodec target_codec;
#ifdef CHIAKI_ZEROFG_ENABLED
	// Frame generation (ZeroFG bridge). The bridge pointer is only
	// valid when the bridge is compiled in; the plain fields below
	// exist always (a few dozen bytes) so init() stays simple.
	struct ZerofgBridge *bridge; // owned; NULL when off or after fail-open
	// Captures decoded frames: MediaCodec renders into this reader's
	// surface and the output thread pulls AImages out of it. Owned;
	// NULL when off or after fail-open. (AMediaCodec_getOutputImage
	// does not exist in the NDK — it is Java-only — so the reader is
	// the supported way to get frames as AImages.)
	AImageReader *image_reader;
#endif
	bool frame_gen_enabled; // Settings toggle, applied before the codec is created
	int frame_gen_mode; // Bridge mode: 0 = Adaptive, 1 = Manual (Settings, snapshot at connect)
	int frame_gen_multiplier_tenths; // Manual cap in tenths, 15 (1.5x) .. 20 (2.0x)
	bool frame_gen_failed; // set by set_surface when a surface change fails; the output thread restarts in stock mode
	int32_t output_width; // real decoded size (may differ from target_width)
	int32_t output_height;
	int32_t output_format; // AHARDWAREBUFFER_FORMAT_* of the decoded frames
	bool output_format_known; // set once the first frame's AHardwareBuffer is described
	uint64_t frame_sequence; // strictly increasing, handed to the bridge
	int consecutive_image_failures; // AImageReader acquire failures in a row; 5 = fail open
	uint64_t dropped_stale_frames; // decoded frames skipped to catch up to live (frame-gen path)
	// Video options (Settings, snapshot before setSurface; see
	// android_chiaki_video_decoder_set_video_options). Defaults:
	// low-latency ON, picture-order OFF, display Fit, overscan 100.
	bool low_latency_enabled; // MediaCodec low-latency hints (feature 2)
	bool picture_order_enabled; // Qualcomm picture-order key; only with low-latency
	int display_mode; // 0=Fit 1=Zoom 2=Stretch 3=Compact (bridge present blit)
	int overscan_percent; // 80..130, applied after the display mode
	// Stats counters (feature 7). Atomics: written by the session
	// video_sample callback and the decoder output thread, read by
	// the JNI stats call on any thread. All cumulative for the
	// decoder's lifetime (they survive fail-open / surface recreate).
	_Atomic uint64_t stat_frames_received; // video_sample calls
	_Atomic uint64_t stat_frames_decoded; // non-empty codec output buffers
	_Atomic uint64_t stat_frames_lost; // session frames_lost + drop-to-live stale drops
	_Atomic uint64_t stat_frames_recovered; // session frame_recovered events
	_Atomic uint64_t stat_bytes_received; // video_sample bytes
	_Atomic uint64_t stat_stock_presented; // stock-path frames rendered to surface
	// Bridge presented/generated totals captured when a bridge is
	// destroyed (fail-open), so the cumulative stats never go
	// backwards when the bridge goes away.
	_Atomic uint64_t stat_bridge_presented_base; // real + generated
	_Atomic uint64_t stat_bridge_generated_base;
	_Atomic int32_t stat_width; // real decoded size (target until known)
	_Atomic int32_t stat_height;
	_Atomic int stat_decoder_tier; // 2=full hints 1=core 0=standard/off -1=not started
	_Atomic int stat_frame_gen_active; // bridge exists and presenting path is frame-gen
} AndroidChiakiVideoDecoder;

ChiakiErrorCode android_chiaki_video_decoder_init(AndroidChiakiVideoDecoder *decoder, ChiakiLog *log, int32_t target_width, int32_t target_height, ChiakiCodec codec);
void android_chiaki_video_decoder_fini(AndroidChiakiVideoDecoder *decoder);
void android_chiaki_video_decoder_set_surface(AndroidChiakiVideoDecoder *decoder, JNIEnv *env, jobject surface);
// Frame generation settings. Only take effect before the codec is created
// (StreamSession calls it before setSurface); mid-stream changes are
// logged and take effect on the next connect. Refused below API 26.
// mode: 0 = Adaptive, 1 = Manual (anything else becomes Adaptive).
// multiplier_tenths: Manual cap in tenths, clamped to 15..20.
void android_chiaki_video_decoder_set_frame_generation(AndroidChiakiVideoDecoder *decoder, bool enabled, int mode, int multiplier_tenths);
bool android_chiaki_video_decoder_video_sample(uint8_t *buf, size_t buf_size, int32_t frames_lost, bool frame_recovered, void *user);
// Video options. StreamSession calls this before setSurface at
// connect; values are stored on the decoder, low-latency /
// picture-order are read at every codec creation (first start,
// fail-open restart, surface recreate — all share one path), and
// display_mode / overscan_percent are passed into the bridge config
// at bridge creation AND pushed into a live bridge, so the display
// toggle applies mid-stream on the next present. Decoder hint flags
// re-sent mid-stream only take effect at the next codec creation.
// display_mode: 0=Fit 1=Zoom 2=Stretch 3=Compact (anything else = Fit).
// overscan_percent: clamped to 80..130.
void android_chiaki_video_decoder_set_video_options(AndroidChiakiVideoDecoder *decoder, bool low_latency, bool picture_order, int display_mode, int overscan_percent);
// Stats snapshot for the JNI DoubleArray(16) contract:
//   [0] width  [1] height  [2] codec (0=H264, 1=H265, -1=unknown)
//   [3] framesReceived cum  [4] framesDecoded cum  [5] framesLost cum
//   [6] framesRecovered cum  [7] bytesReceived cum
//   [8] arrivalToPresentMs recent avg or -1  [9] presentFps recent or -1
//   [10] adaptiveSkipPercent or -1  [11] motionValue or -1
//   [12] decoderTier (2/1/0, -1=not started)  [13] frameGenActive 0/1
//   [14] generatedFrames cum  [15] presentedFrames cum
// Bridge-only values ([8]-[11], generated part of [14]/[15]) read -1 /
// last captured totals when frame generation is off or has failed
// open. Safe to call any time on a live decoder; never blocks longer
// than one frame (trylock on the codec mutex, atomics otherwise).
void android_chiaki_video_decoder_get_stats(AndroidChiakiVideoDecoder *decoder, double out[16]);

#endif