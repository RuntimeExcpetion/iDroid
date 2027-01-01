// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel

import android.content.Context
import android.content.Intent
import android.os.Handler
import android.os.Looper
import android.os.Process
import android.util.Log
import java.io.Closeable
import java.io.File
import java.io.IOException
import java.io.InterruptedIOException
import java.util.concurrent.ExecutionException
import java.util.concurrent.TimeUnit
import kotlin.concurrent.thread

// What the settings do to a whole system: each asks first, and starts nothing twice.

private var startingSafely = false
private var shuttingDown = false
private var working = false

/** Whether a system is being started, changed or deleted: another of these must wait for it. */
internal val systemBusy get() = startingSafely || working || SystemDeletion.running

/**
 * Does [work] on a system aside, under a [dialog], if it takes long, that stays until it is done;
 * [then] is told what became of it, if this is still open.
 */
internal fun <T> SettingsActivity.work(name: String, dialog: Dialogs.Builder?, work: () -> T, then: (Result<T>) -> Unit) {
    if (startingSafely || working) return
    working = true
    val shown = dialog?.setCancelable(false)?.show()
    thread(name = name) {
        val result = runCatching(work)
        runOnUiThread {
            working = false
            if (isFinishing || isDestroyed) return@runOnUiThread
            shown?.dismiss()
            then(result)
        }
    }
}

/**
 * Makes the app the other device: the one that runs is powered off, and the app opens again as the
 * other, at the guide's firmware step if that one has none yet. Not while a firmware is downloaded
 * or installed: that is the current device's.
 */
internal fun SettingsActivity.switchTo(d: Device) {
    if (DownloadService.running()) return say(R.string.settings_device_busy)
    Dialogs.builder(this).setTitle(getString(R.string.settings_device_switch, d.name))
        .setMessage(
            if (Kernel.companionRunning(this)) getString(R.string.companion_switch)
            else getString(R.string.settings_device_switch_detail, Device.current(this).name),
        )
        .setNegativeButton(android.R.string.cancel, null)
        .setPositiveButton(android.R.string.ok) { _, _ ->
            val app = applicationContext
            thread(name = "switch device") {
                Kernel.switchTo(app, d)
                runOnUiThread {
                    // In a desktop window, a window of its own shape (DesktopWindow.openAs).
                    if (DesktopWindow.openAs(this, d)) finish()
                    else reopen(Intent(app, MainActivity::class.java))
                }
            }
        }.show()
}

/** One start without what may keep iOS from starting (Kernel.safeBoot). */
internal fun SettingsActivity.startSafely() {
    if (systemBusy || busy()) return
    if (Setup.needed(this)) return reopen(Intent(this, SetupActivity::class.java))
    Dialogs.builder(this).setTitle(R.string.safe_start).setMessage(R.string.safe_detail)
        .setNegativeButton(android.R.string.cancel, null)
        .setPositiveButton(android.R.string.ok) { _, _ ->
            if (systemBusy) return@setPositiveButton
            startingSafely = true
            val app = applicationContext
            thread(name = "safe boot") {
                val failure = try {
                    if (Kernel.safeBoot(app) == Kernel.State.RUNNING) null else ""
                } catch (e: Exception) {
                    " " + e.message
                }
                runOnUiThread {
                    startingSafely = false
                    if (isFinishing || isDestroyed) return@runOnUiThread
                    if (failure != null) say(getString(R.string.safe_failed) + failure)
                    else reopen(Intent(this, MainActivity::class.java).setAction(MainActivity.ACTION_MAC_RESTARTED))
                }
            }
        }.show()
}

/** Gives the databases of Keychain and trustd the owners they have on an iPhone, where those got lost. */
internal fun SettingsActivity.repairPermissions() {
    if (systemBusy || busy()) return
    val device = Device.current(this)
    val app = applicationContext
    fun dialog() = Dialogs.builder(this).setTitle(R.string.repair_perms)
    dialog().setMessage(device.words(getString(R.string.repair_perms_confirm_message)))
        .setNegativeButton(android.R.string.cancel, null)
        .setPositiveButton(R.string.repair_perms_action) { _, _ ->
            work("repair-perms", dialog().setMessage(R.string.repair_perms_running), { repair(app, device) }) { result ->
                result.onSuccess { (repaired, skipped) ->
                    dialog().setMessage(when {
                        repaired > 0 && skipped > 0 -> getString(R.string.repair_perms_done_updated_skipped, repaired, skipped)
                        repaired > 0 -> getString(R.string.repair_perms_done_updated, repaired)
                        skipped > 0 -> getString(R.string.repair_perms_done_skipped, skipped)
                        else -> getString(R.string.repair_perms_done_clean)
                    }).setNegativeButton(R.string.repair_perms_later, null)
                        .setPositiveButton(R.string.repair_perms_restart) { _, _ -> reopen(Intent(this, MainActivity::class.java)) }
                        .show()
                }.onFailure {
                    val why = if (it is ExecutionException) it.cause ?: it else it
                    dialog().setMessage(getString(R.string.repair_perms_failed, why.message ?: "$why"))
                        .setPositiveButton(android.R.string.ok, null).show()
                }
            }
        }.show()
}

/** How many files fwprep repaired, and how many it left as they are. */
private fun repair(app: Context, device: Device): Pair<Int, Int> {
    val home = device.home(app)
    val root = File(home, "root")
    val fwprep = File(app.applicationInfo.nativeLibraryDir, "libfwprep.so")
    // Before anything is stopped for it.
    if (!fwprep.exists()) throw IOException("libfwprep.so missing")
    if (!root.isDirectory) throw IOException("root directory missing")
    if (DownloadService.running()) throw IOException(app.getString(R.string.settings_device_busy))
    // On the IPA installer's worker between its tasks, then under the locks of Kernel and
    // WatchActivity: neither Android's unpacking nor an installation in the guest is cut short.
    return Installer.between { Kernel.runOfflineMaintenance(app, device) {
        val process = ProcessBuilder(*Pin.wrap(fwprep.path, "repair-perms", "-root", root.path))
            .redirectError(File(home, "fwprep-perms.log")).start()
        var result = 0 to 0
        var error: String? = null
        var completed = false
        try {
            if (Thread.currentThread().isInterrupted) {
                throw InterruptedIOException("repair-perms interrupted")
            }
            process.inputStream.bufferedReader().useLines { lines ->
                for (line in lines) {
                    if (Thread.currentThread().isInterrupted) {
                        throw InterruptedIOException("repair-perms interrupted")
                    }
                    val words = line.trim().split(' ')
                    when (words[0]) {
                        "repaired" -> result =
                            (words.getOrNull(1)?.toIntOrNull() ?: 0) to (words.getOrNull(3)?.toIntOrNull() ?: 0)  // "repaired N skipped M"
                        "error" -> error = line.substringAfter(' ')
                    }
                }
            }
            val exit = try {
                process.waitFor()
            } catch (e: InterruptedException) {
                Thread.currentThread().interrupt()
                throw e
            }
            completed = true
            if (exit != 0) throw IOException(error ?: "fwprep exited with $exit")
        } finally {
            closeQuietly(process.outputStream)
            closeQuietly(process.inputStream)
            closeQuietly(process.errorStream)
            if (!completed && !reapRepairProcess(process)) {
                Log.w("iDroid", "fwprep repair-perms did not exit after forced termination")
            }
        }
        result
    } }
}

private fun closeQuietly(stream: Closeable?) {
    if (stream == null) return
    try {
        stream.close()
    } catch (_: IOException) {
        // Closing helper pipes during cleanup must not mask the original result or failure.
    }
}

private fun reapRepairProcess(process: java.lang.Process, reapSeconds: Long = 5L): Boolean {
    process.destroyForcibly()
    var interrupted = Thread.interrupted()
    var reaped = false
    val deadline = System.nanoTime() + TimeUnit.SECONDS.toNanos(reapSeconds)
    val maxStep = TimeUnit.MILLISECONDS.toNanos(100)
    try {
        while (true) {
            if (!process.isAlive) {
                reaped = true
                break
            }
            val left = deadline - System.nanoTime()
            if (left <= 0) {
                reaped = !process.isAlive
                break
            }
            try {
                if (process.waitFor(minOf(left, maxStep), TimeUnit.NANOSECONDS)) {
                    reaped = true
                    break
                }
            } catch (_: InterruptedException) {
                interrupted = true
            }
        }
    } finally {
        if (interrupted) Thread.currentThread().interrupt()
    }
    return reaped
}

/** Deletes one of the systems, with its apps and data, to free its storage. */
internal fun SettingsActivity.deleteSystem() {
    if (SystemDeletion.running || busy()) return  // the deletion says when it is done
    val installed = Device.listed().filter { it.installed(this) }
    Dialogs.builder(this).setTitle(R.string.settings_delete_system_choose)
        .setItems(installed.map { it.name }.toTypedArray(), installed.map { "${it.system} ${it.version}" }.toTypedArray()) { _, i ->
            confirmDeletion(installed[i])
        }
        .setNegativeButton(android.R.string.cancel, null).show()
}

private fun SettingsActivity.confirmDeletion(d: Device) {
    val now = d == Device.current(this)
    val after = if (now) "\n\n" + getString(R.string.settings_delete_system_running, d.name) else ""
    Dialogs.danger(Dialogs.builder(this)
        .setTitle(getString(R.string.settings_delete_system_confirm, d.system, d.name))
        .setMessage(getString(R.string.settings_delete_system_confirm_detail, d.name) + after)
        .setNegativeButton(android.R.string.cancel, null)
        .setPositiveButton(R.string.settings_delete_system_delete) { _, _ ->
            if (SystemDeletion.running || busy()) return@setPositiveButton  // begun while this was asked
            SystemDeletion.running = true
            val app = applicationContext
            thread(name = "delete system") {
                val moved = try {
                    // Between the IPA worker's tasks: none is unpacking into this root as it goes,
                    // and the ones after leave it alone.
                    Installer.between { Kernel.deleteSystem(app, d) }
                } catch (e: Exception) {
                    Log.e("iDroid", "cannot delete the system of ${d.name}", e)
                    false
                }
                runOnUiThread {
                    // This device went through the guide's steps before the firmware already. A root
                    // that could not be moved is still there to boot, as after a switch.
                    if (now) reopen(
                        if (d.installed(app)) Intent(app, MainActivity::class.java)
                        else Intent(app, SetupActivity::class.java).putExtra(SetupActivity.FIRMWARE_STEP, true),
                    ) else changed()
                    SystemDeletion.finish(app, if (moved) null else app.getString(R.string.settings_delete_system_failed))
                }
            }
        }.show())
}

/** Stops every system that runs and closes the app, so that Android has all of its memory back. */
internal fun SettingsActivity.shutDownAll() {
    if (shuttingDown) return
    if (DownloadService.running()) return say(R.string.settings_device_busy)
    Dialogs.danger(Dialogs.builder(this).setTitle(R.string.settings_shutdown_all_confirm)
        .setMessage(R.string.settings_shutdown_all_confirm_detail)
        .setNegativeButton(android.R.string.cancel, null)
        .setPositiveButton(R.string.settings_shutdown_all_action) { _, _ ->
            if (shuttingDown) return@setPositiveButton
            shuttingDown = true
            LocationLink.stop(this)
            thread(name = "shutdown-all") {
                Kernel.shutdownAll(this)
                runOnUiThread {
                    MainActivity.closeTask()
                    if (!isFinishing && !isDestroyed) finishAndRemoveTask()
                    // Android may keep the process without its tasks: it ends once they are gone.
                    Handler(Looper.getMainLooper()).postDelayed({ Process.killProcess(Process.myPid()) }, 300)
                }
            }
        }.show())
}
