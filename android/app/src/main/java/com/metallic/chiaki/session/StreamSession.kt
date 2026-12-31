// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

package com.metallic.chiaki.session

import android.graphics.SurfaceTexture
import android.util.Log
import android.view.*
import androidx.lifecycle.LiveData
import androidx.lifecycle.MutableLiveData
import com.metallic.chiaki.common.LogManager
import com.metallic.chiaki.lib.*

sealed class StreamState
object StreamStateIdle: StreamState()
object StreamStateConnecting: StreamState()
object StreamStateConnected: StreamState()
data class StreamStateCreateError(val error: CreateError): StreamState()
data class StreamStateQuit(val reason: QuitReason, val reasonString: String?): StreamState()
data class StreamStateLoginPinRequest(val pinIncorrect: Boolean): StreamState()

// frameGenerationMode is the bridge mode int (0 = Adaptive, 1 = Manual)
// and frameGenerationMultiplierTenths the Manual cap in tenths
// (15 = 1.5x .. 20 = 2.0x), both snapshotted at connect time.
// lowLatencyDecoder / decoderPictureOrder are likewise snapshotted at
// connect (the decoder reads them when it is created).
// displayMode is the native display int (0 = Fit, 1 = Zoom,
// 2 = Stretch, 3 = Compact) and displayOverscanPercent is 80..130;
// those two can be updated live via updateDisplayOptions().
class StreamSession(val connectInfo: ConnectInfo, val logManager: LogManager, val logVerbose: Boolean, val frameGenerationEnabled: Boolean, val frameGenerationMode: Int, val frameGenerationMultiplierTenths: Int, val lowLatencyDecoder: Boolean, val decoderPictureOrder: Boolean, displayMode: Int, displayOverscanPercent: Int, val input: StreamInput)
{
	var displayMode: Int = displayMode
		private set
	var displayOverscanPercent: Int = displayOverscanPercent
		private set

	var session: Session? = null
		private set

	private val _state = MutableLiveData<StreamState>(StreamStateIdle)
	val state: LiveData<StreamState> get() = _state
	private val _rumbleState = MutableLiveData<RumbleEvent>(RumbleEvent(0U, 0U))
	val rumbleState: LiveData<RumbleEvent> get() = _rumbleState

	private var surfaceTexture: SurfaceTexture? = null
	private var surface: Surface? = null

	init
	{
		input.controllerStateChangedCallback = {
			session?.setControllerState(it)
		}
	}

	fun shutdown()
	{
		session?.stop()
		session?.dispose()
		session = null
		_state.value = StreamStateIdle
		//surfaceTexture?.release()
	}

	fun pause()
	{
		shutdown()
	}

	fun resume()
	{
		if(session != null)
			return
		try
		{
			val session = Session(connectInfo, logManager.createNewFile().file.absolutePath, logVerbose)
			_state.value = StreamStateConnecting
			session.eventCallback = this::eventCallback
			// Frame generation must be set before the surface is
			// attached: the decoder only reads it when the codec is
			// created. Takes effect on this connect.
			session.setFrameGeneration(frameGenerationEnabled, frameGenerationMode, frameGenerationMultiplierTenths)
			// Same ordering rule for the decoder/display options:
			// before setSurface, so the decoder picks them up when
			// the codec is created.
			session.setVideoOptions(lowLatencyDecoder, decoderPictureOrder, displayMode, displayOverscanPercent)
			session.start()
			val surface = surface
			if(surface != null)
				session.setSurface(surface)
			this.session = session
		}
		catch(e: CreateError)
		{
			_state.value = StreamStateCreateError(e)
		}
	}

	private fun eventCallback(event: Event)
	{
		when(event)
		{
			is ConnectedEvent -> _state.postValue(StreamStateConnected)
			is QuitEvent -> _state.postValue(
				StreamStateQuit(
					event.reason,
					event.reasonString
				)
			)
			is LoginPinRequestEvent -> _state.postValue(
				StreamStateLoginPinRequest(
					event.pinIncorrect
				)
			)
			is RumbleEvent -> _rumbleState.postValue(event)
		}
	}

	fun attachToSurfaceView(surfaceView: SurfaceView)
	{
		surfaceView.holder.addCallback(object: SurfaceHolder.Callback {
			override fun surfaceCreated(holder: SurfaceHolder) { }

			override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int)
			{
				val surface = holder.surface
				this@StreamSession.surface = surface
				session?.setSurface(surface)
			}

			override fun surfaceDestroyed(holder: SurfaceHolder)
			{
				this@StreamSession.surface = null
				session?.setSurface(null)
			}
		})
	}

	fun attachToTextureView(textureView: TextureView)
	{
		textureView.surfaceTextureListener = object: TextureView.SurfaceTextureListener {
			override fun onSurfaceTextureAvailable(surface: SurfaceTexture, width: Int, height: Int)
			{
				if(surfaceTexture != null)
					return
				surfaceTexture = surface
				this@StreamSession.surface = Surface(surfaceTexture)
				session?.setSurface(Surface(surface))
			}

			override fun onSurfaceTextureDestroyed(surface: SurfaceTexture): Boolean
			{
				// return false if we want to keep the surface texture
				return surfaceTexture == null
			}

			override fun onSurfaceTextureSizeChanged(surface: SurfaceTexture, width: Int, height: Int) { }
			override fun onSurfaceTextureUpdated(surface: SurfaceTexture) {}
		}

		val surfaceTexture = surfaceTexture
		if(surfaceTexture != null)
			textureView.setSurfaceTexture(surfaceTexture)
	}

	fun setLoginPin(pin: String)
	{
		session?.setLoginPin(pin)
	}

	// Live display-mode/overscan change from the in-stream toggle.
	// The full option set is re-sent (decoder flags keep their
	// connect-time snapshot values, so re-sending them is a no-op for
	// the already-created decoder); the native bridge applies the new
	// display mode/overscan when frame generation owns the picture,
	// and AspectRatioFrameLayout applies them otherwise. Fail-open: a
	// native hiccup here must never break the stream.
	fun updateDisplayOptions(displayMode: Int, displayOverscanPercent: Int)
	{
		this.displayMode = displayMode
		this.displayOverscanPercent = displayOverscanPercent.coerceIn(80, 130)
		try
		{
			session?.setVideoOptions(lowLatencyDecoder, decoderPictureOrder, this.displayMode, this.displayOverscanPercent)
		}
		catch(e: Exception)
		{
			Log.w("StreamSession", "setVideoOptions failed", e)
		}
		catch(e: UnsatisfiedLinkError)
		{
			Log.w("StreamSession", "setVideoOptions unavailable", e)
		}
	}

	// Stats snapshot for the HUD (see Session.videoStats for the
	// layout), or null when there is no session. Fail-open: any
	// native error reads as "no stats", never as a stream failure.
	fun videoStats(): DoubleArray?
	{
		return try
		{
			session?.videoStats()
		}
		catch(e: Exception)
		{
			Log.w("StreamSession", "videoStats failed", e)
			null
		}
		catch(e: UnsatisfiedLinkError)
		{
			Log.w("StreamSession", "videoStats unavailable", e)
			null
		}
	}
}