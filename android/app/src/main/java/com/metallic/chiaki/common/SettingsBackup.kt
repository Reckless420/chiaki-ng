// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

package com.metallic.chiaki.common

import android.app.Activity
import android.content.ClipData
import android.content.Intent
import android.net.Uri
import android.util.Log
import androidx.core.content.FileProvider
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import com.metallic.chiaki.R
import com.squareup.moshi.JsonReader
import com.squareup.moshi.JsonWriter
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import okio.Buffer
import java.io.File
import java.io.IOException

// Settings-only backup (feature 24).
//
// This replaces the old export/import in the UI, which wrote the
// registered/manual hosts including their secret Remote Play keys to
// a shareable JSON file. A backup here contains ONLY the allowlisted
// app-preference keys below, with typed values:
//
//   { "format": "chiaki-settings-backup", "version": 1,
//     "settings": { "stream_resolution": "720p", ... } }
//
// No host records, pairing keys, account ids or hardware addresses
// are ever written or read: import applies
// allowlisted keys only and ignores everything else, and old-format
// files ("chiaki-settings" v2, which carry host secrets) are
// rejected outright. After a fresh install the console still has to
// be paired again; the UI strings say so.
//
// The allowlist is built from the Preferences key properties rather
// than string literals, so it cannot drift from the keys the app
// actually persists. Every Preferences setting is listed; the
// export/import action keys are not settings and are not included.

private const val BACKUP_FORMAT = "chiaki-settings-backup"
private const val BACKUP_VERSION = 1
private const val LEGACY_FORMAT = "chiaki-settings"
private const val MAX_BACKUP_BYTES = 1024 * 1024

// One allowlisted setting. exportValue is the typed JSON value to
// write (Boolean, Int, String, or null for "auto" bitrate).
// applierFor validates an imported JSON value and, when it is valid,
// returns the action that applies it; null means "ignore this entry"
// (wrong type or unknown enum value). Numeric ranges are clamped by
// the Preferences setters (and again here where noted).
private class BackupEntry(
	val key: String,
	val exportValue: () -> Any?,
	val applierFor: (Any?) -> (() -> Unit)?
)

private fun booleanEntry(key: String, get: () -> Boolean, set: (Boolean) -> Unit) =
	BackupEntry(key, get) { value ->
		(value as? Boolean)?.let { v -> { set(v) } }
	}

private fun <T> enumEntry(key: String, get: () -> String, values: Array<T>, valueOf: (T) -> String, set: (T) -> Unit) =
	BackupEntry(key, get) { value ->
		(value as? String)
			?.let { v -> values.firstOrNull { valueOf(it) == v } }
			?.let { entry -> { set(entry) } }
	}

private fun intEntry(key: String, get: () -> Int, set: (Int) -> Unit) =
	BackupEntry(key, get) { value ->
		// Moshi reads JSON numbers as Double; accept integral ones.
		(value as? Number)
			?.takeIf { it.toDouble() == it.toInt().toDouble() }
			?.let { v -> { set(v.toInt()) } }
	}

private fun backupEntries(preferences: Preferences): List<BackupEntry> = listOf(
	booleanEntry(preferences.discoveryEnabledKey, { preferences.discoveryEnabled }, { preferences.discoveryEnabled = it }),
	booleanEntry(preferences.onScreenControlsEnabledKey, { preferences.onScreenControlsEnabled }, { preferences.onScreenControlsEnabled = it }),
	booleanEntry(preferences.touchpadOnlyEnabledKey, { preferences.touchpadOnlyEnabled }, { preferences.touchpadOnlyEnabled = it }),
	booleanEntry(preferences.rumbleEnabledKey, { preferences.rumbleEnabled }, { preferences.rumbleEnabled = it }),
	booleanEntry(preferences.motionEnabledKey, { preferences.motionEnabled }, { preferences.motionEnabled = it }),
	booleanEntry(preferences.buttonHapticEnabledKey, { preferences.buttonHapticEnabled }, { preferences.buttonHapticEnabled = it }),
	booleanEntry(preferences.logVerboseKey, { preferences.logVerbose }, { preferences.logVerbose = it }),
	booleanEntry(preferences.frameGenerationEnabledKey, { preferences.frameGenerationEnabled }, { preferences.frameGenerationEnabled = it }),
	enumEntry(preferences.frameGenerationModeKey, { preferences.frameGenerationMode.value },
		Preferences.FrameGenerationMode.values(), { it.value }, { preferences.frameGenerationMode = it }),
	// Setter clamps to 15..20 tenths.
	intEntry(preferences.frameGenerationMultiplierTenthsKey, { preferences.frameGenerationMultiplierTenths },
		{ preferences.frameGenerationMultiplierTenths = it }),
	booleanEntry(preferences.swapCrossMoonKey, { preferences.swapCrossMoon }, { preferences.swapCrossMoon = it }),
	enumEntry(preferences.resolutionKey, { preferences.resolution.value },
		Preferences.Resolution.values(), { it.value }, { preferences.resolution = it }),
	enumEntry(preferences.fpsKey, { preferences.fps.value },
		Preferences.FPS.values(), { it.value }, { preferences.fps = it }),
	// Bitrate is nullable (null = Auto). Export null for Auto; import
	// accepts null or 0 as Auto and clamps real values through the
	// Preferences setter (2000..50000).
	BackupEntry(preferences.bitrateKey, { preferences.bitrate }) { value ->
		when
		{
			value == null -> ({ preferences.bitrate = null })
			value is Number && value.toDouble() == value.toInt().toDouble() ->
			{
				val bitrate = value.toInt()
				if(bitrate < 0)
					null
				else
					({ preferences.bitrate = if(bitrate == 0) null else bitrate })
			}
			else -> null
		}
	},
	enumEntry(preferences.codecKey, { preferences.codec.value },
		Preferences.Codec.values(), { it.value }, { preferences.codec = it }),
	booleanEntry(preferences.lowLatencyDecoderEnabledKey, { preferences.lowLatencyDecoderEnabled }, { preferences.lowLatencyDecoderEnabled = it }),
	booleanEntry(preferences.decoderPictureOrderEnabledKey, { preferences.decoderPictureOrderEnabled }, { preferences.decoderPictureOrderEnabled = it }),
	enumEntry(preferences.displayModeKey, { preferences.displayMode.value },
		Preferences.DisplayMode.values(), { it.value }, { preferences.displayMode = it }),
	// Setter clamps to 80..130.
	intEntry(preferences.displayOverscanPercentKey, { preferences.displayOverscanPercent },
		{ preferences.displayOverscanPercent = it }),
	booleanEntry(preferences.statsHudEnabledKey, { preferences.statsHudEnabled }, { preferences.statsHudEnabled = it })
)

fun exportSettingsBackupJson(preferences: Preferences): String
{
	val buffer = Buffer()
	val writer = JsonWriter.of(buffer)
	writer.indent = "  "
	writer.beginObject()
	writer.name("format").value(BACKUP_FORMAT)
	writer.name("version").value(BACKUP_VERSION)
	writer.name("settings").beginObject()
	for(entry in backupEntries(preferences))
	{
		writer.name(entry.key)
		when(val value = entry.exportValue())
		{
			null -> writer.nullValue()
			is Boolean -> writer.value(value)
			is Number -> writer.value(value)
			is String -> writer.value(value)
			else -> writer.nullValue()
		}
	}
	writer.endObject()
	writer.endObject()
	writer.close()
	return buffer.readUtf8()
}

fun exportAndShareSettingsBackup(activity: Activity, scope: CoroutineScope)
{
	val dir = File(activity.cacheDir, "export_settings")
	dir.mkdirs()
	val file = File(dir, "chiaki-settings-backup.json")
	scope.launch {
		try
		{
			val json = exportSettingsBackupJson(Preferences(activity))
			withContext(Dispatchers.IO) {
				file.writeText(json, Charsets.UTF_8)
			}
			val uri = FileProvider.getUriForFile(activity, fileProviderAuthority, file)
			Intent(Intent.ACTION_SEND).also {
				it.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
				it.type = "application/json"
				it.putExtra(Intent.EXTRA_STREAM, uri)
				it.clipData = ClipData.newRawUri("", uri)
				activity.startActivity(Intent.createChooser(it, activity.getString(R.string.action_export_settings)))
			}
		}
		catch(e: Exception)
		{
			Log.w("SettingsBackup", "export failed", e)
		}
	}
}

// Parses and validates a backup, asks for confirmation listing how
// many settings will be applied, then applies allowlisted entries
// only and calls onImported so the settings UI can refresh. Unknown
// or secret-bearing keys are ignored, never applied.
fun importSettingsBackupFromUri(activity: Activity, uri: Uri, onImported: () -> Unit)
{
	fun loadFail(message: String)
	{
		MaterialAlertDialogBuilder(activity)
			.setMessage(message)
			.setPositiveButton(R.string.action_import_failed_ack) { _, _ -> }
			.create()
			.show()
	}

	try
	{
		val bytes = activity.contentResolver.openInputStream(uri)?.use { input ->
			val data = input.readBytes()
			if(data.size > MAX_BACKUP_BYTES)
				throw IOException("File is too large to be a settings backup")
			data
		} ?: throw IOException("Could not open file")

		val root = JsonReader.of(Buffer().write(bytes)).readJsonValue() as? Map<*, *>
			?: throw IOException("Top level is not a JSON object")
		val format = root["format"] as? String
		if(format == LEGACY_FORMAT)
		{
			// Old exports embed console pairing secrets; never import.
			loadFail(activity.getString(R.string.alert_message_import_old_format))
			return
		}
		if(format != BACKUP_FORMAT)
			throw IOException("Value of format is invalid")
		val version = (root["version"] as? Number)?.toInt()
			?: throw IOException("Missing version")
		if(version != BACKUP_VERSION)
			throw IOException("Unsupported backup version: $version")
		val settings = root["settings"] as? Map<*, *>
			?: throw IOException("Missing settings object")

		val preferences = Preferences(activity)
		val entriesByKey = backupEntries(preferences).associateBy { it.key }
		val appliers = mutableListOf<() -> Unit>()
		var ignored = 0
		for((rawKey, value) in settings)
		{
			val entry = (rawKey as? String)?.let { entriesByKey[it] }
			val applier = entry?.applierFor?.invoke(value)
			if(applier == null)
				ignored++
			else
				appliers.add(applier)
		}
		if(appliers.isEmpty())
			throw IOException("No recognised settings in file")

		val message = StringBuilder(
			activity.getString(R.string.alert_message_import_backup, appliers.size))
		if(ignored > 0)
			message.append(activity.getString(R.string.alert_message_import_backup_ignored, ignored))

		MaterialAlertDialogBuilder(activity)
			.setTitle(R.string.alert_title_import)
			.setMessage(message.toString())
			.setNegativeButton(R.string.action_import_cancel) { _, _ -> }
			.setPositiveButton(R.string.action_import_import) { _, _ ->
				appliers.forEach { it() }
				onImported()
			}
			.create()
			.show()
	}
	catch(e: Exception)
	{
		Log.w("SettingsBackup", "import failed", e)
		loadFail(activity.getString(R.string.alert_message_import_failed, e.message ?: ""))
	}
}
