// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

#include "video-decoder.h"

#include <jni.h>

#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <media/NdkImage.h>
#include <media/NdkImageReader.h> // AImageReader_* live here, not in NdkImage.h
#include <android/hardware_buffer.h>
#include <android/api-level.h>
#include <android/native_window_jni.h>

#ifdef CHIAKI_ZEROFG_ENABLED
// ZeroFG bridge (integration-skeleton/zerofg_bridge.h). Dual-language
// C/C++ header, so it can be included from this C file.
#include "zerofg_bridge.h"
#endif

#include <string.h>
#include <unistd.h> // usleep, for polling AImageReader for the next image
#ifdef CHIAKI_ZEROFG_ENABLED
#include <pthread.h> // pthread_detach/pthread_self in fail_open
#endif

#define INPUT_BUFFER_TIMEOUT_MS 10

static void *android_chiaki_video_decoder_output_thread_func(void *user);

ChiakiErrorCode android_chiaki_video_decoder_init(AndroidChiakiVideoDecoder *decoder, ChiakiLog *log, int32_t target_width, int32_t target_height, ChiakiCodec codec)
{
	// Zero everything first so no field (window, output_thread, ...)
	// can carry a stale value into fini/set_surface/fail_open.
	memset(decoder, 0, sizeof(*decoder));
	decoder->log = log;
	decoder->codec = NULL;
	decoder->window = NULL;
	decoder->timestamp_cur = 0;
	decoder->target_width = target_width;
	decoder->target_height = target_height;
	decoder->target_codec = codec;
	decoder->shutdown_output = false;
	decoder->shutting_down = false;
	decoder->need_idr = false;
	decoder->decoder_started_once = false;
	decoder->frame_gen_enabled = false;
	decoder->frame_gen_mode = 0; // Adaptive
	decoder->frame_gen_multiplier_tenths = 20; // 2.0x (memset left 0, out of range)
	decoder->frame_gen_failed = false;
#ifdef CHIAKI_ZEROFG_ENABLED
	decoder->bridge = NULL;
	decoder->image_reader = NULL;
#endif
	decoder->output_width = target_width;
	decoder->output_height = target_height;
	decoder->output_format = 0;
	decoder->output_format_known = false;
	decoder->frame_sequence = 0;
	decoder->consecutive_image_failures = 0;
	decoder->dropped_stale_frames = 0;
	return chiaki_mutex_init(&decoder->codec_mutex, false);
}

#ifdef CHIAKI_ZEROFG_ENABLED
// Bridge log sink: forwards every bridge line into the Chiaki session
// log (in addition to logcat) so failure reasons are visible in the
// log file Ashton shares. level: 0 = info, 1 = error.
static void bridge_log_sink(void *user, int level, const char *msg)
{
	ChiakiLog *log = (ChiakiLog *)user;
	if(!log)
		return;
	if(level)
		CHIAKI_LOGE(log, "ZeroFG: %s", msg);
	else
		CHIAKI_LOGI(log, "ZeroFG: %s", msg);
}
#endif

// Destroy the bridge if one exists. Safe to call with no bridge.
// (No-op when the bridge is not compiled in.)
static void destroy_bridge(AndroidChiakiVideoDecoder *decoder)
{
#ifdef CHIAKI_ZEROFG_ENABLED
	if(decoder->bridge)
	{
		zerofg_bridge_destroy(decoder->bridge);
		decoder->bridge = NULL;
	}
#else
	(void)decoder;
#endif
}

#ifdef CHIAKI_ZEROFG_ENABLED
// Destroy the frame-capture AImageReader if one exists. Safe to call
// with none. The reader owns its ANativeWindow; deleting the reader
// releases it, so never ANativeWindow_release the reader window.
static void destroy_image_reader(AndroidChiakiVideoDecoder *decoder)
{
	if(decoder->image_reader)
	{
		AImageReader_delete(decoder->image_reader);
		decoder->image_reader = NULL;
	}
}

// Record the codec's current output size after an
// AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED event (the stream can
// differ from the requested target size). Caller is the output
// thread; codec must be non-NULL.
static void record_output_format(AndroidChiakiVideoDecoder *decoder)
{
	AMediaFormat *format = AMediaCodec_getOutputFormat(decoder->codec);
	if(format)
	{
		int32_t w = 0, h = 0;
		if(AMediaFormat_getInt32(format, AMEDIAFORMAT_KEY_WIDTH, &w) &&
		   AMediaFormat_getInt32(format, AMEDIAFORMAT_KEY_HEIGHT, &h) && w > 0 && h > 0)
		{
			decoder->output_width = w;
			decoder->output_height = h;
		}
		AMediaFormat_delete(format);
	}
}
#endif

// Start the decoder. Caller MUST hold codec_mutex. `output_window` is
// the ANativeWindow MediaCodec renders into — the display window in
// stock mode, or the AImageReader window when frame generation is on
// (frames are captured instead of rendered to screen). Creates
// the codec, configures it, starts it, spawns the output thread.
// Returns CHIAKI_ERR_SUCCESS; on error the codec is deleted and
// decoder->codec is NULL. (Factored out of set_surface so both the
// first start and the fail-open restart use the same code.)
static ChiakiErrorCode start_decoder_locked(AndroidChiakiVideoDecoder *decoder, ANativeWindow *output_window)
{
	const char *mime = chiaki_codec_is_h265(decoder->target_codec) ? "video/hevc" : "video/avc";
	CHIAKI_LOGI(decoder->log, "Initializing decoder with mime %s", mime);

	decoder->codec = AMediaCodec_createDecoderByType(mime);
	if(!decoder->codec)
	{
		CHIAKI_LOGE(decoder->log, "Failed to create AMediaCodec for mime type %s", mime);
		return CHIAKI_ERR_UNKNOWN;
	}

	AMediaFormat *format = AMediaFormat_new();
	AMediaFormat_setString(format, AMEDIAFORMAT_KEY_MIME, mime);
	AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_WIDTH, decoder->target_width);
	AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_HEIGHT, decoder->target_height);

	media_status_t r = AMediaCodec_configure(decoder->codec, format, output_window, NULL, 0);
	if(r != AMEDIA_OK)
	{
		CHIAKI_LOGE(decoder->log, "AMediaCodec_configure() failed: %d", (int)r);
		AMediaFormat_delete(format);
		AMediaCodec_delete(decoder->codec);
		decoder->codec = NULL;
		return CHIAKI_ERR_UNKNOWN;
	}

	r = AMediaCodec_start(decoder->codec);
	AMediaFormat_delete(format);
	if(r != AMEDIA_OK)
	{
		CHIAKI_LOGE(decoder->log, "AMediaCodec_start() failed: %d", (int)r);
		AMediaCodec_delete(decoder->codec);
		decoder->codec = NULL;
		return CHIAKI_ERR_UNKNOWN;
	}

	ChiakiErrorCode err = chiaki_thread_create(&decoder->output_thread, android_chiaki_video_decoder_output_thread_func, decoder);
	if(err != CHIAKI_ERR_SUCCESS)
	{
		CHIAKI_LOGE(decoder->log, "Failed to create output thread for AMediaCodec");
		AMediaCodec_delete(decoder->codec);
		decoder->codec = NULL;
		return err;
	}

	decoder->decoder_started_once = true;
	return CHIAKI_ERR_SUCCESS;
}

#ifdef CHIAKI_ZEROFG_ENABLED
// Restart the decoder in stock mode. Called ONLY from the decoder
// output thread, after a bridge failure (or after frame_gen_failed was
// set by set_surface). It stops the frame-gen codec WITHOUT joining
// the output thread (it cannot join itself), destroys the bridge and
// the image reader, and re-creates the codec on the stored window — which spawns a NEW output
// thread. The caller must then exit (return NULL). Caller must NOT
// hold codec_mutex. The user sees a brief flicker, not a black screen.
//
// Locking: every call site is on the output thread WITHOUT
// codec_mutex held (the loop-top flag check unlocks first; the
// bridge/image failure paths hold no lock). This function takes the
// mutex for the whole teardown+restart, which serializes it against
// kill_decoder: either fail_open wins (kill then operates on the NEW
// codec/thread and joins that thread) or kill wins, sets
// shutting_down first, and the re-check below aborts the restart so
// the dying decoder is never resurrected. On abort the caller still
// exits, and kill_decoder joins it — so do NOT detach in that path.
static void android_chiaki_video_decoder_fail_open(AndroidChiakiVideoDecoder *decoder)
{
	chiaki_mutex_lock(&decoder->codec_mutex);
	if(decoder->shutting_down)
	{
		CHIAKI_LOGI(decoder->log, "Frame generation failed during shutdown; not restarting decoder");
		decoder->frame_gen_failed = false;
		chiaki_mutex_unlock(&decoder->codec_mutex);
		return;
	}
	CHIAKI_LOGI(decoder->log, "Frame generation failed; falling back to stock decoder");
	decoder->frame_gen_enabled = false;
	decoder->frame_gen_failed = false;
	destroy_bridge(decoder);
	destroy_image_reader(decoder);
	if(decoder->codec)
	{
		AMediaCodec_stop(decoder->codec);
		AMediaCodec_delete(decoder->codec);
		decoder->codec = NULL;
	}
	// This thread is about to be replaced: start_decoder_locked
	// overwrites decoder->output_thread with the new thread's
	// handle, after which nobody could join this one. Detach so
	// its resources are reclaimed when it exits. (Only here, past
	// the shutting_down check: on the abort path kill_decoder
	// still needs to join this thread.)
	pthread_detach(pthread_self());
	decoder->shutdown_output = false;
	// The restarted codec has no reference frames; make the next
	// video_sample return false once so the session requests an IDR.
	decoder->need_idr = true;
	decoder->output_format_known = false;
	decoder->consecutive_image_failures = 0;
	if(decoder->window)
	{
		ChiakiErrorCode err = start_decoder_locked(decoder, decoder->window);
		if(err != CHIAKI_ERR_SUCCESS)
			CHIAKI_LOGE(decoder->log, "Fail-open decoder restart failed");
		else
		{
			// Belt and braces: make sure the restarted codec is
			// really rendering to the display window, even if the
			// configure-time surface association was somehow stale.
			// A black screen after fail-open was seen on 2026-12-10
			// with no error logged, so this also proves in the log
			// that the restart reached the display. Harmless if
			// the surface was already set.
			media_status_t sr = AMediaCodec_setOutputSurface(decoder->codec, decoder->window);
			if(sr != AMEDIA_OK)
				CHIAKI_LOGE(decoder->log, "Fail-open setOutputSurface failed: %d", (int)sr);
			else
				CHIAKI_LOGI(decoder->log, "Fail-open decoder restarted on display surface");
		}
	}
	chiaki_mutex_unlock(&decoder->codec_mutex);
}
#endif

void android_chiaki_video_decoder_set_frame_generation(AndroidChiakiVideoDecoder *decoder, bool enabled, int mode, int multiplier_tenths)
{
	// Clamp here as well as in Kotlin: the bridge only ever sees
	// mode 0/1 and a multiplier in 15..20, whatever the caller sent.
	if(mode != 1)
		mode = 0;
	if(multiplier_tenths < 15)
		multiplier_tenths = 15;
	else if(multiplier_tenths > 20)
		multiplier_tenths = 20;
	chiaki_mutex_lock(&decoder->codec_mutex);
	if(decoder->codec)
	{
		// Decoder already running: the settings take effect on the
		// next connect. (StreamSession calls this before setSurface,
		// so in practice the codec is NULL here.)
		CHIAKI_LOGI(decoder->log, "Frame generation settings changed mid-stream; takes effect on next connect");
	}
	else
	{
#ifdef CHIAKI_ZEROFG_ENABLED
		if(enabled && android_get_device_api_level() < 26)
		{
			// AImageReader / AImage / AHardwareBuffer need API 26+.
			// The Settings UI hides the toggle below 26; this is
			// the native backstop.
			CHIAKI_LOGI(decoder->log, "Frame generation needs Android 8.0 (API 26)+; ignoring");
			enabled = false;
		}
#endif
		decoder->frame_gen_enabled = enabled;
		decoder->frame_gen_mode = mode;
		decoder->frame_gen_multiplier_tenths = multiplier_tenths;
	}
	chiaki_mutex_unlock(&decoder->codec_mutex);
}

// Caller must NOT hold codec_mutex and must NOT be the output
// thread (callers: fini, set_surface surface-removed), so joining
// the output thread here is always possible. A non-NULL codec
// implies a live output thread: start_decoder_locked deletes the
// codec if thread creation fails, and fail_open detaches the old
// thread before overwriting the handle with the replacement's.
//
// Locking: flags are set under the mutex (serializing against a
// concurrent fail_open on the output thread, which re-checks
// shutting_down under the same mutex), the mutex is dropped for the
// join (the output thread needs it for its flag checks;
// video_sample drops samples while shutting_down is set), then
// re-taken to delete the codec so video_sample can never see a
// half-deleted codec.
static void kill_decoder(AndroidChiakiVideoDecoder *decoder)
{
	chiaki_mutex_lock(&decoder->codec_mutex);
	decoder->shutting_down = true;
	decoder->shutdown_output = true;
	decoder->frame_gen_failed = false;
	if(!decoder->codec)
	{
		chiaki_mutex_unlock(&decoder->codec_mutex);
		return;
	}
	ssize_t codec_buf_index = AMediaCodec_dequeueInputBuffer(decoder->codec, 1000);
	if(codec_buf_index >= 0)
	{
		CHIAKI_LOGI(decoder->log, "Video Decoder sending EOS buffer");
		AMediaCodec_queueInputBuffer(decoder->codec, (size_t)codec_buf_index, 0, 0, decoder->timestamp_cur++, AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
	}
	else
		CHIAKI_LOGE(decoder->log, "Failed to get input buffer for shutting down Video Decoder!");
	AMediaCodec_stop(decoder->codec);
	chiaki_mutex_unlock(&decoder->codec_mutex);
	// Always join before deleting the codec/reader, whether or not
	// the EOS buffer could be queued: the output thread's 100 ms
	// dequeue timeout guarantees it notices shutdown_output (or the
	// stop/EOS) promptly. Never reset the shutdown flags before
	// this join — they stay set until a fresh decoder is started
	// in set_surface, which also marks that start as a recreate.
	chiaki_thread_join(&decoder->output_thread, NULL);
	chiaki_mutex_lock(&decoder->codec_mutex);
	AMediaCodec_delete(decoder->codec);
	decoder->codec = NULL;
#ifdef CHIAKI_ZEROFG_ENABLED
	destroy_image_reader(decoder);
#endif
	chiaki_mutex_unlock(&decoder->codec_mutex);
}

void android_chiaki_video_decoder_fini(AndroidChiakiVideoDecoder *decoder)
{
	// Read codec / set shutting_down under the mutex: a fail_open
	// on the output thread must either finish its restart first
	// (kill then tears down the new codec) or see shutting_down
	// and abort. kill_decoder re-checks codec under the mutex.
	chiaki_mutex_lock(&decoder->codec_mutex);
	decoder->shutting_down = true;
	bool has_codec = decoder->codec != NULL;
	chiaki_mutex_unlock(&decoder->codec_mutex);
	if(has_codec)
		kill_decoder(decoder);
	// No output thread can be running now (joined by kill_decoder,
	// or never started), so bridge/reader/window teardown is safe.
	// Bridge first: it was created with the window.
	destroy_bridge(decoder);
#ifdef CHIAKI_ZEROFG_ENABLED
	destroy_image_reader(decoder);
#endif
	chiaki_mutex_lock(&decoder->codec_mutex);
	if(decoder->window)
	{
		ANativeWindow_release(decoder->window);
		decoder->window = NULL;
	}
	chiaki_mutex_unlock(&decoder->codec_mutex);
	chiaki_mutex_fini(&decoder->codec_mutex);
}

void android_chiaki_video_decoder_set_surface(AndroidChiakiVideoDecoder *decoder, JNIEnv *env, jobject surface)
{
	// NOTE (frame-gen patch): stock 1.10.1 locked codec_mutex here and
	// then called kill_decoder() — which locks the same NON-recursive
	// mutex again — and returned without unlocking on the !surface
	// path. That deadlocks the surface-removed path. The restructured
	// version below never calls kill_decoder() while holding the lock.
	if(!surface)
	{
		// Read codec / set shutting_down under the mutex, then
		// kill without holding it (kill_decoder locks it itself
		// and joins the output thread; a concurrent fail_open
		// either finished first or aborts on shutting_down).
		chiaki_mutex_lock(&decoder->codec_mutex);
		decoder->shutting_down = true;
		bool has_codec = decoder->codec != NULL;
		chiaki_mutex_unlock(&decoder->codec_mutex);
		if(has_codec)
		{
			kill_decoder(decoder);
			CHIAKI_LOGI(decoder->log, "Decoder shut down after surface was removed");
		}
		// Release bridge/window even if the codec never started
		// (e.g. bridge created, codec start failed): otherwise
		// they leak and a later set_surface overwrites them.
		// Bridge first: it was created with the window.
		destroy_bridge(decoder);
		chiaki_mutex_lock(&decoder->codec_mutex);
		if(decoder->window)
		{
			ANativeWindow_release(decoder->window);
			decoder->window = NULL;
		}
		chiaki_mutex_unlock(&decoder->codec_mutex);
		return;
	}

	chiaki_mutex_lock(&decoder->codec_mutex);

	if(decoder->codec)
	{
#if __ANDROID_API__ >= 23
		if(decoder->shutting_down)
		{
			// kill_decoder is tearing this codec down (it drops
			// the mutex while joining); swapping its surface now
			// would race the delete. The surface-added callback
			// that follows a removal normally arrives after the
			// kill finished and takes the create path below.
			CHIAKI_LOGI(decoder->log, "Video decoder shutting down, ignoring surface swap");
			chiaki_mutex_unlock(&decoder->codec_mutex);
			return;
		}
		CHIAKI_LOGI(decoder->log, "Video decoder already initialized, swapping surface");
		ANativeWindow *new_window = ANativeWindow_fromSurface(env, surface);
		if(!new_window)
		{
			// Keep the old window/codec rather than swapping in
			// NULL (which would black-screen or crash the codec).
			CHIAKI_LOGE(decoder->log, "ANativeWindow_fromSurface() failed, keeping old surface");
			chiaki_mutex_unlock(&decoder->codec_mutex);
			return;
		}
#ifdef CHIAKI_ZEROFG_ENABLED
		if(decoder->frame_gen_enabled && decoder->bridge)
		{
			// Frame-gen mode: the surface belongs to the Vulkan
			// swapchain, not to MediaCodec. Never call
			// AMediaCodec_setOutputSurface here.
			ZerofgBridgeStatus st = zerofg_bridge_on_surface_changed(decoder->bridge, new_window);
			if(decoder->window)
				ANativeWindow_release(decoder->window);
			decoder->window = new_window;
			if(st != kOk)
			{
				// The output thread restarts the decoder in stock
				// mode on its next frame (see output_thread_func);
				// killing the decoder here would deadlock (it joins
				// the output thread).
				decoder->frame_gen_failed = true;
				CHIAKI_LOGE(decoder->log, "Frame-gen surface change failed (%s); will fall back to stock path",
					zerofg_bridge_status_string(st));
			}
			chiaki_mutex_unlock(&decoder->codec_mutex);
			return;
		}
#endif
		media_status_t sr = AMediaCodec_setOutputSurface(decoder->codec, new_window);
		if(sr != AMEDIA_OK)
			CHIAKI_LOGE(decoder->log, "AMediaCodec_setOutputSurface() failed: %d", (int)sr);
		if(decoder->window)
			ANativeWindow_release(decoder->window);
		decoder->window = new_window;
#else
		CHIAKI_LOGE(decoder->log, "Video Decoder already initialized");
#endif
		chiaki_mutex_unlock(&decoder->codec_mutex);
		return;
	}

	ANativeWindow *new_window = ANativeWindow_fromSurface(env, surface);
	if(!new_window)
	{
		CHIAKI_LOGE(decoder->log, "ANativeWindow_fromSurface() failed, decoder not started");
		chiaki_mutex_unlock(&decoder->codec_mutex);
		return;
	}
	if(decoder->window)
		ANativeWindow_release(decoder->window);
	decoder->window = new_window;
	// Fresh start (first, or recreate after surface removal):
	// clear the shutdown flags kill_decoder left set. A recreate
	// gets a codec with no reference frames, so request an IDR
	// via the next video_sample returning false once.
	decoder->shutting_down = false;
	decoder->shutdown_output = false;
	if(decoder->decoder_started_once)
		decoder->need_idr = true;

#ifdef CHIAKI_ZEROFG_ENABLED
	if(decoder->frame_gen_enabled)
	{
		// A stale bridge (previous start failed part-way) must
		// not leak or be handed frames meant for the new one.
		destroy_bridge(decoder);
		// Create the bridge BEFORE starting the codec: the output
		// thread hands frames to it, so it must exist before the
		// first frame can arrive. On failure, fall through to the
		// stock path below (fail open at startup).
		ZerofgBridgeConfig bridge_config = { 0 };
		bridge_config.enabled = true;
		bridge_config.mode = decoder->frame_gen_mode;
		bridge_config.multiplier_tenths = (uint32_t)decoder->frame_gen_multiplier_tenths;
		bridge_config.phase = 0.5f;
		bridge_config.frame_context_count = 3;
		bridge_config.log_fn = bridge_log_sink;
		bridge_config.log_user = decoder->log;
		decoder->bridge = zerofg_bridge_create(decoder->window, (uint32_t)decoder->target_width,
			(uint32_t)decoder->target_height, &bridge_config);
		if(!decoder->bridge)
		{
			CHIAKI_LOGI(decoder->log, "Frame generation bridge failed to start; falling back to stock path");
			decoder->frame_gen_enabled = false;
		}
	}
#endif

	ANativeWindow *output_window = NULL;
#ifdef CHIAKI_ZEROFG_ENABLED
	if(decoder->frame_gen_enabled && decoder->bridge)
	{
		// Capture decoded frames with an AImageReader: MediaCodec
		// renders into the reader's surface and the output thread
		// pulls AImages out of it. This is the supported NDK way
		// to get frames as AImages — AMediaCodec_getOutputImage
		// does not exist in the NDK (Java only), which is what
		// broke builds #17–#24. On failure, fall through to the
		// stock path below (fail open at startup).
		// Ask for GPU-sampled usage: the bridge imports these
		// buffers into Vulkan as sampled images, which requires
		// AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE, and on some
		// devices it also makes gralloc hand out a standard YUV
		// format instead of a vendor-private one. (On the S25+ the
		// decoder still produced vendor format 0x7FA30C06 with a
		// plain reader; the bridge now samples that via external-
		// format YCbCr conversion either way.) If the usage variant
		// is rejected, fall back to the plain reader.
		destroy_image_reader(decoder); // stale reader from a failed start
		media_status_t rr = AImageReader_newWithUsage((int32_t)decoder->target_width,
			(int32_t)decoder->target_height, AIMAGE_FORMAT_YUV_420_888,
			AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE, 4,
			&decoder->image_reader);
		if(rr != AMEDIA_OK || !decoder->image_reader)
		{
			CHIAKI_LOGI(decoder->log, "AImageReader_newWithUsage(GPU_SAMPLED) failed (%d); retrying plain reader", (int)rr);
			decoder->image_reader = NULL;
			rr = AImageReader_new((int32_t)decoder->target_width,
				(int32_t)decoder->target_height, AIMAGE_FORMAT_YUV_420_888, 4,
				&decoder->image_reader);
		}
		else
			CHIAKI_LOGI(decoder->log, "AImageReader created with GPU_SAMPLED usage");
		if(rr != AMEDIA_OK || !decoder->image_reader)
		{
			CHIAKI_LOGI(decoder->log, "AImageReader creation failed (%d); falling back to stock path", (int)rr);
			zerofg_bridge_destroy(decoder->bridge);
			decoder->bridge = NULL;
			decoder->frame_gen_enabled = false;
			output_window = decoder->window;
		}
		else
		{
			ANativeWindow *reader_window = NULL;
			if(AImageReader_getWindow(decoder->image_reader, &reader_window) != AMEDIA_OK || !reader_window)
			{
				CHIAKI_LOGI(decoder->log, "AImageReader window failed; falling back to stock path");
				destroy_image_reader(decoder);
				zerofg_bridge_destroy(decoder->bridge);
				decoder->bridge = NULL;
				decoder->frame_gen_enabled = false;
				output_window = decoder->window;
			}
			else
				output_window = reader_window;
		}
	}
	else
		output_window = decoder->window;
#else
	output_window = decoder->window;
#endif
	ChiakiErrorCode err = start_decoder_locked(decoder, output_window);
	if(err != CHIAKI_ERR_SUCCESS)
	{
#ifdef CHIAKI_ZEROFG_ENABLED
		if(decoder->bridge)
		{
			// The frame-gen codec failed to start: the bridge and
			// reader are useless without it. Destroy both and
			// retry stock.
			zerofg_bridge_destroy(decoder->bridge);
			decoder->bridge = NULL;
			destroy_image_reader(decoder);
			decoder->frame_gen_enabled = false;
			err = start_decoder_locked(decoder, decoder->window);
		}
#endif
		if(err != CHIAKI_ERR_SUCCESS)
		{
			ANativeWindow_release(decoder->window);
			decoder->window = NULL;
		}
	}
	chiaki_mutex_unlock(&decoder->codec_mutex);
}

bool android_chiaki_video_decoder_video_sample(uint8_t *buf, size_t buf_size, int32_t frames_lost, bool frame_recovered, void *user)
{
	bool r = true;
	AndroidChiakiVideoDecoder *decoder = user;
	chiaki_mutex_lock(&decoder->codec_mutex);

	if(!decoder->codec)
	{
		// Keep need_idr pending: it must be consumed by a sample
		// that reaches a live codec, not lost here.
		CHIAKI_LOGE(decoder->log, "Received video data, but decoder is not initialized!");
		goto beach;
	}
	if(decoder->shutting_down)
	{
		// Codec is being torn down; drop the sample instead of
		// queueing into a stopped codec. Return true so the
		// session does not spam corrupt-frame reports (and keep
		// need_idr for the recreated codec).
		goto beach;
	}

	while(buf_size > 0)
	{
		ssize_t codec_buf_index = AMediaCodec_dequeueInputBuffer(decoder->codec, INPUT_BUFFER_TIMEOUT_MS * 1000);
		if(codec_buf_index < 0)
		{
			CHIAKI_LOGE(decoder->log, "Failed to get input buffer");
			r = false;
			goto beach;
		}

		size_t codec_buf_size;
		uint8_t *codec_buf = AMediaCodec_getInputBuffer(decoder->codec, (size_t)codec_buf_index, &codec_buf_size);
		size_t codec_sample_size = buf_size;
		if(codec_sample_size > codec_buf_size)
		{
			//CHIAKI_LOGD(decoder->log, "Sample is bigger than buffer, splitting");
			codec_sample_size = codec_buf_size;
		}
		memcpy(codec_buf, buf, codec_sample_size);
		media_status_t r = AMediaCodec_queueInputBuffer(decoder->codec, (size_t)codec_buf_index, 0, codec_sample_size, decoder->timestamp_cur++, 0); // timestamp just raised by 1 for maximum realtime
		if(r != AMEDIA_OK)
		{
			CHIAKI_LOGE(decoder->log, "AMediaCodec_queueInputBuffer() failed: %d", (int)r);
		}
		buf += codec_sample_size;
		buf_size -= codec_sample_size;

	}

	if(decoder->need_idr)
	{
		// Fresh codec (fail-open / surface recreate) has no
		// reference frames. The sample above was still queued
		// (it may be the SPS/PPS header, whose caller ignores
		// the return value), but report failure once: per
		// ChiakiVideoSampleCallback (chiaki/session.h) a false
		// return makes the session report a corrupt frame to
		// get a new keyframe/IDR.
		decoder->need_idr = false;
		CHIAKI_LOGI(decoder->log, "Decoder restarted; requesting IDR via corrupt-frame report");
		r = false;
	}

beach:
	chiaki_mutex_unlock(&decoder->codec_mutex);
	return r;
}

static void *android_chiaki_video_decoder_output_thread_func(void *user)
{
	AndroidChiakiVideoDecoder *decoder = user;

	while(1)
	{
#ifdef CHIAKI_ZEROFG_ENABLED
		// A failed surface change asked for a stock restart (see
		// set_surface). Check it here, on the only thread that may
		// restart the decoder without deadlocking.
		chiaki_mutex_lock(&decoder->codec_mutex);
		bool fail_open_requested = decoder->frame_gen_failed;
		bool shutting_down = decoder->shutting_down;
		chiaki_mutex_unlock(&decoder->codec_mutex);
		if(shutting_down)
			break;
		if(fail_open_requested)
		{
			// fail_open re-checks shutting_down under the mutex,
			// so a kill racing this check still wins.
			android_chiaki_video_decoder_fail_open(decoder);
			break;
		}
#endif

		AMediaCodecBufferInfo info;
		// 100 ms timeout (not infinite): the loop must re-check the
		// fail-open / shutdown flags even when no frames are flowing
		// (e.g. a surface-change failure before streaming starts used
		// to sit unhandled until the first frame arrived).
		ssize_t status = AMediaCodec_dequeueOutputBuffer(decoder->codec, &info, 100000);
		if(status >= 0)
		{
#ifdef CHIAKI_ZEROFG_ENABLED
			if(decoder->frame_gen_enabled && decoder->bridge)
			{
				bool eos = (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0;
				// Drop-to-live: if newer decoded frames are already
				// waiting in the codec, this one is stale — release
				// it unrendered and take the newest instead of
				// presenting the backlog frame by frame. Without
				// this, any slowdown (1080p + swapchain recreate
				// storm, 2026-12-20) builds a queue in the codec
				// that the output thread then plays out seconds
				// behind live, because each stale frame still costs
				// a bridge present + pacing hold. In steady state
				// the next frame is not ready yet (this thread paces
				// at the stream rate), so nothing is dropped.
				// Decoded reference frames live inside the codec, so
				// releasing an output buffer unrendered is safe.
				// Cap drops per iteration so a deep backlog is
				// caught up over a few presents instead of one
				// long drain; info-code events are capped too so
				// this loop always terminates.
				int dropped_this_round = 0;
				int info_events = 0;
				bool eos_pending = false;
				while(info.size != 0 && !eos && dropped_this_round < 4 && info_events < 4)
				{
					AMediaCodecBufferInfo next_info;
					ssize_t next = AMediaCodec_dequeueOutputBuffer(decoder->codec, &next_info, 0);
					if(next == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED)
					{
						// Not a frame: record the new size and
						// keep looking — dropping the current
						// frame for an info code would lose it.
						record_output_format(decoder);
						info_events++;
						continue;
					}
					if(next == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED)
					{
						info_events++; // deprecated; nothing to record
						continue;
					}
					if(next < 0)
						break; // TRY_AGAIN_LATER: current frame is the newest
					bool next_eos = (next_info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0;
					if(next_info.size == 0 || next_eos)
					{
						// Only drop the current frame for a real
						// newer frame. An empty/EOS buffer is not
						// one: release it (it holds nothing to
						// present), remember EOS so the thread
						// still exits after presenting current.
						AMediaCodec_releaseOutputBuffer(decoder->codec, (size_t)next, false);
						if(next_eos)
							eos_pending = true;
						break;
					}
					AMediaCodec_releaseOutputBuffer(decoder->codec, (size_t)status, false);
					decoder->dropped_stale_frames++;
					dropped_this_round++;
					if(decoder->dropped_stale_frames == 1 || decoder->dropped_stale_frames % 300 == 0)
						CHIAKI_LOGI(decoder->log, "Frame generation dropped stale decoded frame(s) to catch up to live (total %llu)",
							(unsigned long long)decoder->dropped_stale_frames);
					status = next;
					info = next_info;
					eos = (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0;
				}
				// Note: eos_pending must not suppress presenting
				// the current frame below; it only ends the
				// thread afterwards.
				if(info.size != 0 && !eos)
				{
					if(!decoder->image_reader)
					{
						CHIAKI_LOGE(decoder->log, "Frame generation has no AImageReader; falling back to stock path");
						android_chiaki_video_decoder_fail_open(decoder);
						break;
					}
					// Render this buffer into the AImageReader
					// surface, then pull the image back out of the
					// reader. The image may take a moment to
					// arrive, so poll briefly (up to ~50ms).
					// acquireLatestImage (not Next): if frames
					// queued up, stale ones are dropped instead of
					// presented late — lower latency, no queueing.
					AMediaCodec_releaseOutputBuffer(decoder->codec, (size_t)status, true);
					AImage *image = NULL;
					media_status_t img_status = AMEDIA_OK;
					int tries = 0;
					do
					{
						img_status = AImageReader_acquireLatestImage(decoder->image_reader, &image);
						if(img_status == AMEDIA_OK && image)
							break;
						if(tries++ >= 50)
							break;
						usleep(1000);
					} while(1);
					if(img_status != AMEDIA_OK || !image)
					{
						decoder->consecutive_image_failures++;
						CHIAKI_LOGE(decoder->log, "AImageReader_acquireLatestImage() failed: %d (failure %d in a row)", (int)img_status, decoder->consecutive_image_failures);
						if(decoder->consecutive_image_failures >= 5)
						{
							android_chiaki_video_decoder_fail_open(decoder);
							break;
						}
						continue;
					}
					decoder->consecutive_image_failures = 0;

					AHardwareBuffer *hb = NULL;
					if(AImage_getHardwareBuffer(image, &hb) != AMEDIA_OK || !hb)
					{
						CHIAKI_LOGE(decoder->log, "AImage_getHardwareBuffer() failed");
						AImage_delete(image);
						continue;
					}
					// Learn the real output size/format from the
					// first frame (the stream can differ from the
					// requested target size).
					if(!decoder->output_format_known)
					{
						AHardwareBuffer_Desc desc;
						AHardwareBuffer_describe(hb, &desc);
						decoder->output_width = (int32_t)desc.width;
						decoder->output_height = (int32_t)desc.height;
						decoder->output_format = (int32_t)desc.format;
						decoder->output_format_known = true;
						CHIAKI_LOGI(decoder->log, "Frame-gen output format: %dx%d, AHardwareBuffer format %d (0x%x), stride %u, usage 0x%llx",
							decoder->output_width, decoder->output_height, decoder->output_format,
							(unsigned)decoder->output_format, (unsigned)desc.stride,
							(unsigned long long)desc.usage);
					}
					// The bridge takes ownership of its own
					// reference; the image's reference dies with
					// the image.
					AHardwareBuffer_acquire(hb);
					AImage_delete(image);

					ZerofgBridgeStatus st = zerofg_bridge_on_frame(decoder->bridge, hb,
						decoder->frame_sequence++, info.presentationTimeUs,
						(uint32_t)decoder->output_width, (uint32_t)decoder->output_height,
						decoder->output_format);
					// The output buffer was already released (with
					// render=true) into the reader before the image
					// was acquired, so nothing to release here.
					if(st != kOk)
					{
						CHIAKI_LOGE(decoder->log, "Frame generation failed (%s); falling back to stock path",
							zerofg_bridge_status_string(st));
						android_chiaki_video_decoder_fail_open(decoder);
						break;
					}
					// Prove in the session log that frame generation
					// is actually presenting frames (first frame, then
					// every 300). If the screen is black but this
					// line is here, the picture path past the bridge
					// is the problem, not the bridge itself.
					if(decoder->frame_sequence == 1 || decoder->frame_sequence % 300 == 0)
						CHIAKI_LOGI(decoder->log, "Frame generation presenting frames (frame %llu)", (unsigned long long)decoder->frame_sequence);
				}
				else
				{
					AMediaCodec_releaseOutputBuffer(decoder->codec, (size_t)status, false);
				}
				if(eos || eos_pending)
				{
					CHIAKI_LOGI(decoder->log, "AMediaCodec reported EOS");
					break;
				}
			}
			else
#endif
			{
				AMediaCodec_releaseOutputBuffer(decoder->codec, (size_t)status, info.size != 0);
				if(info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM)
				{
					CHIAKI_LOGI(decoder->log, "AMediaCodec reported EOS");
					break;
				}
			}
		}
		else if(status == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED)
		{
			// Stock path ignores this; frame-gen uses it to learn
			// the real output size (the stream can differ from the
			// requested target size).
#ifdef CHIAKI_ZEROFG_ENABLED
			record_output_format(decoder);
#endif
		}
		else if(status == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED)
		{
			// Deprecated info code; no buffers to re-acquire in
			// the NDK API. Just loop.
		}
		else
		{
			chiaki_mutex_lock(&decoder->codec_mutex);
			bool shutdown = decoder->shutdown_output || decoder->shutting_down;
			chiaki_mutex_unlock(&decoder->codec_mutex);
			if(shutdown)
			{
				CHIAKI_LOGI(decoder->log, "Video Decoder Output Thread detected shutdown after reported error");
				break;
			}
		}
	}

	CHIAKI_LOGI(decoder->log, "Video Decoder Output Thread exiting");

	return NULL;
}