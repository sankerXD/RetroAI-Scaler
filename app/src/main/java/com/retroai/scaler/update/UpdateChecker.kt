package com.retroai.scaler.update

import android.content.Context
import android.content.pm.PackageManager
import org.json.JSONObject
import java.net.HttpURLConnection
import java.net.URL
import java.util.concurrent.Executors

/**
 * Asks GitHub whether there is a newer release than the installed build.
 *
 * Deliberately the whole of it: one request, no library, no background service,
 * no periodic poll. The player presses a button and gets an answer. An
 * updater that phones home on its own would need a policy for when, a way to
 * turn it off, and a reason to be trusted with either - none of which this app
 * has any use for.
 */
object UpdateChecker {

    private const val API =
        "https://api.github.com/repos/sankerXD/RetroAI-Scaler/releases/latest"
    private const val RELEASES = "https://github.com/sankerXD/RetroAI-Scaler/releases"

    /** What the check found. Every case is something the UI has to say out loud. */
    sealed class Result {
        /** A newer release exists. [url] is its page, for the browser. */
        data class Available(val version: String, val url: String) : Result()
        data class UpToDate(val version: String) : Result()
        /** Reached GitHub, could not make sense of the answer, or no network. */
        data class Failed(val reason: String) : Result()
    }

    private val io = Executors.newSingleThreadExecutor { r ->
        Thread(r, "UpdateCheck").apply { isDaemon = true }
    }

    fun installedVersion(context: Context): String = try {
        context.packageManager.getPackageInfo(context.packageName, 0).versionName ?: "?"
    } catch (e: PackageManager.NameNotFoundException) {
        "?"
    }

    fun releasesUrl(): String = RELEASES

    /**
     * Runs the check off the main thread and delivers the result back on it.
     *
     * [onResult] is posted to the caller's thread via [android.os.Handler] by
     * the caller - this object stays free of Android UI types so it can be
     * exercised without a device.
     */
    fun check(context: Context, onResult: (Result) -> Unit) {
        val installed = installedVersion(context)
        io.execute {
            onResult(runCatching { fetch(installed) }
                .getOrElse { Result.Failed(it.javaClass.simpleName) })
        }
    }

    private fun fetch(installed: String): Result {
        val conn = (URL(API).openConnection() as HttpURLConnection).apply {
            requestMethod = "GET"
            // GitHub rejects requests with no agent, and asks for this Accept
            // header so a future API version cannot change the reply shape
            // underneath us.
            setRequestProperty("User-Agent", "RetroAI-Scaler")
            setRequestProperty("Accept", "application/vnd.github+json")
            connectTimeout = 8000
            readTimeout = 8000
        }
        try {
            if (conn.responseCode != 200) {
                return Result.Failed("HTTP ${conn.responseCode}")
            }
            val body = conn.inputStream.bufferedReader().use { it.readText() }
            val json = JSONObject(body)
            val tag = json.optString("tag_name").ifBlank {
                return Result.Failed("no tag_name")
            }
            val url = json.optString("html_url").ifBlank { RELEASES }
            return if (isNewer(tag, installed)) Result.Available(tag.trimStart('v'), url)
                   else Result.UpToDate(installed)
        } finally {
            conn.disconnect()
        }
    }

    /**
     * Numeric, component by component - "1.10" is newer than "1.9".
     *
     * A string compare gets that backwards, and it is exactly the comparison
     * that would be right for long enough to ship and wrong at the tenth
     * release. Anything unparseable makes this answer "not newer": telling
     * somebody an update exists when it does not is worse than staying quiet,
     * because the only way they can check is to go and look.
     */
    internal fun isNewer(remoteTag: String, installed: String): Boolean {
        val remote = parts(remoteTag) ?: return false
        val local = parts(installed) ?: return false
        for (i in 0 until maxOf(remote.size, local.size)) {
            val r = remote.getOrElse(i) { 0 }
            val l = local.getOrElse(i) { 0 }
            if (r != l) return r > l
        }
        return false
    }

    private fun parts(v: String): List<Int>? {
        val cleaned = v.trim().removePrefix("v").removePrefix("V")
        // Stop at the first non-version suffix ("1.2-beta3" -> 1.2).
        val core = cleaned.takeWhile { it.isDigit() || it == '.' }
        if (core.isEmpty()) return null
        return core.split('.').mapNotNull { it.toIntOrNull() }.ifEmpty { null }
    }
}
