// SPDX-FileCopyrightText: 2026 tobagin
// SPDX-License-Identifier: AGPL-3.0-only

package org.yuzu.yuzu_emu.harbor

import android.app.Activity
import android.content.ClipData
import android.content.Intent
import android.content.res.Configuration
import android.net.Uri
import android.widget.Toast
import android.os.Process
import androidx.drawerlayout.widget.DrawerLayout
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import kotlin.concurrent.thread
import org.yuzu.yuzu_emu.NativeLibrary
import org.yuzu.yuzu_emu.R
import org.yuzu.yuzu_emu.activities.EmulationActivity
import org.yuzu.yuzu_emu.features.settings.model.IntSetting
import org.yuzu.yuzu_emu.features.settings.model.Settings
import org.yuzu.yuzu_emu.model.AppletInfo
import org.yuzu.yuzu_emu.model.Game
import org.yuzu.yuzu_emu.model.MinimalDocumentFile
import org.yuzu.yuzu_emu.utils.FileUtil
import org.yuzu.yuzu_emu.utils.GameHelper
import org.yuzu.yuzu_emu.utils.GameMetadata
import org.yuzu.yuzu_emu.utils.GpuDriverHelper
import org.yuzu.yuzu_emu.features.settings.model.StringSetting
import java.io.File
import org.yuzu.yuzu_emu.utils.InputHandler
import org.yuzu.yuzu_emu.utils.LosslessScalingHelper
import org.yuzu.yuzu_emu.utils.Log
import org.yuzu.yuzu_emu.utils.NativeConfig

/**
 * Console mode (docs/harbor/eden-port/host.md section 3.1): the HOME menu boots straight away with the
 * games registered behind it, and the only host UI is the Harbor menu (Android back, or Plus and Minus
 * together on a controller).
 */
object HarborConsole {
    /** This process boots the console rather than a game from Eden's list. */
    @Volatile
    var active = false
        private set

    /** External launcher game URI for the current session, or null when booting HOME. */
    @Volatile
    var launchGameUri: Uri? = null
        private set

    /** Display title of the directly launched game, or null when booting HOME. */
    @Volatile
    var launchGameTitle: String? = null
        private set

    /**
     * Attaches a temporary read grant for a content:// game URI to `target` so the grant survives
     * the calling activity finishing.
     */
    fun attachLaunchUriPermission(target: Intent, uri: Uri?) {
        if (uri?.scheme == "content") {
            target.clipData = ClipData.newRawUri("game", uri)
            target.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
        }
    }

    /**
     * Registers the library, applies the console preset, connects to OpenPak, and starts either
     * `launchUri` (when opened from an external Android launcher) or the HOME menu in place of `from`.
     */
    fun boot(from: Activity, launchUri: Uri? = null) {
        active = true
        launchGameUri = launchUri
        launchGameTitle = null
        HarborSleep.reset()
        HarborNative.setConsoleMode(true)
        HarborNative.setInitialConsoleDarkTheme(
            from.resources.configuration.uiMode and Configuration.UI_MODE_NIGHT_MASK ==
                Configuration.UI_MODE_NIGHT_YES
        )
        // What Eden's main screen sets up before any game: the multiplayer/network layer.
        NativeLibrary.initMultiplayer()
        thread(name = "HarborBoot") {
            if (HarborSetupBridge.ran) {
                // Keys or firmware changed in this process: the core reads its NAND again with them.
                NativeLibrary.initializeSystem(true)
            }
            HarborNative.applyConsolePreset()
            // The driver loads now, so a selected one that failed stops the boot here, not in HOME,
            // and the console never starts on the phone's own driver in its place.
            val driverProblem = ensureDriver().ifEmpty { HarborNative.checkGpuDriver() }
            if (driverProblem.isNotEmpty()) {
                Log.error("[Harbor] console not started: $driverProblem")
                from.runOnUiThread { showDriverRefusal(from, driverProblem) }
                return@thread
            }
            // The in-game drawer stays shut; the Harbor menu replaces it.
            IntSetting.LOCK_DRAWER.setInt(DrawerLayout.LOCK_MODE_LOCKED_CLOSED)
            IntSetting.RENDERER_SCREEN_LAYOUT.setInt(Settings.EmulationOrientation.SensorLandscape.int)
            NativeConfig.saveGlobalConfig()

            // What qlaunch and ns see as installed: every game, DLC and update under the setup's folders,
            // registered the way Eden's game list does it, without showing the list.
            val games = try {
                GameHelper.getGames().size
            } catch (e: Exception) {
                Log.warning("[Harbor] library scan failed: ${e.message}")
                -1
            }
            val addons = try {
                registerAddons()
            } catch (e: Exception) {
                Log.warning("[Harbor] add-on scan failed: ${e.message}")
                -1
            }

            // When opened from an external launcher, validate and register the requested game before
            // spending time connecting to OpenPak.
            val directGame = if (launchUri != null) {
                val (resolved, errorRes) = resolveExternalGame(launchUri)
                if (resolved == null) {
                    launchGameUri = null
                    launchGameTitle = null
                    Log.error("[Harbor] external game launch rejected: $launchUri")
                    from.runOnUiThread {
                        if (!from.isFinishing) {
                            from.startActivity(
                                HarborStoppedActivity.cannotStart(
                                    from,
                                    from.getString(errorRes ?: R.string.harbor_cannot_open_game)
                                )
                            )
                            @Suppress("DEPRECATION")
                            from.overridePendingTransition(0, 0)
                            from.finish()
                        }
                    }
                    return@thread
                }
                resolved
            } else {
                null
            }

            // OpenPak before HOME or a direct game, with its credentials in the Android Keystore.
            (from as? HarborStartActivity)?.let { start ->
                start.runOnUiThread { start.showStatus(R.string.harbor_connecting) }
            }
            HarborNative.connectOpenPak()
            // The Harbor menu and the mapped Power button, for this console session.
            HarborNative.initMenu()
            // Keys that are not on this phone are never replaced on their own: the user is told, in
            // a line on the console's screen once the console is up.
            val keys = HarborNative.calibrationKeys()
            if (keys == KEYS_NOT_HERE || keys == KEYS_BACKUP_PENDING) {
                Log.warning("[Harbor] the console's keys are not on this phone ($keys); told the user")
                HarborNative.hostNotice(
                    from.getString(
                        if (keys == KEYS_BACKUP_PENDING) R.string.harbor_keys_backup_pending else R.string.harbor_keys_not_here
                    )
                )
            }

            if (directGame != null) {
                launchGameTitle = directGame.title
                Log.info(
                    "[Harbor] direct game boot: $games titles and $addons add-on files registered, " +
                        "launching ${directGame.title} (${directGame.programIdHex})"
                )
                from.runOnUiThread {
                    if (from.isFinishing) {
                        return@runOnUiThread
                    }
                    NativeLibrary.setCurrentAppletId(AppletInfo.Application.appletId)
                    val launchIntent = Intent(from, EmulationActivity::class.java)
                        .putExtra("game", directGame)
                        .addFlags(Intent.FLAG_ACTIVITY_NO_ANIMATION)
                    attachLaunchUriPermission(launchIntent, launchUri)
                    from.startActivity(launchIntent)
                    @Suppress("DEPRECATION")
                    from.overridePendingTransition(0, 0)
                    from.finish()
                }
                return@thread
            }

            val qlaunch = NativeLibrary.getAppletLaunchPath(AppletInfo.QLaunch.entryId)
            Log.info("[Harbor] console boot: $games titles and $addons add-on files registered, HOME menu ${if (qlaunch.isEmpty()) "missing" else "present"}")
            from.runOnUiThread {
                if (qlaunch.isEmpty()) {
                    openSetup(from)
                    return@runOnUiThread
                }
                // RunEmulation resets the applet id when a session ends, so it is set on every boot.
                NativeLibrary.setCurrentAppletId(AppletInfo.QLaunch.appletId)
                val home = Game(title = from.getString(R.string.harbor_home_title), path = qlaunch)
                from.startActivity(
                    Intent(from, EmulationActivity::class.java)
                        .putExtra("game", home)
                        .addFlags(Intent.FLAG_ACTIVITY_NO_ANIMATION)
                )
                @Suppress("DEPRECATION")
                from.overridePendingTransition(0, 0)
                from.finish()
            }
        }
    }

    /**
     * Validates a game URI handed in by an external launcher and registers its filesystem provider
     * entries (plus any readable sibling add-ons). Returns `(game, null)` on success, or
     * `(null, errorStringRes)` when the file cannot be read or is not a bootable Switch game.
     */
    private fun resolveExternalGame(uri: Uri): Pair<Game?, Int?> {
        val path = if (uri.scheme == "file") uri.path.orEmpty() else uri.toString()
        if (path.isEmpty()) {
            return Pair(null, R.string.harbor_cannot_open_game)
        }
        if (uri.scheme == "file" && !File(path).canRead()) {
            return Pair(null, R.string.harbor_cannot_open_game_file_uri)
        }
        runCatching { GameHelper.registerExternalGameContent(uri) }
            .onFailure { Log.warning("[Harbor] external game content registration warning: ${it.message}") }
        if (!GameMetadata.getIsValid(path)) {
            return Pair(null, R.string.harbor_cannot_open_game)
        }
        var title = GameMetadata.getTitle(path)
        if (title.isEmpty()) {
            title = runCatching { FileUtil.getFilename(uri) }.getOrDefault("")
        }
        if (title.isEmpty()) {
            title = uri.lastPathSegment?.substringAfterLast('/').orEmpty()
        }
        val programId = GameMetadata.getProgramId(path)
        val game = Game(
            title = title,
            path = path,
            programId = programId,
            developer = GameMetadata.getDeveloper(path),
            version = GameMetadata.getVersion(path, false),
            isHomebrew = GameMetadata.getIsHomebrew(path)
        )
        return Pair(game, null)
    }

    /**
     * The setup's DLC and update folders are SAF tree URIs, which core's file system cannot walk, so
     * their .nsp/.xci files are registered here, the way Eden's game list registers games (after
     * GameHelper.getGames, which clears the registrations first). Returns how many were registered.
     */
    private fun registerAddons(): Int {
        var count = 0
        fun walk(files: Array<MinimalDocumentFile>, depth: Int) {
            if (depth <= 0) {
                return
            }
            for (file in files) {
                if (file.isDirectory) {
                    walk(FileUtil.listFiles(file.uri), depth - 1)
                } else if (FileUtil.getExtension(file.uri).lowercase() in ADDON_EXTENSIONS) {
                    NativeLibrary.addFileToFilesystemProvider(file.uri.toString())
                    count++
                }
            }
        }
        for (folder in HarborNative.addonFolders().distinct()) {
            val uri = Uri.parse(folder)
            if (folder.isEmpty() || !FileUtil.isTreeUriValid(uri)) {
                Log.warning("[Harbor] an add-on folder is no longer readable; set it again in the setup")
                continue
            }
            walk(FileUtil.listFiles(uri), ADDON_SCAN_DEPTH)
        }
        return count
    }

    private val ADDON_EXTENSIONS = setOf("nsp", "xci")
    private const val ADDON_SCAN_DEPTH = 3

    /**
     * The chosen graphics driver unpacked where Eden loads it from (as Eden's game launch does), so
     * HOME runs with it. Returns its name for the log.
     */
    private fun ensureDriver(): String {
        // Ignore saved choices on devices without a supported custom-driver path.
        if (!GpuDriverHelper.supportsCustomDriverLoading()) {
            if (GpuDriverHelper.installedCustomDriverData.name != null) {
                GpuDriverHelper.installDefaultDriver()
            }
            Log.info("[Harbor] console start: graphics driver the phone's (custom drivers unsupported)")
            return ""
        }
        val path = StringSetting.DRIVER_PATH.getString()
        // A chosen driver whose package is gone is a failure, not the phone's driver.
        if (path.isNotEmpty() && !File(path).exists()) {
            return "The chosen graphics driver (${File(path).name}) is no longer installed."
        }
        val chosen = GpuDriverHelper.customDriverSettingData
        if (GpuDriverHelper.installedCustomDriverData != chosen) {
            if (path.isEmpty() || chosen.name == null) {
                GpuDriverHelper.installDefaultDriver()
            } else if (!GpuDriverHelper.installCustomDriver(File(path))) {
                return "The chosen graphics driver (${chosen.name}) could not be unpacked."
            }
        }
        val installed = GpuDriverHelper.installedCustomDriverData
        Log.info("[Harbor] console start: graphics driver " +
            (installed.name?.let { "$it ${installed.version ?: ""}".trim() } ?: "the phone's"))
        return ""
    }

    /**
     * The selected graphics driver did not load (EmulationSession::CheckGpuDriver, or its package
     * is gone or broken): the console does not boot on the phone's own driver instead. The driver
     * choice opens at once (HarborStoppedActivity): another installed driver that fits, the
     * recommended one downloaded, or the phone's own after a warning, then a restart into it.
     */
    fun showDriverRefusal(from: Activity, problem: String) {
        if (from.isFinishing) {
            return
        }
        Log.error("[Harbor] the graphics driver could not be loaded: $problem")
        from.startActivity(HarborStoppedActivity.driverFailed(from, problem))
        @Suppress("DEPRECATION")
        from.overridePendingTransition(0, 0)
        from.finish()
    }

    /**
     * Opens the setup wizard: directly the first time in a process, else in a new process. Borealis
     * starts once per process, so a process that already drew a Harbor page (the launcher's status)
     * starts the setup in a new one too.
     */
    fun openSetup(from: Activity) {
        if (HarborSetupBridge.ran || HarborScreenActivity.borealisUsed) {
            restartIntoSetup(from)
            return
        }
        from.startActivity(
            Intent(from, HarborSetupActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_NO_ANIMATION)
        )
        @Suppress("DEPRECATION")
        from.overridePendingTransition(0, 0)
        from.finish()
    }

    /**
     * The console stopped on its own (not through the Harbor menu). HOME's power menu: a restart boots
     * the console again through the launcher (library scan, OpenPak, HOME), turning it off closes
     * Harbor; anything else is the "Harbor stopped" screen.
     */
    fun onConsoleStopped(activity: EmulationActivity) {
        // A host failure (the GPU was lost) names itself; read it on every stop so it never
        // outlives this one.
        val hostReason = HarborNative.hostStopReason()
        when (HarborNative.powerRequest()) {
            POWER_REBOOT -> {
                Log.info("[Harbor] the console restarts")
                restartConsole(activity)
            }
            POWER_OFF -> {
                Log.info("[Harbor] the console turned off")
                exitHarbor(activity)
            }
            else -> {
                val defaultReason = if (launchGameUri != null) {
                    R.string.harbor_stop_game_exited
                } else {
                    R.string.harbor_stop_root_exited
                }
                showStopped(
                    activity,
                    hostReason.ifEmpty { activity.getString(defaultReason) }
                )
            }
        }
    }

    /** "Harbor stopped" with `reason` in place of `activity` (the emulation screen). */
    fun showStopped(activity: Activity, reason: String) {
        HarborSleep.reset()
        Log.info("[Harbor] the console stopped: $reason")
        HarborAudioFocus.release()
        // The console is not running: it no longer says it is alive (a restart or "Start again"
        // connects again).
        thread(name = "HarborEndOpenPak") { HarborNative.stopOpenPak() }
        val stoppedIntent = HarborStoppedActivity.stopped(activity, reason)
        attachLaunchUriPermission(stoppedIntent, launchGameUri)
        activity.startActivity(stoppedIntent)
        @Suppress("DEPRECATION")
        activity.overridePendingTransition(0, 0)
        activity.finish()
    }

    private const val OPENPAK_END_WAIT_MS = 6000L
    private const val POWER_OFF = 1
    private const val POWER_REBOOT = 2

    /** Boots the console again through the launcher: library scan, OpenPak, and HOME or the launched game. */
    fun restartConsole(activity: Activity) {
        val restartIntent = Intent(activity, HarborStartActivity::class.java)
            .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_CLEAR_TASK)
            .addFlags(Intent.FLAG_ACTIVITY_NO_ANIMATION)
        launchGameUri?.let { uri ->
            restartIntent.action = Intent.ACTION_VIEW
            restartIntent.data = uri
            attachLaunchUriPermission(restartIntent, uri)
        }
        activity.startActivity(restartIntent)
        activity.finish()
    }

    /** A picked Lossless.dll: installed with the console stopped, as Eden requires, then HOME again. */
    fun installLosslessDll(activity: EmulationActivity, uri: Uri) {
        changeLosslessDll(activity) {
            val result = LosslessScalingHelper.install(uri)
            if (result == LosslessScalingHelper.RESULT_OK) {
                activity.getString(R.string.lossless_scaling_install_success)
            } else {
                activity.getString(R.string.lossless_scaling_install_failed) + ": " +
                    activity.resources.getStringArray(R.array.losslessDllResults)[result]
            }
        }
    }

    /** Lossless.dll cannot change while the renderer uses it: stop, change it off the UI thread, restart. */
    internal fun changeLosslessDll(activity: EmulationActivity, change: () -> String?) {
        activity.harborStop {
            val progress = MaterialAlertDialogBuilder(HarborTheme.dialogContext(activity))
                .setMessage(R.string.lossless_scaling_installing)
                .setCancelable(false)
                .show()
            thread(name = "HarborLossless") {
                val message = try {
                    change()
                } catch (e: Exception) {
                    Log.warning("[Harbor] Lossless.dll change failed: ${e.message}")
                    activity.getString(R.string.lossless_scaling_install_failed)
                }
                activity.runOnUiThread {
                    progress.dismiss()
                    message?.let { Toast.makeText(activity, it, Toast.LENGTH_LONG).show() }
                    restartConsole(activity)
                }
            }
        }
    }

    /**
     * The Harbor menu (Android back, Plus and Minus together, or the on-screen button): drawn by
     * Borealis onto the console's own screen (harbor_setup/menu.h); what it asks for comes back
     * through HarborMenuBridge. Physical input is released first so nothing stays held in the guest.
     */
    fun showMenu(activity: EmulationActivity, trigger: String) {
        if (activity.isFinishing) {
            Log.info("[Harbor] menu asked for by $trigger: the screen is closing")
            return
        }
        if (HarborNative.menuOpen()) {
            // Android back is the menu's own Back; Plus+Minus is handled by the menu itself.
            when (trigger) {
                "Android back" -> HarborNative.menuBack()
                "on-screen button" -> HarborNative.closeMenu()
            }
            return
        }
        Log.info("[Harbor] menu opened by $trigger")
        InputHandler.releaseAll()
        activity.harborResetChord()
        HarborNative.checkControllers()
        HarborNative.openMenu(MENU_PAGE_MENU)
    }

    private const val MENU_PAGE_MENU = 0

    /**
     * The setup finished: the console boots in a fresh process, as at any cold start. The wizard's
     * SDL and Borealis are still winding down in this one, and the core read the NAND before the
     * firmware and keys were installed. The helper process ends this one.
     */
    fun bootAfterSetup(from: Activity) {
        Log.info("[Harbor] the setup finished; starting the console in a new process")
        endOpenPakSession()
        from.startActivity(
            Intent(from, HarborRestartActivity::class.java)
                .putExtra(HarborRestartActivity.EXTRA_PID, Process.myPid())
                .putExtra(HarborRestartActivity.EXTRA_CONSOLE, true)
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_NO_ANIMATION)
        )
    }

    /**
     * Ends this process's OpenPak session before a restart kills it: the heartbeat stops and the
     * server is told the console is gone, so the next process signs in at once instead of being
     * refused as a second live copy of this console for as long as the claim lasts. Bounded, so a
     * server that does not answer never holds the restart.
     */
    fun endOpenPakSession() {
        val ending = thread(name = "HarborEndOpenPak") {
            try {
                HarborNative.stopOpenPak()
            } catch (e: Exception) {
                Log.warning("[Harbor] ending the OpenPak session failed: ${e.message}")
            }
        }
        ending.join(OPENPAK_END_WAIT_MS)
    }

    /**
     * Harbor ends: the OpenPak session is closed, the task removed and the process killed. A process
     * left behind when the last screen goes (cached, "TRIM EMPTY") keeps the emulator's memory and
     * is what Android's low-memory killer reaches first; it is also a console that is no longer on
     * screen, so nothing may stay behind.
     */
    fun exitHarbor(activity: Activity) {
        Log.info("[Harbor] exiting")
        endOpenPakSession()
        activity.finishAndRemoveTask()
        Process.killProcess(Process.myPid())
    }

    /** Harbor in a fresh process, straight back to the console (a new graphics driver loads then). */
    fun restartProcess(from: Activity) {
        Log.info("[Harbor] restarting the process")
        endOpenPakSession()
        from.startActivity(
            Intent(from, HarborRestartActivity::class.java)
                .putExtra(HarborRestartActivity.EXTRA_PID, Process.myPid())
                .putExtra(HarborRestartActivity.EXTRA_CONSOLE, true)
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
        )
        from.finishAffinity()
        Runtime.getRuntime().exit(0)
    }

    /**
     * Starts the setup in a fresh process: Borealis and SDL can run the wizard once per process. A tiny
     * activity in its own process starts the setup after this process is gone.
     */
    fun restartIntoSetup(from: Activity) {
        Log.info("[Harbor] restarting into the setup")
        endOpenPakSession()
        from.startActivity(
            Intent(from, HarborRestartActivity::class.java)
                .putExtra(HarborRestartActivity.EXTRA_PID, Process.myPid())
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
        )
        from.finishAffinity()
        Runtime.getRuntime().exit(0)
    }

    /**
     * The Harbor menu's Show FPS, kept by Harbor itself: off unless chosen there, whatever Eden's
     * own default or saved setting for its performance overlay says.
     */
    var showFps: Boolean
        get() = preferences().getBoolean(PREF_SHOW_FPS, false)
        set(value) = preferences().edit().putBoolean(PREF_SHOW_FPS, value).apply()

    private fun preferences() = org.yuzu.yuzu_emu.YuzuApplication.appContext
        .getSharedPreferences("harbor", android.content.Context.MODE_PRIVATE)

    private const val PREF_SHOW_FPS = "show_fps"

    /** Harbor Settings: the device and its driver on a line under the FPS (off unless chosen). */
    var showDeviceLine: Boolean
        get() = preferences().getBoolean(PREF_DEVICE_LINE, false)
        set(value) = preferences().edit().putBoolean(PREF_DEVICE_LINE, value).apply()

    private const val PREF_DEVICE_LINE = "show_device_line"

    /** The touch controls hidden by the user's choice in the Harbor menu (not by a controller). */
    var padHidden: Boolean
        get() = preferences().getBoolean(PREF_PAD_HIDDEN, false)
        set(value) = preferences().edit().putBoolean(PREF_PAD_HIDDEN, value).apply()

    private const val PREF_PAD_HIDDEN = "pad_hidden"

    /** "Stopping the console…" while the session stops, then `next` (Restart, Set up again). */
    internal fun stopThen(activity: EmulationActivity, next: () -> Unit) {
        // A Borealis status line on the console's screen (the Harbor menu's), as on the desktop.
        HarborNative.menuStatus(activity.getString(R.string.harbor_stopping))
        activity.harborStop { next() }
    }

    // Console backups: the NAND zipped with its device key sealed by a passphrase the user sets.
    // The passphrase lives only in this field between the question and the file picker's answer.
    private var backupPassphrase: String? = null
    private const val MIN_PASSPHRASE = 8
    private const val KEYS_NOT_HERE = 2
    private const val KEYS_BACKUP_PENDING = 3

    private fun askPassphrase(activity: EmulationActivity, message: Int, answer: (String?) -> Unit) {
        val field = android.widget.EditText(activity).apply {
            inputType = android.text.InputType.TYPE_CLASS_TEXT or
                android.text.InputType.TYPE_TEXT_VARIATION_PASSWORD
        }
        val dialog = MaterialAlertDialogBuilder(activity)
            .setMessage(message)
            .setView(field)
            .setPositiveButton(android.R.string.ok) { _, _ -> answer(field.text.toString()) }
            .setNegativeButton(android.R.string.cancel) { _, _ -> answer(null) }
            .setCancelable(false)
            .show()
        HarborPanelInput.attach(dialog)
    }

    private fun tell(activity: Activity, message: String, then: () -> Unit = {}) {
        MaterialAlertDialogBuilder(activity)
            .setMessage(message)
            .setPositiveButton(android.R.string.ok, null)
            .setOnDismissListener { then() }
            .show()
    }

    internal fun askBackupPassphrase(activity: EmulationActivity) {
        askPassphrase(activity, R.string.harbor_backup_passphrase) { first ->
            if (first == null) return@askPassphrase
            if (first.length < MIN_PASSPHRASE) {
                Toast.makeText(activity, R.string.harbor_backup_passphrase_short, Toast.LENGTH_LONG).show()
                return@askPassphrase
            }
            askPassphrase(activity, R.string.harbor_backup_passphrase_again) { second ->
                if (second == null) return@askPassphrase
                if (second != first) {
                    Toast.makeText(activity, R.string.harbor_backup_passphrase_differs, Toast.LENGTH_LONG).show()
                    return@askPassphrase
                }
                backupPassphrase = first
                val stamp = java.text.SimpleDateFormat("yyyyMMdd-HHmm", java.util.Locale.ROOT)
                    .format(java.util.Date())
                activity.harborBackupTarget.launch("harbor-console-$stamp.zip")
            }
        }
    }

    /** The picked file for a backup: console stopped, key sealed, NAND zipped, sealed key removed. */
    fun backUpTo(activity: EmulationActivity, uri: Uri?) {
        val passphrase = backupPassphrase
        backupPassphrase = null
        if (uri == null || passphrase == null) return
        stopThen(activity) {
            val progress = MaterialAlertDialogBuilder(activity)
                .setMessage(R.string.harbor_backup_working)
                .setCancelable(false)
                .show()
            thread(name = "HarborBackup") {
                val ok = try {
                    val nand = File(HarborNative.nandDirectory())
                    HarborNative.sealDeviceKey(passphrase) &&
                        FileUtil.zipFromInternalStorage(
                            nand,
                            nand.absolutePath,
                            java.io.BufferedOutputStream(activity.contentResolver.openOutputStream(uri)),
                            compression = false
                        ) == org.yuzu.yuzu_emu.model.TaskState.Completed
                } catch (e: Exception) {
                    Log.warning("[Harbor] console backup failed: ${e.message}")
                    false
                } finally {
                    HarborNative.removeSealedDeviceKey()
                }
                Log.info("[Harbor] console backup ${if (ok) "written" else "failed"}")
                activity.runOnUiThread {
                    progress.dismiss()
                    tell(activity, activity.getString(if (ok) R.string.harbor_backup_done else R.string.harbor_backup_failed)) {
                        restartConsole(activity)
                    }
                }
            }
        }
    }

    internal fun confirmRestore(activity: EmulationActivity) {
        val dialog = MaterialAlertDialogBuilder(activity)
            .setTitle(R.string.harbor_menu_restore)
            .setMessage(R.string.harbor_restore_confirm)
            .setPositiveButton(android.R.string.ok) { _, _ ->
                activity.harborRestoreSource.launch(arrayOf("application/zip"))
            }
            .setNegativeButton(android.R.string.cancel, null)
            .show()
        HarborPanelInput.attach(dialog)
    }

    /** A picked backup: console stopped, the NAND replaced, then its device key's passphrase. */
    fun restoreFrom(activity: EmulationActivity, uri: Uri) {
        launchGameUri = null
        launchGameTitle = null
        stopThen(activity) {
            val progress = MaterialAlertDialogBuilder(activity)
                .setMessage(R.string.harbor_restore_working)
                .setCancelable(false)
                .show()
            thread(name = "HarborRestore") {
                val failure = try {
                    replaceNand(uri)
                } catch (e: Exception) {
                    Log.warning("[Harbor] console restore failed: ${e.message}")
                    R.string.harbor_restore_failed
                }
                activity.runOnUiThread {
                    progress.dismiss()
                    if (failure != null) {
                        tell(activity, activity.getString(failure)) { restartConsole(activity) }
                    } else {
                        unlockRestoredKey(activity)
                    }
                }
            }
        }
    }

    /** The backup into nand.restore, checked, then swapped in for the NAND. Null when it worked. */
    private fun replaceNand(uri: Uri): Int? {
        val nand = File(HarborNative.nandDirectory())
        val incoming = File(nand.path + ".restore")
        val previous = File(nand.path + ".previous")
        incoming.deleteRecursively()
        incoming.mkdirs()
        FileUtil.unzipToInternalStorage(uri.toString(), incoming)
        if (!File(incoming, "calibration/prodinfo.bin").isFile) {
            incoming.deleteRecursively()
            return R.string.harbor_restore_not_backup
        }
        previous.deleteRecursively()
        if (!nand.renameTo(previous)) {
            incoming.deleteRecursively()
            return R.string.harbor_restore_failed
        }
        if (!incoming.renameTo(nand)) {
            previous.renameTo(nand)
            return R.string.harbor_restore_failed
        }
        previous.deleteRecursively()
        HarborNative.reloadCalibration()
        Log.info("[Harbor] console restored from a backup")
        return null
    }

    private fun unlockRestoredKey(activity: EmulationActivity) {
        if (!HarborNative.deviceKeyRestorePending()) {
            HarborNative.removeSealedDeviceKey()
            tell(activity, activity.getString(R.string.harbor_restore_done)) { restartConsole(activity) }
            return
        }
        askPassphrase(activity, R.string.harbor_restore_passphrase) { passphrase ->
            if (passphrase == null) {
                tell(activity, activity.getString(R.string.harbor_restore_locked)) { restartConsole(activity) }
                return@askPassphrase
            }
            thread(name = "HarborRestoreKey") {
                val result = HarborNative.restoreDeviceKey(passphrase)
                activity.runOnUiThread {
                    when (result) {
                        0 -> tell(activity, activity.getString(R.string.harbor_restore_done)) { restartConsole(activity) }
                        1 -> {
                            Toast.makeText(activity, R.string.harbor_restore_wrong, Toast.LENGTH_LONG).show()
                            unlockRestoredKey(activity)
                        }
                        else -> tell(activity, activity.getString(R.string.harbor_restore_locked)) { restartConsole(activity) }
                    }
                }
            }
        }
    }

    /**
     * The Harbor menu's "Make this a new console" (confirmed there, a Borealis dialog): the console
     * stops, gets a new identity and starts again; the outcome is a line on its screen once HOME
     * is back.
     */
    internal fun makeNewConsole(activity: EmulationActivity) {
        launchGameUri = null
        launchGameTitle = null
        stopThen(activity) {
            thread(name = "HarborNewConsole") {
                val made = HarborNative.makeNewConsole()
                Log.info("[Harbor] new console identity ${if (made) "made" else "not made"}")
                activity.runOnUiThread {
                    HarborNative.hostNotice(
                        activity.getString(if (made) R.string.harbor_new_console_done else R.string.harbor_new_console_failed)
                    )
                    restartConsole(activity)
                }
            }
        }
    }
}
