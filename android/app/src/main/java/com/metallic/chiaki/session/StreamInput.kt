package com.metallic.chiaki.session

import android.content.Context
import android.hardware.*
import android.os.Handler
import android.os.Looper
import android.view.*
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.LifecycleObserver
import androidx.lifecycle.LifecycleOwner
import androidx.lifecycle.OnLifecycleEvent
import com.metallic.chiaki.common.Preferences
import com.metallic.chiaki.lib.ControllerState

class StreamInput(val context: Context, val preferences: Preferences)
{
	var controllerStateChangedCallback: ((ControllerState) -> Unit)? = null

	val controllerState: ControllerState get()
	{
		val controllerState = sensorControllerState or keyControllerState or motionControllerState

		val windowManager = context.getSystemService(Context.WINDOW_SERVICE) as WindowManager
		@Suppress("DEPRECATION")
		when(windowManager.defaultDisplay.rotation)
		{
			Surface.ROTATION_90 -> {
				controllerState.accelX *= -1.0f
				controllerState.accelZ *= -1.0f
				controllerState.gyroX *= -1.0f
				controllerState.gyroZ *= -1.0f
				controllerState.orientX *= -1.0f
				controllerState.orientZ *= -1.0f
			}
			else -> {}
		}

		// prioritize motion controller's l2 and r2 over key
		// (some controllers send only key, others both but key earlier than full press)
		if(motionControllerState.l2State > 0U)
			controllerState.l2State = motionControllerState.l2State
		if(motionControllerState.r2State > 0U)
			controllerState.r2State = motionControllerState.r2State

		return controllerState or touchControllerState or capturedTouchpadState
	}

	// Captured-pointer touchpad (PS4 controller touchpad acting as a
	// phone mouse fix): when pointer capture is active the system
	// cursor is hidden and the touchpad's relative movement arrives in
	// onCapturedPointerEvent instead of moving a mouse cursor over the
	// UI. We turn it back into an absolute PS touchpad touch. A short
	// stillness timeout lifts the touch, since a mouse-like device
	// sends no explicit finger-up event.
	private val capturedTouchpadState = ControllerState()
	private var capturedTouchId: UByte? = null
	private var capturedTouchX = ControllerState.TOUCHPAD_WIDTH.toFloat() / 2f
	private var capturedTouchY = ControllerState.TOUCHPAD_HEIGHT.toFloat() / 2f
	private val capturedTouchHandler = Handler(Looper.getMainLooper())
	private val capturedTouchLiftRunnable = Runnable { liftCapturedTouch() }

	private fun liftCapturedTouch()
	{
		capturedTouchId?.let { capturedTouchpadState.stopTouch(it) }
		capturedTouchId = null
		capturedTouchpadState.buttons = capturedTouchpadState.buttons and ControllerState.BUTTON_TOUCHPAD.inv()
		controllerStateUpdated()
	}

	fun clearCapturedTouchpad()
	{
		capturedTouchHandler.removeCallbacks(capturedTouchLiftRunnable)
		liftCapturedTouch()
	}

	// Called from the SurfaceView's OnCapturedPointerListener (set up
	// in StreamActivity.setupPointerCapture) while pointer capture is
	// active. Returns true when the event was consumed as
	// PS touchpad input (so it never reaches the UI as a mouse click).
	fun onCapturedPointerEvent(event: MotionEvent): Boolean
	{
		// Accept every pointer source Android may deliver captured
		// DS4-touchpad events with. The old check required
		// SOURCE_MOUSE exactly; captured-pointer events commonly
		// arrive as SOURCE_MOUSE_RELATIVE (and some builds report
		// the DS4 touchpad as SOURCE_TOUCHPAD), so every event was
		// rejected here and the touchpad did nothing at all while
		// capture hid the cursor (2026-12-20 test).
		val pointerSources = InputDevice.SOURCE_MOUSE or
			InputDevice.SOURCE_MOUSE_RELATIVE or
			InputDevice.SOURCE_TOUCHPAD
		if(event.source and pointerSources == 0)
			return false
		when(event.actionMasked)
		{
			MotionEvent.ACTION_HOVER_MOVE, MotionEvent.ACTION_MOVE ->
			{
				// Relative axes are the captured-pointer contract;
				// fall back to X/Y deltas if a build reports the
				// movement there instead (both zero = no move).
				var dx = event.getAxisValue(MotionEvent.AXIS_RELATIVE_X)
				var dy = event.getAxisValue(MotionEvent.AXIS_RELATIVE_Y)
				if(dx == 0f && dy == 0f)
				{
					dx = event.getAxisValue(MotionEvent.AXIS_X)
					dy = event.getAxisValue(MotionEvent.AXIS_Y)
				}
				capturedTouchX = (capturedTouchX + dx).coerceIn(0f, (ControllerState.TOUCHPAD_WIDTH - 1u).toFloat())
				capturedTouchY = (capturedTouchY + dy).coerceIn(0f, (ControllerState.TOUCHPAD_HEIGHT - 1u).toFloat())
				val x = capturedTouchX.toUInt().toUShort()
				val y = capturedTouchY.toUInt().toUShort()
				if(capturedTouchId == null)
					capturedTouchId = capturedTouchpadState.startTouch(x, y)
				else
					capturedTouchpadState.setTouchPos(capturedTouchId!!, x, y)
				capturedTouchHandler.removeCallbacks(capturedTouchLiftRunnable)
				capturedTouchHandler.postDelayed(capturedTouchLiftRunnable, 150)
				controllerStateUpdated()
				return true
			}
			// Touchpad click: captured mode documents
			// ACTION_BUTTON_PRESS/RELEASE, but some builds deliver
			// ACTION_DOWN/UP for the primary button instead.
			// Handle both so the click always lands.
			MotionEvent.ACTION_BUTTON_PRESS, MotionEvent.ACTION_DOWN ->
			{
				if(event.actionMasked == MotionEvent.ACTION_DOWN ||
					event.actionButton == MotionEvent.BUTTON_PRIMARY)
				{
					// A click is also a touch at the current spot.
					if(capturedTouchId == null)
						capturedTouchId = capturedTouchpadState.startTouch(
							capturedTouchX.toUInt().toUShort(),
							capturedTouchY.toUInt().toUShort())
					capturedTouchHandler.removeCallbacks(capturedTouchLiftRunnable)
					capturedTouchpadState.buttons = capturedTouchpadState.buttons or ControllerState.BUTTON_TOUCHPAD
					controllerStateUpdated()
					return true
				}
				return false
			}
			MotionEvent.ACTION_BUTTON_RELEASE, MotionEvent.ACTION_UP ->
			{
				if(event.actionMasked == MotionEvent.ACTION_UP ||
					event.actionButton == MotionEvent.BUTTON_PRIMARY)
				{
					capturedTouchpadState.buttons = capturedTouchpadState.buttons and ControllerState.BUTTON_TOUCHPAD.inv()
					capturedTouchHandler.removeCallbacks(capturedTouchLiftRunnable)
					capturedTouchHandler.postDelayed(capturedTouchLiftRunnable, 150)
					controllerStateUpdated()
					return true
				}
				return false
			}
			else -> return false
		}
	}

	private val sensorControllerState = ControllerState() // from Motion Sensors
	private val keyControllerState = ControllerState() // from KeyEvents
	private val motionControllerState = ControllerState() // from MotionEvents
	var touchControllerState = ControllerState()
		set(value)
		{
			field = value
			controllerStateUpdated()
		}

	private val swapCrossMoon = preferences.swapCrossMoon

	private val sensorEventListener = object: SensorEventListener {
		override fun onSensorChanged(event: SensorEvent)
		{
			when(event.sensor.type)
			{
				Sensor.TYPE_ACCELEROMETER -> {
					sensorControllerState.accelX = event.values[1] / SensorManager.GRAVITY_EARTH
					sensorControllerState.accelY = event.values[2] / SensorManager.GRAVITY_EARTH
					sensorControllerState.accelZ = event.values[0] / SensorManager.GRAVITY_EARTH
				}
				Sensor.TYPE_GYROSCOPE -> {
					sensorControllerState.gyroX = event.values[1]
					sensorControllerState.gyroY = event.values[2]
					sensorControllerState.gyroZ = event.values[0]
				}
				Sensor.TYPE_ROTATION_VECTOR -> {
					val q = floatArrayOf(0f, 0f, 0f, 0f)
					SensorManager.getQuaternionFromVector(q, event.values)
					sensorControllerState.orientX = q[2]
					sensorControllerState.orientY = q[3]
					sensorControllerState.orientZ = q[1]
					sensorControllerState.orientW = q[0]
				}
				else -> return
			}
			controllerStateUpdated()
		}

		override fun onAccuracyChanged(sensor: Sensor, accuracy: Int) {}
	}

	private val motionLifecycleObserver = object: LifecycleObserver {
		@OnLifecycleEvent(Lifecycle.Event.ON_RESUME)
		fun onResume()
		{
			val samplingPeriodUs = 4000
			val sensorManager = context.getSystemService(Context.SENSOR_SERVICE) as SensorManager
			listOfNotNull(
				sensorManager.getDefaultSensor(Sensor.TYPE_ACCELEROMETER),
				sensorManager.getDefaultSensor(Sensor.TYPE_GYROSCOPE),
				sensorManager.getDefaultSensor(Sensor.TYPE_ROTATION_VECTOR)
			).forEach {
				sensorManager.registerListener(sensorEventListener, it, samplingPeriodUs)
			}
		}

		@OnLifecycleEvent(Lifecycle.Event.ON_PAUSE)
		fun onPause()
		{
			val sensorManager = context.getSystemService(Context.SENSOR_SERVICE) as SensorManager
			sensorManager.unregisterListener(sensorEventListener)
		}
	}

	fun observe(lifecycleOwner: LifecycleOwner)
	{
		if(preferences.motionEnabled)
			lifecycleOwner.lifecycle.addObserver(motionLifecycleObserver)
	}

	private fun controllerStateUpdated()
	{
		controllerStateChangedCallback?.let { it(controllerState) }
	}

	fun dispatchKeyEvent(event: KeyEvent): Boolean
	{
		//Log.i("StreamSession", "key event $event")
		if(event.action != KeyEvent.ACTION_DOWN && event.action != KeyEvent.ACTION_UP)
			return false

		when(event.keyCode)
		{
			KeyEvent.KEYCODE_BUTTON_L2 -> {
				keyControllerState.l2State = if(event.action == KeyEvent.ACTION_DOWN) UByte.MAX_VALUE else 0U
				return true
			}
			KeyEvent.KEYCODE_BUTTON_R2 -> {
				keyControllerState.r2State = if(event.action == KeyEvent.ACTION_DOWN) UByte.MAX_VALUE else 0U
				return true
			}
		}

		val buttonMask: UInt = when(event.keyCode)
		{
			// dpad handled by MotionEvents
			//KeyEvent.KEYCODE_DPAD_LEFT -> ControllerState.BUTTON_DPAD_LEFT
			//KeyEvent.KEYCODE_DPAD_RIGHT -> ControllerState.BUTTON_DPAD_RIGHT
			//KeyEvent.KEYCODE_DPAD_UP -> ControllerState.BUTTON_DPAD_UP
			//KeyEvent.KEYCODE_DPAD_DOWN -> ControllerState.BUTTON_DPAD_DOWN
			KeyEvent.KEYCODE_BUTTON_A -> if(swapCrossMoon) ControllerState.BUTTON_MOON else ControllerState.BUTTON_CROSS
			KeyEvent.KEYCODE_BUTTON_B -> if(swapCrossMoon) ControllerState.BUTTON_CROSS else ControllerState.BUTTON_MOON
			KeyEvent.KEYCODE_BUTTON_X -> if(swapCrossMoon) ControllerState.BUTTON_PYRAMID else ControllerState.BUTTON_BOX
			KeyEvent.KEYCODE_BUTTON_Y -> if(swapCrossMoon) ControllerState.BUTTON_BOX else ControllerState.BUTTON_PYRAMID
			KeyEvent.KEYCODE_BUTTON_L1 -> ControllerState.BUTTON_L1
			KeyEvent.KEYCODE_BUTTON_R1 -> ControllerState.BUTTON_R1
			KeyEvent.KEYCODE_BUTTON_THUMBL -> ControllerState.BUTTON_L3
			KeyEvent.KEYCODE_BUTTON_THUMBR -> ControllerState.BUTTON_R3
			KeyEvent.KEYCODE_BUTTON_SELECT -> ControllerState.BUTTON_SHARE
			KeyEvent.KEYCODE_BUTTON_START -> ControllerState.BUTTON_OPTIONS
			KeyEvent.KEYCODE_BUTTON_C -> ControllerState.BUTTON_PS
			KeyEvent.KEYCODE_BUTTON_MODE -> ControllerState.BUTTON_PS
			else -> return false
		}

		keyControllerState.buttons = keyControllerState.buttons.run {
			when(event.action)
			{
				KeyEvent.ACTION_DOWN -> this or buttonMask
				KeyEvent.ACTION_UP -> this and buttonMask.inv()
				else -> this
			}
		}

		controllerStateUpdated()
		return true
	}

	fun onGenericMotionEvent(event: MotionEvent): Boolean
	{
		// Fallback: if pointer capture did not engage (request can
		// silently fail before the view is attached/focused), DS4
		// touchpad mouse events arrive here instead. Route them to
		// the same touchpad handling and consume them so they never
		// click on-screen controls. (Cursor may still be visible in
		// this fallback; capture is the primary path.)
		val pointerSources = InputDevice.SOURCE_MOUSE or
			InputDevice.SOURCE_MOUSE_RELATIVE or
			InputDevice.SOURCE_TOUCHPAD
		if(event.source and pointerSources != 0 &&
			event.source and InputDevice.SOURCE_CLASS_JOYSTICK == 0)
			return onCapturedPointerEvent(event)
		if(event.source and InputDevice.SOURCE_CLASS_JOYSTICK != InputDevice.SOURCE_CLASS_JOYSTICK)
			return false
		fun Float.signedAxis() = (this * Short.MAX_VALUE).toInt().toShort()
		fun Float.unsignedAxis() = (this * UByte.MAX_VALUE.toFloat()).toUInt().toUByte()
		motionControllerState.leftX = event.getAxisValue(MotionEvent.AXIS_X).signedAxis()
		motionControllerState.leftY = event.getAxisValue(MotionEvent.AXIS_Y).signedAxis()
		motionControllerState.rightX = event.getAxisValue(MotionEvent.AXIS_Z).signedAxis()
		motionControllerState.rightY = event.getAxisValue(MotionEvent.AXIS_RZ).signedAxis()
		motionControllerState.l2State = event.getAxisValue(MotionEvent.AXIS_LTRIGGER).unsignedAxis()
		motionControllerState.r2State = event.getAxisValue(MotionEvent.AXIS_RTRIGGER).unsignedAxis()
		motionControllerState.buttons = motionControllerState.buttons.let {
			val dpadX = event.getAxisValue(MotionEvent.AXIS_HAT_X)
			val dpadY = event.getAxisValue(MotionEvent.AXIS_HAT_Y)
			val dpadButtons =
				(if(dpadX > 0.5f) ControllerState.BUTTON_DPAD_RIGHT else 0U) or
						(if(dpadX < -0.5f) ControllerState.BUTTON_DPAD_LEFT else 0U) or
						(if(dpadY > 0.5f) ControllerState.BUTTON_DPAD_DOWN else 0U) or
						(if(dpadY < -0.5f) ControllerState.BUTTON_DPAD_UP else 0U)
			it and (ControllerState.BUTTON_DPAD_RIGHT or
					ControllerState.BUTTON_DPAD_LEFT or
					ControllerState.BUTTON_DPAD_DOWN or
					ControllerState.BUTTON_DPAD_UP).inv() or
					dpadButtons
		}
		//Log.i("StreamSession", "motionEvent => $motionControllerState")
		controllerStateUpdated()
		return true
	}
}