// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

package com.metallic.chiaki.settings

import android.app.Activity
import android.content.Intent
import android.content.res.Resources
import android.os.Build
import android.os.Bundle
import android.text.InputType
import androidx.lifecycle.Observer
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.lifecycleScope
import androidx.preference.*
import com.metallic.chiaki.R
import com.metallic.chiaki.common.Preferences
import com.metallic.chiaki.common.exportAndShareSettingsBackup
import com.metallic.chiaki.common.ext.viewModelFactory
import com.metallic.chiaki.common.getDatabase
import com.metallic.chiaki.common.importSettingsBackupFromUri

class DataStore(val preferences: Preferences): PreferenceDataStore()
{
	override fun getBoolean(key: String?, defValue: Boolean) = when(key)
	{
		preferences.logVerboseKey -> preferences.logVerbose
		preferences.frameGenerationEnabledKey -> preferences.frameGenerationEnabled
		preferences.swapCrossMoonKey -> preferences.swapCrossMoon
		preferences.rumbleEnabledKey -> preferences.rumbleEnabled
		preferences.motionEnabledKey -> preferences.motionEnabled
		preferences.buttonHapticEnabledKey -> preferences.buttonHapticEnabled
		preferences.lowLatencyDecoderEnabledKey -> preferences.lowLatencyDecoderEnabled
		preferences.decoderPictureOrderEnabledKey -> preferences.decoderPictureOrderEnabled
		preferences.statsHudEnabledKey -> preferences.statsHudEnabled
		else -> defValue
	}

	override fun putBoolean(key: String?, value: Boolean)
	{
		when(key)
		{
			preferences.logVerboseKey -> preferences.logVerbose = value
			preferences.frameGenerationEnabledKey -> preferences.frameGenerationEnabled = value
			preferences.swapCrossMoonKey -> preferences.swapCrossMoon = value
			preferences.rumbleEnabledKey -> preferences.rumbleEnabled = value
			preferences.motionEnabledKey -> preferences.motionEnabled = value
			preferences.buttonHapticEnabledKey -> preferences.buttonHapticEnabled = value
			preferences.lowLatencyDecoderEnabledKey -> preferences.lowLatencyDecoderEnabled = value
			preferences.decoderPictureOrderEnabledKey -> preferences.decoderPictureOrderEnabled = value
			preferences.statsHudEnabledKey -> preferences.statsHudEnabled = value
		}
	}

	override fun getString(key: String, defValue: String?) = when(key)
	{
		preferences.resolutionKey -> preferences.resolution.value
		preferences.fpsKey -> preferences.fps.value
		preferences.bitrateKey -> preferences.bitrate?.toString() ?: ""
		preferences.codecKey -> preferences.codec.value
		preferences.frameGenerationModeKey -> preferences.frameGenerationMode.value
		preferences.displayModeKey -> preferences.displayMode.value
		else -> defValue
	}

	override fun putString(key: String, value: String?)
	{
		when(key)
		{
			preferences.resolutionKey ->
			{
				val resolution = Preferences.Resolution.values().firstOrNull { it.value == value } ?: return
				preferences.resolution = resolution
			}
			preferences.fpsKey ->
			{
				val fps = Preferences.FPS.values().firstOrNull { it.value == value } ?: return
				preferences.fps = fps
			}
			preferences.bitrateKey -> preferences.bitrate = value?.toIntOrNull()
			preferences.codecKey ->
			{
				val codec = Preferences.Codec.values().firstOrNull { it.value == value } ?: return
				preferences.codec = codec
			}
			preferences.frameGenerationModeKey ->
			{
				val mode = Preferences.FrameGenerationMode.values().firstOrNull { it.value == value } ?: return
				preferences.frameGenerationMode = mode
			}
			preferences.displayModeKey ->
			{
				val mode = Preferences.DisplayMode.values().firstOrNull { it.value == value } ?: return
				preferences.displayMode = mode
			}
		}
	}

	// SeekBarPreference persists an Int, which lands here.
	override fun getInt(key: String?, defValue: Int) = when(key)
	{
		preferences.frameGenerationMultiplierTenthsKey -> preferences.frameGenerationMultiplierTenths
		preferences.displayOverscanPercentKey -> preferences.displayOverscanPercent
		else -> defValue
	}

	override fun putInt(key: String?, value: Int)
	{
		when(key)
		{
			preferences.frameGenerationMultiplierTenthsKey -> preferences.frameGenerationMultiplierTenths = value
			preferences.displayOverscanPercentKey -> preferences.displayOverscanPercent = value
		}
	}
}

class SettingsFragment: PreferenceFragmentCompat(), TitleFragment
{
	companion object
	{
		private const val PICK_SETTINGS_JSON_REQUEST = 1
	}

	override fun onCreatePreferences(savedInstanceState: Bundle?, rootKey: String?)
	{
		val context = context ?: return

		val viewModel = ViewModelProvider(this, viewModelFactory { SettingsViewModel(getDatabase(context), Preferences(context)) })
			.get(SettingsViewModel::class.java)

		val preferences = viewModel.preferences
		preferenceManager.preferenceDataStore = DataStore(preferences)
		setPreferencesFromResource(R.xml.preferences, rootKey)

		// Frame generation needs AImageReader/AHardwareBuffer (API 26+).
		// Hide the toggle, mode and slider on older Android; the native
		// side refuses it too, but there is no point showing controls
		// that do nothing.
		val frameGenerationModePreference = preferenceScreen.findPreference<ListPreference>(getString(R.string.preferences_frame_generation_mode_key))
		val frameGenerationMultiplierPreference = preferenceScreen.findPreference<SeekBarPreference>(getString(R.string.preferences_frame_generation_multiplier_key))
		if(Build.VERSION.SDK_INT < Build.VERSION_CODES.O)
		{
			preferenceScreen.findPreference<SwitchPreference>(getString(R.string.preferences_frame_generation_enabled_key))?.isVisible = false
			frameGenerationModePreference?.isVisible = false
			frameGenerationMultiplierPreference?.isVisible = false
		}

		frameGenerationModePreference?.let {
			it.entryValues = Preferences.frameGenerationModeAll.map { mode -> mode.value }.toTypedArray()
			it.entries = Preferences.frameGenerationModeAll.map { mode -> getString(mode.title) }.toTypedArray()
			// Summary explains the picked mode in plain language;
			// ListPreference notifies on change, so this re-reads.
			it.summaryProvider = Preference.SummaryProvider<ListPreference> { pref ->
				if(pref.value == Preferences.FrameGenerationMode.MANUAL.value)
					getString(R.string.preferences_frame_generation_mode_summary_manual)
				else
					getString(R.string.preferences_frame_generation_mode_summary_adaptive)
			}
			// The slider only does anything in Manual mode.
			it.setOnPreferenceChangeListener { _, newValue ->
				frameGenerationMultiplierPreference?.isEnabled =
					newValue == Preferences.FrameGenerationMode.MANUAL.value
				true
			}
		}
		frameGenerationMultiplierPreference?.let {
			it.isEnabled = preferences.frameGenerationMode == Preferences.FrameGenerationMode.MANUAL
			// Value is tenths (16 = 1.6x); show it as a multiplier and
			// the fps it means for a 30fps stream (16 -> 48fps). The
			// preference notifies on change (updatesContinuously), so
			// this follows the slider while dragging.
			it.summaryProvider = Preference.SummaryProvider<SeekBarPreference> { pref ->
				val tenths = pref.value
				getString(R.string.preferences_frame_generation_multiplier_summary,
					"${tenths / 10}.${tenths % 10}x", tenths * 3)
			}
		}

		preferenceScreen.findPreference<ListPreference>(getString(R.string.preferences_display_mode_key))?.let {
			it.entryValues = Preferences.displayModeAll.map { mode -> mode.value }.toTypedArray()
			it.entries = Preferences.displayModeAll.map { mode -> getString(mode.title) }.toTypedArray()
			// Summary explains the picked mode in plain language;
			// ListPreference notifies on change, so this re-reads.
			it.summaryProvider = Preference.SummaryProvider<ListPreference> { pref ->
				getString(when(pref.value)
				{
					Preferences.DisplayMode.ZOOM.value -> R.string.preferences_display_mode_summary_zoom
					Preferences.DisplayMode.STRETCH.value -> R.string.preferences_display_mode_summary_stretch
					Preferences.DisplayMode.COMPACT.value -> R.string.preferences_display_mode_summary_compact
					else -> R.string.preferences_display_mode_summary_fit
				})
			}
		}

		preferenceScreen.findPreference<SeekBarPreference>(getString(R.string.preferences_display_overscan_percent_key))?.let {
			// Summary shows the percent; the preference notifies on
			// change (updatesContinuously), so it follows the slider.
			it.summaryProvider = Preference.SummaryProvider<SeekBarPreference> { pref ->
				getString(R.string.preferences_display_overscan_summary, pref.value)
			}
		}

		preferenceScreen.findPreference<ListPreference>(getString(R.string.preferences_resolution_key))?.let {
			it.entryValues = Preferences.resolutionAll.map { res -> res.value }.toTypedArray()
			it.entries = Preferences.resolutionAll.map { res -> getString(res.title) }.toTypedArray()
		}

		preferenceScreen.findPreference<ListPreference>(getString(R.string.preferences_fps_key))?.let {
			it.entryValues = Preferences.fpsAll.map { fps -> fps.value }.toTypedArray()
			it.entries = Preferences.fpsAll.map { fps -> getString(fps.title) }.toTypedArray()
		}

		val bitratePreference = preferenceScreen.findPreference<EditTextPreference>(getString(R.string.preferences_bitrate_key))
		val bitrateSummaryProvider = Preference.SummaryProvider<EditTextPreference> {
			preferences.bitrate?.toString() ?: getString(R.string.preferences_bitrate_auto, preferences.bitrateAuto)
		}
		bitratePreference?.let {
			it.summaryProvider = bitrateSummaryProvider
			it.setOnBindEditTextListener { editText ->
				editText.hint = getString(R.string.preferences_bitrate_auto, preferences.bitrateAuto)
				editText.inputType = InputType.TYPE_CLASS_NUMBER
				editText.setText(preferences.bitrate?.toString() ?: "")
			}
		}
		viewModel.bitrateAuto.observe(this, Observer {
			bitratePreference?.summaryProvider = bitrateSummaryProvider
		})

		preferenceScreen.findPreference<ListPreference>(getString(R.string.preferences_codec_key))?.let {
			it.entryValues = Preferences.codecAll.map { codec -> codec.value }.toTypedArray()
			it.entries = Preferences.codecAll.map { codec -> getString(codec.title) }.toTypedArray()
		}

		val registeredHostsPreference = preferenceScreen.findPreference<Preference>("registered_hosts")
		viewModel.registeredHostsCount.observe(this, Observer {
			registeredHostsPreference?.summary = getString(R.string.preferences_registered_hosts_summary, it)
		})

		preferenceScreen.findPreference<Preference>(getString(R.string.preferences_export_settings_key))?.setOnPreferenceClickListener { exportSettings(); true }
		preferenceScreen.findPreference<Preference>(getString(R.string.preferences_import_settings_key))?.setOnPreferenceClickListener { importSettings(); true }
	}

	override fun getTitle(resources: Resources): String = resources.getString(R.string.title_settings)

	private fun exportSettings()
	{
		val activity = activity ?: return
		// Settings-only backup: no console keys, safe to share.
		exportAndShareSettingsBackup(activity, lifecycleScope)
	}

	private fun importSettings()
	{
		val intent = Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
			addCategory(Intent.CATEGORY_OPENABLE)
			type = "application/json"
		}
		startActivityForResult(intent, PICK_SETTINGS_JSON_REQUEST)
	}

	override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?)
	{
		if(requestCode == PICK_SETTINGS_JSON_REQUEST && resultCode == Activity.RESULT_OK)
		{
			val activity = activity ?: return
			data?.data?.also { uri ->
				importSettingsBackupFromUri(activity, uri) {
					// Values were applied behind the preference
					// screen; recreate so every row and summary
					// re-reads them (scroll position resets).
					if(isAdded)
						activity.recreate()
				}
			}
		}
	}
}
