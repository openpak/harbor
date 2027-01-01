// SPDX-FileCopyrightText: 2026 tobagin
// SPDX-License-Identifier: AGPL-3.0-only

package org.yuzu.yuzu_emu.harbor

import android.content.Intent
import android.net.Uri
import android.os.Bundle
import android.os.SystemClock
import kotlin.concurrent.thread
import org.yuzu.yuzu_emu.NativeLibrary
import org.yuzu.yuzu_emu.R
import org.yuzu.yuzu_emu.activities.EmulationActivity
import org.yuzu.yuzu_emu.utils.Log

/**
 * Harbor's launcher (docs/harbor/eden-port/host.md section 3.1): a console that is ready boots its
 * HOME menu (or a game requested via an ACTION_VIEW / content URI intent from an external Android
 * launcher); one that is not opens the setup. Eden's own onboarding and game list are never shown.
 */
class HarborStartActivity : HarborScreenActivity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        val launchUri = extractGameUri(intent)
        // Opened while the console runs: return to it unless a launcher asked for a different game.
        if (HarborConsole.active && (NativeLibrary.isRunning() || NativeLibrary.isPaused())) {
            val sameGame = launchUri != null && launchUri == HarborConsole.launchGameUri
            if (launchUri == null || sameGame) {
                if (EmulationActivity.liveScreens == 0) {
                    // Android closed the console's screen while the console kept running: a new screen
                    // has no game to show ("No bootable game present!"), so start over in a fresh process.
                    Log.info("[Harbor] start: the console runs without its screen; restarting")
                    HarborConsole.restartProcess(this)
                    finish()
                    return
                }
                Log.info("[Harbor] start: the console is running; returning to it")
                startActivity(
                    Intent(this, EmulationActivity::class.java)
                        .addFlags(Intent.FLAG_ACTIVITY_REORDER_TO_FRONT or Intent.FLAG_ACTIVITY_NO_ANIMATION)
                )
                finish()
                return
            }
            Log.info("[Harbor] start: stopping active session to launch external game")
            showPage(KIND_STATUS, getString(R.string.harbor_stopping))
            HarborNative.initialize()
            stopRunningSessionThen {
                if (!isFinishing) {
                    beginStart(launchUri)
                }
            }
            return
        }
        beginStart(launchUri)
    }

    private fun stopRunningSessionThen(after: () -> Unit) {
        val activeEmulation = EmulationActivity.activeInstance
        if (activeEmulation != null && !activeEmulation.isFinishing) {
            activeEmulation.harborStop {
                activeEmulation.finish()
                runOnUiThread { after() }
            }
            return
        }
        NativeLibrary.stopEmulation()
        thread(name = "HarborStopWait") {
            val deadline = SystemClock.uptimeMillis() + STOP_WAIT_MS
            while ((NativeLibrary.isRunning() || NativeLibrary.isPaused()) &&
                SystemClock.uptimeMillis() < deadline
            ) {
                SystemClock.sleep(25)
            }
            runOnUiThread { after() }
        }
    }

    private fun beginStart(launchUri: Uri?) {
        // "Starting…" as a Borealis page (HarborScreenActivity), in the console's theme like the
        // setup and the stopped screen, so nothing flashes between screens.
        showPage(KIND_STATUS, getString(R.string.harbor_starting))

        HarborNative.initialize()
        val afterSetup = intent.getBooleanExtra(EXTRA_AFTER_SETUP, false)
        // Crash reports: asked once, or last time's report offered, before the console boots.
        HarborCrashReports.onLaunch(this) { thread(name = "HarborStart") {
            val check = HarborNative.checkConsole()
            val ready = check.isEmpty()
            Log.info("[Harbor] start: ready=$ready afterSetup=$afterSetup externalGame=${launchUri != null}")
            runOnUiThread {
                if (isFinishing) {
                    return@runOnUiThread
                }
                when {
                    ready -> HarborConsole.boot(this, launchUri)
                    check == "setup" -> HarborConsole.openSetup(this)
                    else -> {
                        // The check itself failed: "Harbor cannot start" with its message.
                        startActivity(HarborStoppedActivity.cannotStart(this, check))
                        finish()
                    }
                }
            }
        } }
    }

    /** A one-line state while the console gets ready (the boot connection to OpenPak). */
    fun showStatus(text: Int) {
        showPage(KIND_STATUS, getString(text))
    }

    /** The status page has nothing to choose; Back leaves Harbor while it gets ready. */
    override fun onHostAction(action: String, argument: String) {
        if (action == "back") {
            HarborConsole.exitHarbor(this)
        }
    }

    companion object {
        const val EXTRA_AFTER_SETUP = "harborAfterSetup"
        private const val STOP_WAIT_MS = 8000L

        /** Extracts a game URI from an external launcher intent (data or ClipData). */
        internal fun extractGameUri(intent: Intent?): Uri? {
            if (intent == null) {
                return null
            }
            val candidate = intent.data ?: intent.clipData?.takeIf { it.itemCount > 0 }?.getItemAt(0)?.uri
            return candidate?.takeIf { it.scheme == "content" || it.scheme == "file" }
        }
    }
}
