package com.metallic.chiaki.stream

import android.content.Context
import android.util.AttributeSet
import android.widget.FrameLayout

// see ExoPlayer's AspectRatioFrameLayout
//
// Overscan (scalePercent) and the Compact mode follow the approach in
// Kagami-4X (AGPL): the measured size for the chosen mode is scaled by
// scalePercent/100, so values over 100 crop the edges (the layout is
// centred in its parent) and values under 100 shrink the picture with
// borders. Compact is Fit scaled to 85% before overscan is applied.
// While frame generation is on, StreamActivity keeps this layout at
// STRETCH/100% and the native bridge owns aspect + overscan instead.
class AspectRatioFrameLayout @JvmOverloads constructor(context: Context, attrs: AttributeSet? = null): FrameLayout(context, attrs)
{
	companion object
	{
		private const val COMPACT_SCALE = 0.85f
	}

	var aspectRatio = 0f
		set(value)
		{
			if(field != value)
			{
				field = value
				requestLayout()
			}
		}

	var mode: TransformMode = TransformMode.FIT
		set(value)
		{
			if(field != value)
			{
				field = value
				requestLayout()
			}
		}

	// Fine zoom / overscan in percent, 80..130 (100 = normal size).
	var scalePercent: Int = 100
		set(value)
		{
			val clamped = value.coerceIn(80, 130)
			if(field != clamped)
			{
				field = clamped
				requestLayout()
			}
		}

	override fun onMeasure(widthMeasureSpec: Int, heightMeasureSpec: Int)
	{
		super.onMeasure(widthMeasureSpec, heightMeasureSpec)
		if(aspectRatio <= 0)
		{
			// Aspect ratio not set.
			return
		}
		var width = measuredWidth
		var height = measuredHeight
		if(width <= 0 || height <= 0)
			return
		val viewAspectRatio = width.toFloat() / height
		val aspectDeformation = aspectRatio / viewAspectRatio - 1
		when(mode)
		{
			TransformMode.ZOOM ->
				if(aspectDeformation > 0)
					width = (height * aspectRatio).toInt()
				else
					height = (width / aspectRatio).toInt()
			TransformMode.FIT, TransformMode.COMPACT ->
				if(aspectDeformation > 0)
					height = (width / aspectRatio).toInt()
				else
					width = (height * aspectRatio).toInt()
			TransformMode.STRETCH -> {}
		}
		// Compact sits inside the Fit size; overscan then scales
		// whatever the mode produced. Both apply even when the
		// stream aspect already matches the screen (the old
		// near-zero-deformation early return would have skipped
		// them on a 16:9 phone showing a 16:9 stream).
		var scale = scalePercent / 100f
		if(mode == TransformMode.COMPACT)
			scale *= COMPACT_SCALE
		if(scale != 1.0f)
		{
			width = (width * scale).toInt().coerceAtLeast(1)
			height = (height * scale).toInt().coerceAtLeast(1)
		}
		super.onMeasure(
			MeasureSpec.makeMeasureSpec(width, MeasureSpec.EXACTLY),
			MeasureSpec.makeMeasureSpec(height, MeasureSpec.EXACTLY)
		)
	}
}
