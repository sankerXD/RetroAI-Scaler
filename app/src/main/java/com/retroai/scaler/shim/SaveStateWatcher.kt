package com.retroai.scaler.shim

import android.os.FileObserver
import android.util.Log
import java.io.File

/**
 * Notices when the player saves or loads a state, by watching the state files.
 *
 * The obvious signal was `retro_serialize`, and it is the wrong one. RetroArch
 * calls it for rewind as well, and rewind is not a rare setting: with
 * `rewind_enable=true` and `rewind_granularity=3` the core is serialised every
 * three frames, about twenty times a second, for as long as the game runs.
 *
 * That cannot be separated from a keypress by RATE, which is what the first
 * two attempts tried. A threshold long enough to swallow a 50ms stream also
 * swallows the press, and a sliding window never reopens at all - measured on
 * device, a real save left no trace, and the only calls that got through were
 * the first serialise after RetroArch paused, arriving 50ms after it regained
 * focus and up to sixteen seconds after the save they were taken for.
 *
 * So the discriminator is not timing but the disk. REWIND NEVER WRITES A STATE
 * FILE; a save writes one and a load reads one. Any touch of a `.state` file
 * is therefore a deliberate act, with no stream to filter out - and the
 * filename carries the slot number, which the libretro API never had.
 *
 * Save and load are not told apart on purpose. Both mean RetroArch is about to
 * put a message on screen, which is all the caller needs to know.
 */
class SaveStateWatcher(private val onStateTouched: (String) -> Unit) {

    private var observer: FileObserver? = null

    /** Starts watching, if a state directory can be found. Returns whether it did. */
    fun start(): Boolean {
        val dir = STATE_DIRS.map(::File).firstOrNull { it.isDirectory }
        if (dir == null) {
            Log.i(TAG, "no state directory found; leaving the shim's own event as the signal")
            return false
        }
        return try {
            // CLOSE_WRITE for a save, OPEN for a load. OPEN also fires on the
            // way to a write, so a save raises both - harmless, because the
            // two arm the same deadline rather than accumulating.
            val obs = object : FileObserver(dir, CLOSE_WRITE or OPEN) {
                override fun onEvent(event: Int, path: String?) {
                    val name = path ?: return
                    if (!STATE_FILE.containsMatchIn(name)) return
                    onStateTouched(name)
                }
            }
            obs.startWatching()
            observer = obs
            Log.i(TAG, "watching $dir for save states")
            true
        } catch (t: Throwable) {
            Log.w(TAG, "could not watch the state directory", t)
            false
        }
    }

    fun stop() {
        try {
            observer?.stopWatching()
        } catch (t: Throwable) {
            Log.w(TAG, "stopping the state watcher", t)
        }
        observer = null
    }

    companion object {
        private const val TAG = "RetroAI_StateWatch"

        /** The same roots [com.retroai.scaler.detector.RetroArchConfigManager] probes. */
        private val STATE_DIRS = listOf(
            "/storage/emulated/0/RetroArch/states",
            "/storage/emulated/0/RetroArch64/states",
            "/sdcard/RetroArch/states"
        )

        /**
         * `.state` is slot 0, `.state1` and up are the numbered slots.
         * Deliberately anchored at the end so the thumbnail RetroArch writes
         * beside it - `.state.png` - does not match and fire a second time.
         */
        private val STATE_FILE = Regex("""\.state\d*$""")
    }
}
