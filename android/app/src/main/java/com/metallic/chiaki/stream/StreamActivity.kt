// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

package com.metallic.chiaki.stream

import android.animation.Animator
import android.animation.AnimatorListenerAdapter
import android.app.AlertDialog
import android.graphics.Matrix
import android.os.*
import android.view.*
import android.widget.EditText
import androidx.appcompat.app.AppCompatActivity
import androidx.core.content.IntentCompat
import androidx.lifecycle.lifecycleScope
import androidx.core.view.ViewCompat
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.WindowInsetsControllerCompat
import androidx.core.view.isGone
import androidx.core.view.isVisible
import androidx.fragment.app.Fragment
import androidx.lifecycle.*
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import com.metallic.chiaki.R
import com.metallic.chiaki.common.Preferences
import com.metallic.chiaki.common.ext.viewModelFactory
import com.metallic.chiaki.databinding.ActivityStreamBinding
import com.metallic.chiaki.lib.ConnectInfo
import com.metallic.chiaki.lib.ConnectVideoProfile
import com.metallic.chiaki.session.*
import com.metallic.chiaki.touchcontrols.DefaultTouchControlsFragment
import com.metallic.chiaki.touchcontrols.TouchControlsFragment
import com.metallic.chiaki.touchcontrols.TouchpadOnlyFragment
import kotlinx.coroutines.Job
import kotlinx.coroutines.flow.launchIn
import kotlinx.coroutines.flow.onEach
import java.util.Locale
import kotlin.math.min

private sealed class DialogContents
private object StreamQuitDialog: DialogContents()
private object CreateErrorDialog: DialogContents()
private object PinRequestDialog: DialogContents()

class StreamActivity : AppCompatActivity()
{
	companion object
	{
		const val EXTRA_CONNECT_INFO = "connect_info"
		private const val HIDE_UI_TIMEOUT_MS = 2000L
	}

	private lateinit var viewModel: StreamViewModel
	private lateinit var binding: ActivityStreamBinding
	private lateinit var insetsController: WindowInsetsControllerCompat

	private val uiVisibilityHandler = Handler(Looper.getMainLooper())

	// True while the stream wants pointer capture (see below).
	private var streamPointerCaptureWanted = false

	// Pointer capture (PS4 touchpad acting as a phone mouse fix):
	// while the stream is up, take the mouse cursor over completely.
	// The system cursor is hidden and the touchpad is routed to the
	// game as PS touchpad input (StreamInput.onCapturedPointerEvent)
	// instead of moving a cursor over the UI and clicking things.
	// Touchscreen taps still work for the overlay. Harmless with no
	// mouse connected: requestPointerCapture just returns false.
	// NOTE: onCapturedPointerEvent / onPointerCaptureChange are View
	// methods, not Activity methods — an Activity cannot override
	// them (that failed compileDebugKotlin in runs #38/#39). The
	// captured events are delivered through the SurfaceView's
	// OnCapturedPointerListener instead, and capture is re-requested
	// whenever the window or the SurfaceView regains focus.
	private fun setupPointerCapture()
	{
		binding.surfaceView.setOnCapturedPointerListener { _, event ->
			viewModel.input.onCapturedPointerEvent(event)
		}
		binding.surfaceView.setOnFocusChangeListener { _, hasFocus ->
			if(hasFocus)
				requestStreamPointerCapture()
		}
	}

	private fun requestStreamPointerCapture()
	{
		if(!streamPointerCaptureWanted)
			return
		// Post it: requestPointerCapture silently does nothing if
		// the view is not attached/focused yet (onResume can run
		// before that), which left the touchpad with no input.
		binding.surfaceView.post {
			if(!streamPointerCaptureWanted)
				return@post
			// SurfaceView is not focusable by default (and the
			// layout does not set it), so requestFocus() silently
			// failed and pointer capture never engaged. Making
			// it focusable does not break the overlay switches:
			// they are later siblings and stay tappable, and the
			// SurfaceView is not clickable, so it takes no taps
			// away from them.
			binding.surfaceView.isFocusable = true
			binding.surfaceView.requestFocus()
			binding.surfaceView.requestPointerCapture()
		}
	}

	override fun onCreate(savedInstanceState: Bundle?)
	{
		super.onCreate(savedInstanceState)

		val connectInfo = IntentCompat.getParcelableExtra(intent, EXTRA_CONNECT_INFO, ConnectInfo::class.java)
		if(connectInfo == null)
		{
			finish()
			return
		}

		viewModel = ViewModelProvider(this, viewModelFactory {
			StreamViewModel(application, connectInfo)
		})[StreamViewModel::class.java]

		viewModel.input.observe(this)

		binding = ActivityStreamBinding.inflate(layoutInflater)
		setContentView(binding.root)
		setupPointerCapture()

		WindowCompat.setDecorFitsSystemWindows(window, false)
		insetsController = WindowCompat.getInsetsController(window, window.decorView)
		insetsController.systemBarsBehavior = WindowInsetsControllerCompat.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE

		ViewCompat.setOnApplyWindowInsetsListener(window.decorView) { _, insets ->
			val systemBars = insets.isVisible(WindowInsetsCompat.Type.systemBars())
			if(systemBars)
				showOverlay()
			else
				hideOverlay()
			insets
		}

		viewModel.onScreenControlsEnabled.observe(this, Observer {
			if(binding.onScreenControlsSwitch.isChecked != it)
				binding.onScreenControlsSwitch.isChecked = it
			if(binding.onScreenControlsSwitch.isChecked)
				binding.touchpadOnlySwitch.isChecked = false
		})
		binding.onScreenControlsSwitch.setOnCheckedChangeListener { _, isChecked ->
			viewModel.setOnScreenControlsEnabled(isChecked)
			showOverlay()
		}

		viewModel.touchpadOnlyEnabled.observe(this, Observer {
			if(binding.touchpadOnlySwitch.isChecked != it)
				binding.touchpadOnlySwitch.isChecked = it
			if(binding.touchpadOnlySwitch.isChecked)
				binding.onScreenControlsSwitch.isChecked = false
		})
		binding.touchpadOnlySwitch.setOnCheckedChangeListener { _, isChecked ->
			viewModel.setTouchpadOnlyEnabled(isChecked)
			showOverlay()
		}

		// Display mode is persisted: start the toggle on the saved
		// choice (set before the listener, so this does not look
		// like a user change), and save every later change. The
		// change applies live: the native bridge re-applies aspect +
		// overscan while frame generation owns the picture, and
		// AspectRatioFrameLayout applies mode + overscan otherwise.
		binding.displayModeToggle.check(TransformMode.buttonIdFor(viewModel.preferences.displayMode))
		binding.displayModeToggle.addOnButtonCheckedListener { _, checkedId, isChecked ->
			if(!isChecked)
				return@addOnButtonCheckedListener
			viewModel.setDisplayMode(TransformMode.fromButton(checkedId).displayMode)
			adjustStreamViewAspect()
			showOverlay()
		}

		//viewModel.session.attachToTextureView(textureView)
		viewModel.session.attachToSurfaceView(binding.surfaceView)
		viewModel.session.state.observe(this, Observer { this.stateChanged(it) })
		adjustStreamViewAspect()

		if(Preferences(this).rumbleEnabled)
		{
			val vibrator = getSystemService(VIBRATOR_SERVICE) as Vibrator
			viewModel.session.rumbleState.observe(this, Observer {
				val amplitude = min(255, (it.left.toInt() + it.right.toInt()) / 2)
				vibrator.cancel()
				if(amplitude == 0)
					return@Observer
				if(Build.VERSION.SDK_INT >= Build.VERSION_CODES.O)
					vibrator.vibrate(VibrationEffect.createOneShot(1000, amplitude))
				else
					vibrator.vibrate(1000)
			})
		}
	}

	private var controlsJob: Job? = null

	override fun onAttachFragment(fragment: Fragment)
	{
		super.onAttachFragment(fragment)
		if(fragment is TouchControlsFragment)
		{
			controlsJob?.cancel()
			controlsJob = fragment.controllerState
				.onEach { viewModel.input.touchControllerState = it }
				.launchIn(lifecycleScope)
			fragment.onScreenControlsEnabled = viewModel.onScreenControlsEnabled
			if(fragment is TouchpadOnlyFragment)
				fragment.touchpadOnlyEnabled = viewModel.touchpadOnlyEnabled
		}
	}

	override fun onResume()
	{
		super.onResume()
		hideSystemUI()
		viewModel.session.resume()
		startStatsHud()
		streamPointerCaptureWanted = true
		requestStreamPointerCapture()
	}

	override fun onPause()
	{
		super.onPause()
		stopStatsHud()
		streamPointerCaptureWanted = false
		binding.surfaceView.releasePointerCapture()
		viewModel.input.clearCapturedTouchpad()
		viewModel.session.pause()
	}

	override fun onDestroy()
	{
		super.onDestroy()
		stopStatsHud()
		controlsJob?.cancel()
	}

	private fun reconnect()
	{
		viewModel.session.shutdown()
		viewModel.session.resume()
	}

	private val hideSystemUIRunnable = Runnable { hideSystemUI() }

	private fun showOverlay()
	{
		binding.overlay.isVisible = true
		binding.overlay.animate()
			.alpha(1.0f)
			.setListener(object: AnimatorListenerAdapter()
			{
				override fun onAnimationEnd(animation: Animator)
				{
					binding.overlay.alpha = 1.0f
				}
			})
		uiVisibilityHandler.removeCallbacks(hideSystemUIRunnable)
		uiVisibilityHandler.postDelayed(hideSystemUIRunnable, HIDE_UI_TIMEOUT_MS)
	}

	private fun hideOverlay()
	{
		binding.overlay.animate()
			.alpha(0.0f)
			.setListener(object: AnimatorListenerAdapter()
			{
				override fun onAnimationEnd(animation: Animator)
				{
					binding.overlay.isGone = true
				}
			})
	}

	override fun onWindowFocusChanged(hasFocus: Boolean)
	{
		super.onWindowFocusChanged(hasFocus)
		if(hasFocus)
		{
			hideSystemUI()
			requestStreamPointerCapture()
		}
	}

	private fun hideSystemUI()
	{
		insetsController.hide(WindowInsetsCompat.Type.systemBars())
	}

	private var dialogContents: DialogContents? = null
	private var dialog: AlertDialog? = null
		set(value)
		{
			field = value
			if(value == null)
				dialogContents = null
		}

	private fun stateChanged(state: StreamState)
	{
		binding.progressBar.visibility = if(state == StreamStateConnecting) View.VISIBLE else View.GONE

		when(state)
		{
			is StreamStateQuit ->
			{
				if(dialogContents != StreamQuitDialog)
				{
					if(state.reason.isError)
					{
						dialog?.dismiss()
						val reasonStr = state.reasonString
						val dialog = MaterialAlertDialogBuilder(this)
							.setMessage(getString(R.string.alert_message_session_quit, state.reason.toString())
									+ (if(reasonStr != null) "\n$reasonStr" else ""))
							.setPositiveButton(R.string.action_reconnect) { _, _ ->
								dialog = null
								reconnect()
							}
							.setOnCancelListener {
								dialog = null
								finish()
							}
							.setNegativeButton(R.string.action_quit_session) { _, _ ->
								dialog = null
								finish()
							}
							.create()
						dialogContents = StreamQuitDialog
						dialog.show()
					}
					else
						finish()
				}
			}

			is StreamStateCreateError ->
			{
				if(dialogContents != CreateErrorDialog)
				{
					dialog?.dismiss()
					val dialog = MaterialAlertDialogBuilder(this)
						.setMessage(getString(R.string.alert_message_session_create_error, state.error.errorCode.toString()))
						.setOnDismissListener {
							dialog = null
							finish()
						}
						.setNegativeButton(R.string.action_quit_session) { _, _ -> }
						.create()
					dialogContents = CreateErrorDialog
					dialog.show()
				}
			}

			is StreamStateLoginPinRequest ->
			{
				if(dialogContents != PinRequestDialog)
				{
					dialog?.dismiss()

					val view = layoutInflater.inflate(R.layout.dialog_login_pin, null)
					val pinEditText = view.findViewById<EditText>(R.id.pinEditText)

					val dialog = MaterialAlertDialogBuilder(this)
						.setMessage(
							if(state.pinIncorrect)
								R.string.alert_message_login_pin_request_incorrect
							else
								R.string.alert_message_login_pin_request)
						.setView(view)
						.setPositiveButton(R.string.action_login_pin_connect) { _, _ ->
							dialog = null
							viewModel.session.setLoginPin(pinEditText.text.toString())
						}
						.setOnCancelListener {
							dialog = null
							finish()
						}
						.setNegativeButton(R.string.action_quit_session) { _, _ ->
							dialog = null
							finish()
						}
						.create()
					dialogContents = PinRequestDialog
					dialog.show()
				}
			}
			else ->{}
		}
	}

	private fun adjustTextureViewAspect(textureView: TextureView)
	{
		val trans = TextureViewTransform(viewModel.session.connectInfo.videoProfile, textureView)
		val resolution = trans.resolutionFor(TransformMode.fromButton(binding.displayModeToggle.checkedButtonId))
		Matrix().also {
			textureView.getTransform(it)
			it.setScale(resolution.width / trans.viewWidth, resolution.height / trans.viewHeight)
			it.postTranslate((trans.viewWidth - resolution.width) * 0.5f, (trans.viewHeight - resolution.height) * 0.5f)
			textureView.setTransform(it)
		}
	}

	private fun adjustSurfaceViewAspect()
	{
		val videoProfile = viewModel.session.connectInfo.videoProfile
		binding.aspectRatioLayout.aspectRatio = videoProfile.width.toFloat() / videoProfile.height.toFloat()
		if(viewModel.frameGenerationActive)
		{
			// Frame generation was snapshotted on for this connect:
			// the native bridge owns aspect + overscan, so the
			// layout stays full-screen and toggle changes go to
			// the bridge live (see setDisplayMode).
			binding.aspectRatioLayout.mode = TransformMode.STRETCH
			binding.aspectRatioLayout.scalePercent = 100
		}
		else
		{
			binding.aspectRatioLayout.mode = TransformMode.fromButton(binding.displayModeToggle.checkedButtonId)
			binding.aspectRatioLayout.scalePercent = viewModel.preferences.displayOverscanPercent
		}
	}

	// --- Stats HUD -------------------------------------------------
	// Polled about once a second, only while enabled in settings and
	// the activity is resumed. Fail-open throughout: any error hides
	// the HUD and polling stops, the stream is never touched.

	private val statsHudHandler = Handler(Looper.getMainLooper())
	private var statsHudActive = false
	private var statsHudPrev: DoubleArray? = null
	private var statsHudPrevTimeMs: Long = 0

	private val statsHudRunnable = object: Runnable
	{
		override fun run()
		{
			if(!statsHudActive)
				return
			updateStatsHud()
			if(statsHudActive)
				statsHudHandler.postDelayed(this, 1000L)
		}
	}

	private fun startStatsHud()
	{
		stopStatsHud()
		if(!viewModel.preferences.statsHudEnabled)
		{
			binding.statsHud.isGone = true
			return
		}
		statsHudPrev = null
		statsHudActive = true
		binding.statsHud.isVisible = true
		binding.statsHud.text = "stats: waiting for stream"
		statsHudHandler.post(statsHudRunnable)
	}

	private fun stopStatsHud()
	{
		statsHudActive = false
		statsHudHandler.removeCallbacks(statsHudRunnable)
		statsHudPrev = null
		if(::binding.isInitialized)
			binding.statsHud.isGone = true
	}

	private fun updateStatsHud()
	{
		try
		{
			val stats = viewModel.session.videoStats()
			if(stats == null || stats.size < 16)
			{
				statsHudPrev = null
				binding.statsHud.text = "stats: waiting for stream"
				return
			}
			val nowMs = SystemClock.elapsedRealtime()
			val prev = statsHudPrev
			val dtSec = (nowMs - statsHudPrevTimeMs) / 1000.0
			// Stream fps / bitrate from the cumulative decoded-frame
			// and byte counters; first sample (or a counter reset on
			// reconnect) has no rate yet.
			var streamFps = -1.0
			var mbps = -1.0
			if(prev != null && dtSec > 0.1)
			{
				val decodedDelta = stats[4] - prev[4]
				val bytesDelta = stats[7] - prev[7]
				if(decodedDelta >= 0)
					streamFps = decodedDelta / dtSec
				if(bytesDelta >= 0)
					mbps = bytesDelta * 8.0 / dtSec / 1000000.0
			}
			statsHudPrev = stats
			statsHudPrevTimeMs = nowMs
			binding.statsHud.text = formatStatsHud(stats, streamFps, mbps)
			binding.statsHud.isVisible = true
		}
		catch(e: Exception)
		{
			// Fail-open: hide and stop polling, never break the stream.
			stopStatsHud()
		}
	}

	// stats layout: see Session.videoStats in Chiaki.kt. Unknown
	// values (-1) render as "--".
	private fun formatStatsHud(stats: DoubleArray, streamFps: Double, mbps: Double): String
	{
		fun num(value: Double, format: String) =
			if(value < 0) "--" else String.format(Locale.US, format, value)
		val codec = when(stats[2].toInt())
		{
			0 -> "H264"
			1 -> "H265"
			else -> "codec?"
		}
		val line1 = String.format(Locale.US, "%dx%d %s %sfps %sMbps lost %d rec %d",
			stats[0].toInt(), stats[1].toInt(), codec,
			num(streamFps, "%.0f"), num(mbps, "%.1f"),
			stats[5].toLong(), stats[6].toLong())
		val tier = when(stats[12].toInt())
		{
			2 -> "full"
			1 -> "reduced"
			0 -> "minimal"
			else -> "--"
		}
		val line2 = String.format(Locale.US, "FG %s present %sfps latency %sms skip %s%% motion %s tier %s",
			if(stats[13] > 0.5) "on" else "off",
			num(stats[9], "%.0f"), num(stats[8], "%.0f"),
			num(stats[10], "%.0f"), num(stats[11], "%.2f"), tier)
		val line3 = String.format(Locale.US, "received %d decoded %d generated %d presented %d",
			stats[3].toLong(), stats[4].toLong(), stats[14].toLong(), stats[15].toLong())
		return "$line1\n$line2\n$line3"
	}

	private fun adjustStreamViewAspect() = adjustSurfaceViewAspect()

	override fun dispatchKeyEvent(event: KeyEvent) = viewModel.input.dispatchKeyEvent(event) || super.dispatchKeyEvent(event)
	override fun onGenericMotionEvent(event: MotionEvent) = viewModel.input.onGenericMotionEvent(event) || super.onGenericMotionEvent(event)
}

enum class TransformMode(val displayMode: Preferences.DisplayMode)
{
	FIT(Preferences.DisplayMode.FIT),
	STRETCH(Preferences.DisplayMode.STRETCH),
	ZOOM(Preferences.DisplayMode.ZOOM),
	// Fit scaled to 85% (see AspectRatioFrameLayout).
	COMPACT(Preferences.DisplayMode.COMPACT);

	companion object
	{
		fun fromButton(displayModeButtonId: Int)
			= when (displayModeButtonId)
			{
				R.id.display_mode_stretch_button -> STRETCH
				R.id.display_mode_zoom_button -> ZOOM
				R.id.display_mode_compact_button -> COMPACT
				else -> FIT
			}

		fun buttonIdFor(displayMode: Preferences.DisplayMode)
			= when(displayMode)
			{
				Preferences.DisplayMode.ZOOM -> R.id.display_mode_zoom_button
				Preferences.DisplayMode.STRETCH -> R.id.display_mode_stretch_button
				Preferences.DisplayMode.COMPACT -> R.id.display_mode_compact_button
				Preferences.DisplayMode.FIT -> R.id.display_mode_normal_button
			}
	}
}

class TextureViewTransform(private val videoProfile: ConnectVideoProfile, private val textureView: TextureView)
{
	private val contentWidth : Float get() = videoProfile.width.toFloat()
	private val contentHeight : Float get() = videoProfile.height.toFloat()
	val viewWidth : Float get() = textureView.width.toFloat()
	val viewHeight : Float get() = textureView.height.toFloat()
	private val contentAspect : Float get() =  contentHeight / contentWidth

	fun resolutionFor(mode: TransformMode): Resolution
		= when(mode)
		{
			TransformMode.STRETCH -> strechedResolution
			TransformMode.ZOOM -> zoomedResolution
			TransformMode.FIT -> normalResolution
			TransformMode.COMPACT -> normalResolution.let { Resolution(it.width * 0.85f, it.height * 0.85f) }
		}

	private val strechedResolution get() = Resolution(viewWidth, viewHeight)

	private val zoomedResolution get() =
		if(viewHeight > viewWidth * contentAspect)
		{
			val zoomFactor = viewHeight / contentHeight
			Resolution(contentWidth * zoomFactor, viewHeight)
		}
		else
		{
			val zoomFactor = viewWidth / contentWidth
			Resolution(viewWidth, contentHeight * zoomFactor)
		}

	private val normalResolution get() =
		if(viewHeight > viewWidth * contentAspect)
			Resolution(viewWidth, viewWidth * contentAspect)
		else
			Resolution(viewHeight / contentAspect, viewHeight)
}


data class Resolution(val width: Float, val height: Float)
