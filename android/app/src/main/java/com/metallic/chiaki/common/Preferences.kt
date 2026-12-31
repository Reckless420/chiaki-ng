// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

package com.metallic.chiaki.common

import android.content.Context
import android.content.SharedPreferences
import androidx.annotation.StringRes
import androidx.preference.PreferenceManager
import com.metallic.chiaki.R
import com.metallic.chiaki.lib.Codec
import com.metallic.chiaki.lib.ConnectVideoProfile
import com.metallic.chiaki.lib.VideoFPSPreset
import com.metallic.chiaki.lib.VideoResolutionPreset
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlin.math.max
import kotlin.math.min

class Preferences(context: Context)
{
	enum class Resolution(val value: String, @StringRes val title: Int, val preset: VideoResolutionPreset)
	{
		RES_360P("360p", R.string.preferences_resolution_title_360p, VideoResolutionPreset.RES_360P),
		RES_540P("540p", R.string.preferences_resolution_title_540p, VideoResolutionPreset.RES_540P),
		RES_720P("720p", R.string.preferences_resolution_title_720p, VideoResolutionPreset.RES_720P),
		RES_1080P("1080p", R.string.preferences_resolution_title_1080p, VideoResolutionPreset.RES_1080P),
	}

	enum class FPS(val value: String, @StringRes val title: Int, val preset: VideoFPSPreset)
	{
		FPS_30("30", R.string.preferences_fps_title_30, VideoFPSPreset.FPS_30),
		FPS_60("60", R.string.preferences_fps_title_60, VideoFPSPreset.FPS_60)
	}

	enum class Codec(val value: String, @StringRes val title: Int, val codec: com.metallic.chiaki.lib.Codec)
	{
		CODEC_H264("h264", R.string.preferences_codec_title_h264, com.metallic.chiaki.lib.Codec.CODEC_H264),
		CODEC_H265("h265", R.string.preferences_codec_title_h265, com.metallic.chiaki.lib.Codec.CODEC_H265)
	}

	// nativeValue is the mode int handed to the ZeroFG bridge
	// (0 = Adaptive, 1 = Manual); value is what's persisted.
	enum class FrameGenerationMode(val nativeValue: Int, val value: String, @StringRes val title: Int)
	{
		ADAPTIVE(0, "adaptive", R.string.preferences_frame_generation_mode_title_adaptive),
		MANUAL(1, "manual", R.string.preferences_frame_generation_mode_title_manual)
	}

	// nativeValue is the display-mode int handed to the native side
	// (0 = Fit, 1 = Zoom, 2 = Stretch, 3 = Compact); value is what's
	// persisted. Compact is Fit scaled to 85% (see
	// AspectRatioFrameLayout); the idea of a persisted display mode
	// plus a fine overscan percent follows Kagami-4X (AGPL).
	enum class DisplayMode(val nativeValue: Int, val value: String, @StringRes val title: Int)
	{
		FIT(0, "fit", R.string.preferences_display_mode_title_fit),
		ZOOM(1, "zoom", R.string.preferences_display_mode_title_zoom),
		STRETCH(2, "stretch", R.string.preferences_display_mode_title_stretch),
		COMPACT(3, "compact", R.string.preferences_display_mode_title_compact)
	}

	companion object
	{
		val resolutionDefault = Resolution.RES_720P
		val resolutionAll = Resolution.values()
		val fpsDefault = FPS.FPS_60
		val fpsAll = FPS.values()
		val codecDefault = Codec.CODEC_H265
		val codecAll = Codec.values()
		// Adaptive is the default because it targets the ghosting seen
		// on fast spins; Manual (a fixed fps cap) is opt-in.
		val frameGenerationModeDefault = FrameGenerationMode.ADAPTIVE
		val frameGenerationModeAll = FrameGenerationMode.values()
		// Manual multiplier in tenths: 15 = 1.5x .. 20 = 2.0x.
		const val frameGenerationMultiplierTenthsMin = 15
		const val frameGenerationMultiplierTenthsMax = 20
		const val frameGenerationMultiplierTenthsDefault = 20
		val displayModeDefault = DisplayMode.FIT
		val displayModeAll = DisplayMode.values()
		// Overscan / fine zoom in percent: 100 = normal size,
		// below shrinks with borders, above crops the edges.
		const val displayOverscanPercentMin = 80
		const val displayOverscanPercentMax = 130
		const val displayOverscanPercentDefault = 100
	}

	private val sharedPreferences = PreferenceManager.getDefaultSharedPreferences(context)
	private val sharedPreferenceChangeListener = SharedPreferences.OnSharedPreferenceChangeListener { _, key ->
		when(key)
		{
			resolutionKey -> _bitrateAutoFlow.value = bitrateAuto
		}
	}.also { sharedPreferences.registerOnSharedPreferenceChangeListener(it) }

	private val resources = context.resources

	val discoveryEnabledKey get() = resources.getString(R.string.preferences_discovery_enabled_key)
	var discoveryEnabled
		get() = sharedPreferences.getBoolean(discoveryEnabledKey, true)
		set(value) { sharedPreferences.edit().putBoolean(discoveryEnabledKey, value).apply() }

	val onScreenControlsEnabledKey get() = resources.getString(R.string.preferences_on_screen_controls_enabled_key)
	var onScreenControlsEnabled
		// Default OFF in this build: Ashton plays with a PS4 controller,
		// so a fresh install shows no touch buttons. The in-stream
		// "On-Screen Controls" switch still turns them back on and the
		// choice is remembered.
		get() = sharedPreferences.getBoolean(onScreenControlsEnabledKey, false)
		set(value) { sharedPreferences.edit().putBoolean(onScreenControlsEnabledKey, value).apply() }

	val touchpadOnlyEnabledKey get() = resources.getString(R.string.preferences_touchpad_only_enabled_key)
	var touchpadOnlyEnabled
		get() = sharedPreferences.getBoolean(touchpadOnlyEnabledKey, false)
		set(value) { sharedPreferences.edit().putBoolean(touchpadOnlyEnabledKey, value).apply() }

	val rumbleEnabledKey get() = resources.getString(R.string.preferences_rumble_enabled_key)
	var rumbleEnabled
		get() = sharedPreferences.getBoolean(rumbleEnabledKey, true)
		set(value) { sharedPreferences.edit().putBoolean(rumbleEnabledKey, value).apply() }

	val motionEnabledKey get() = resources.getString(R.string.preferences_motion_enabled_key)
	var motionEnabled
		get() = sharedPreferences.getBoolean(motionEnabledKey, true)
		set(value) { sharedPreferences.edit().putBoolean(motionEnabledKey, value).apply() }

	val buttonHapticEnabledKey get() = resources.getString(R.string.preferences_button_haptic_enabled_key)
	var buttonHapticEnabled
		get() = sharedPreferences.getBoolean(buttonHapticEnabledKey, true)
		set(value) { sharedPreferences.edit().putBoolean(buttonHapticEnabledKey, value).apply() }

	val logVerboseKey get() = resources.getString(R.string.preferences_log_verbose_key)
	var logVerbose
		get() = sharedPreferences.getBoolean(logVerboseKey, false)
		set(value) { sharedPreferences.edit().putBoolean(logVerboseKey, value).apply() }

	// Frame generation (ZeroFG bridge). Default off: the stock path is
	// the safe default, and frame-gen is experimental. Takes effect on
	// the next connect (StreamSession applies it before setSurface).
	val frameGenerationEnabledKey get() = resources.getString(R.string.preferences_frame_generation_enabled_key)
	var frameGenerationEnabled
		get() = sharedPreferences.getBoolean(frameGenerationEnabledKey, false)
		set(value) { sharedPreferences.edit().putBoolean(frameGenerationEnabledKey, value).apply() }

	val frameGenerationModeKey get() = resources.getString(R.string.preferences_frame_generation_mode_key)
	var frameGenerationMode
		get() = sharedPreferences.getString(frameGenerationModeKey, frameGenerationModeDefault.value)?.let { value ->
			FrameGenerationMode.values().firstOrNull { it.value == value }
		} ?: frameGenerationModeDefault
		set(value) { sharedPreferences.edit().putString(frameGenerationModeKey, value.value).apply() }

	val frameGenerationMultiplierTenthsKey get() = resources.getString(R.string.preferences_frame_generation_multiplier_key)
	var frameGenerationMultiplierTenths
		get() = sharedPreferences.getInt(frameGenerationMultiplierTenthsKey, frameGenerationMultiplierTenthsDefault)
			.coerceIn(frameGenerationMultiplierTenthsMin, frameGenerationMultiplierTenthsMax)
		set(value) { sharedPreferences.edit().putInt(frameGenerationMultiplierTenthsKey,
			value.coerceIn(frameGenerationMultiplierTenthsMin, frameGenerationMultiplierTenthsMax)).apply() }

	val swapCrossMoonKey get() = resources.getString(R.string.preferences_swap_cross_moon_key)
	var swapCrossMoon
		get() = sharedPreferences.getBoolean(swapCrossMoonKey, false)
		set(value) { sharedPreferences.edit().putBoolean(swapCrossMoonKey, value).apply() }

	val resolutionKey get() = resources.getString(R.string.preferences_resolution_key)
	var resolution
		get() = sharedPreferences.getString(resolutionKey, resolutionDefault.value)?.let { value ->
			Resolution.values().firstOrNull { it.value == value }
		} ?: resolutionDefault
		set(value) { sharedPreferences.edit().putString(resolutionKey, value.value).apply() }

	val fpsKey get() = resources.getString(R.string.preferences_fps_key)
	var fps
		get() = sharedPreferences.getString(fpsKey, fpsDefault.value)?.let { value ->
			FPS.values().firstOrNull { it.value == value }
		}  ?: fpsDefault
		set(value) { sharedPreferences.edit().putString(fpsKey, value.value).apply() }

	fun validateBitrate(bitrate: Int) = max(2000, min(50000, bitrate))
	val bitrateKey get() = resources.getString(R.string.preferences_bitrate_key)
	var bitrate
		get() = sharedPreferences.getInt(bitrateKey, 0).let { if(it == 0) null else validateBitrate(it) }
		set(value) { sharedPreferences.edit().putInt(bitrateKey, if(value != null) validateBitrate(value) else 0).apply() }
	val bitrateAuto get() = videoProfileDefaultBitrate.bitrate
	private val _bitrateAutoFlow by lazy { MutableStateFlow(bitrateAuto) }
	val bitrateAutoFlow: StateFlow<Int> get() = _bitrateAutoFlow.asStateFlow()

	val codecKey get() = resources.getString(R.string.preferences_codec_key)
	var codec
		get() = sharedPreferences.getString(codecKey, codecDefault.value)?.let { value ->
			Codec.values().firstOrNull { it.value == value }
		}  ?: codecDefault
		set(value) { sharedPreferences.edit().putString(codecKey, value.value).apply() }

	// Low-latency decoder (native video option). Default on: it only
	// asks the decoder not to queue frames, which is what a stream
	// wants. Snapshotted at connect; takes effect next connect.
	val lowLatencyDecoderEnabledKey get() = resources.getString(R.string.preferences_low_latency_decoder_enabled_key)
	var lowLatencyDecoderEnabled
		get() = sharedPreferences.getBoolean(lowLatencyDecoderEnabledKey, true)
		set(value) { sharedPreferences.edit().putBoolean(lowLatencyDecoderEnabledKey, value).apply() }

	// Decoder picture-order output (native video option). Default
	// off: only some decoders/streams need it. Snapshotted at
	// connect; takes effect next connect.
	val decoderPictureOrderEnabledKey get() = resources.getString(R.string.preferences_decoder_picture_order_enabled_key)
	var decoderPictureOrderEnabled
		get() = sharedPreferences.getBoolean(decoderPictureOrderEnabledKey, false)
		set(value) { sharedPreferences.edit().putBoolean(decoderPictureOrderEnabledKey, value).apply() }

	val displayModeKey get() = resources.getString(R.string.preferences_display_mode_key)
	var displayMode
		get() = sharedPreferences.getString(displayModeKey, displayModeDefault.value)?.let { value ->
			DisplayMode.values().firstOrNull { it.value == value }
		} ?: displayModeDefault
		set(value) { sharedPreferences.edit().putString(displayModeKey, value.value).apply() }

	val displayOverscanPercentKey get() = resources.getString(R.string.preferences_display_overscan_percent_key)
	var displayOverscanPercent
		get() = sharedPreferences.getInt(displayOverscanPercentKey, displayOverscanPercentDefault)
			.coerceIn(displayOverscanPercentMin, displayOverscanPercentMax)
		set(value) { sharedPreferences.edit().putInt(displayOverscanPercentKey,
			value.coerceIn(displayOverscanPercentMin, displayOverscanPercentMax)).apply() }

	// In-stream stats overlay (fps/bitrate/latency). Default off.
	val statsHudEnabledKey get() = resources.getString(R.string.preferences_stats_hud_enabled_key)
	var statsHudEnabled
		get() = sharedPreferences.getBoolean(statsHudEnabledKey, false)
		set(value) { sharedPreferences.edit().putBoolean(statsHudEnabledKey, value).apply() }

	private val videoProfileDefaultBitrate get() = ConnectVideoProfile.preset(resolution.preset, fps.preset, codec.codec)
	val videoProfile get() = videoProfileDefaultBitrate.let {
		val bitrate = bitrate
		if(bitrate == null)
			it
		else
			it.copy(bitrate = bitrate)
	}
}