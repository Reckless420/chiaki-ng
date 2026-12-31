// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

package com.metallic.chiaki.stream

import android.app.Application
import android.content.Context
import androidx.lifecycle.*
import com.metallic.chiaki.common.LogManager
import com.metallic.chiaki.session.StreamSession
import com.metallic.chiaki.common.Preferences
import com.metallic.chiaki.lib.*
import com.metallic.chiaki.session.StreamInput

class StreamViewModel(val application: Application, val connectInfo: ConnectInfo): ViewModel()
{
	val preferences = Preferences(application)
	val logManager = LogManager(application)

	private var _session: StreamSession? = null
	val input = StreamInput(application, preferences)
	// Frame-gen and decoder/display settings are snapshotted here, at
	// connect time, like each other. Display mode/overscan can still
	// be changed live from the in-stream toggle (setDisplayMode).
	val session = StreamSession(connectInfo, logManager, preferences.logVerbose, preferences.frameGenerationEnabled,
		preferences.frameGenerationMode.nativeValue, preferences.frameGenerationMultiplierTenths,
		preferences.lowLatencyDecoderEnabled, preferences.decoderPictureOrderEnabled,
		preferences.displayMode.nativeValue, preferences.displayOverscanPercent, input)

	// True when this connect snapshotted frame generation on: the
	// native bridge then owns aspect + overscan and the layout stays
	// full-screen (STRETCH).
	val frameGenerationActive: Boolean get() = session.frameGenerationEnabled

	private var _onScreenControlsEnabled = MutableLiveData<Boolean>(preferences.onScreenControlsEnabled)
	val onScreenControlsEnabled: LiveData<Boolean> get() = _onScreenControlsEnabled

	private var _touchpadOnlyEnabled = MutableLiveData<Boolean>(preferences.touchpadOnlyEnabled)
	val touchpadOnlyEnabled: LiveData<Boolean> get() = _touchpadOnlyEnabled

	override fun onCleared()
	{
		super.onCleared()
		_session?.shutdown()
	}

	fun setOnScreenControlsEnabled(enabled: Boolean)
	{
		preferences.onScreenControlsEnabled = enabled
		_onScreenControlsEnabled.value = enabled
	}

	fun setTouchpadOnlyEnabled(enabled: Boolean)
	{
		preferences.touchpadOnlyEnabled = enabled
		_touchpadOnlyEnabled.value = enabled
	}

	// In-stream display toggle: persist the choice and apply it live
	// (native bridge when frame generation is on, layout otherwise).
	fun setDisplayMode(mode: Preferences.DisplayMode)
	{
		preferences.displayMode = mode
		session.updateDisplayOptions(mode.nativeValue, preferences.displayOverscanPercent)
	}
}