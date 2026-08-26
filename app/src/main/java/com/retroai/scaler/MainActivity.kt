package com.retroai.scaler

import android.app.Activity
import android.content.Context
import android.content.Intent
import android.media.projection.MediaProjectionManager
import android.net.Uri
import android.os.Bundle
import android.os.Environment
import android.transition.AutoTransition
import android.transition.TransitionManager
import android.util.DisplayMetrics
import android.view.View
import android.view.ViewGroup
import android.animation.TimeInterpolator
import android.widget.ScrollView
import java.io.File
import java.io.IOException
import kotlin.math.ceil
import android.provider.Settings
import android.widget.Button
import android.widget.ImageView
import android.widget.TextView
import android.util.Log
import android.widget.Toast
import androidx.activity.result.contract.ActivityResultContracts
import androidx.appcompat.app.AlertDialog
import androidx.appcompat.app.AppCompatActivity
import androidx.core.content.ContextCompat
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.WindowInsetsControllerCompat
import com.retroai.scaler.detector.ForegroundAppMonitor
import com.retroai.scaler.detector.HardwareCoreNotice
import com.retroai.scaler.detector.PegasusConfigManager
import com.retroai.scaler.detector.RetroArchBackupManager
import com.retroai.scaler.detector.RetroArchConfigManager
import com.retroai.scaler.detector.TargetAppPreference
import com.retroai.scaler.ui.AppLanguage
import com.retroai.scaler.ui.ConsoleType
import com.retroai.scaler.ui.consoleForCore
import com.retroai.scaler.ui.LocaleHelper
import com.retroai.scaler.ui.ProfilePreference
import com.retroai.scaler.service.OverlayService
import com.retroai.scaler.shim.ShimFrameService
import com.retroai.scaler.ui.EdgeGlowView
import com.retroai.scaler.ui.StatusPulseView
import com.retroai.scaler.update.UpdateChecker

class MainActivity : AppCompatActivity() {

    companion object {
        private const val TAG = "MainActivity"
        private const val SHIM_ASSET = "shim/vbam_shim_libretro_android.so"

        /** Which app version last wrote the staged core - see stageShimCore. */
        private const val KEY_STAGED_VERSION = "staged_shim_version"

        /**
         * How many frames the two on-screen movements are cut into.
         *
         * Small on purpose. design.md §6 asks for frame-stepped motion with no
         * easing, and the number of frames is what separates "stepped" from
         * "smooth, with judder": six is coarse enough to read as deliberate,
         * where twelve just looks like a dropped frame.
         */
        private const val ENTRANCE_STEPS = 6
        private const val FOLD_STEPS = 5
    }

    private lateinit var tvStatusText: TextView
    private lateinit var tvDeviceInfo: TextView
    private lateinit var btnToggleService: Button
    private lateinit var btnGrantOverlay: Button
    private lateinit var btnGrantUsage: Button
    private lateinit var btnGrantStorage: Button
    private lateinit var tvTargetApp: TextView
    private lateinit var tvConsole: TextView
    private lateinit var tvOutputPlan: TextView
    private lateinit var btnPickConsole: Button
    private lateinit var btnPickTargetApp: Button

    // Settings card
    private lateinit var rowLanguage: View
    private lateinit var tvLanguageValue: TextView
    private lateinit var rowUpdate: View
    private lateinit var tvUpdateStatus: TextView
    private lateinit var tvUpdateAction: TextView

    private lateinit var edgeGlow: EdgeGlowView

    // Hero
    private lateinit var statusPulse: StatusPulseView
    private lateinit var tvStatusHint: TextView
    private lateinit var tvVersionPill: TextView
    /** Drained along with the rest of the page when the engine is stopped. */
    private lateinit var imgLogoMark: ImageView

    /**
     * Every surface that goes flat when the engine is off.
     *
     * design.md 1e desaturates the WHOLE screen so the orange CTA is the only
     * live thing on it, and draining only the words does not do that: a column
     * of cards still carrying full-contrast ink borders and hard shadows is a
     * column of cards still asserting they are raised, which is most of the
     * page's weight left switched on under a headline saying it is off.
     */
    private val drainableCards = intArrayOf(
        R.id.cardSetup, R.id.cardSpecial, R.id.cardConsole,
        R.id.cardPermissions, R.id.cardSettings
    )

    /** Guards against a second check while one is in flight. */
    private var updateCheckRunning = false

    // Shim frame link (gate 3). Developer tooling until gate 4 makes it the
    // ordinary frame source.
    private lateinit var btnShimProbe: Button
    private lateinit var btnShimDump: Button
    private lateinit var btnShimStart: Button

    private lateinit var btnShimCapture: Button
    private lateinit var cardPermissions: View
    private lateinit var cardSetup: View
    private lateinit var cardSpecial: View
    private lateinit var rowSetupButtons: View
    private lateinit var tvSpecialMode: TextView

    /** Filled in by syncLaunchFiles, read by the status line. */
    @Volatile private var shimCoreCount = 0
    @Volatile private var shimConvertedCount = 0

    /** Whether the last onResume already had storage access - see [onResume]. */
    private var storageAccessSeen = false

    /** Set while the permission chaperone is walking through what is missing. */
    private var permissionFlowActive = false

    /** Whether that walk was started by the start button, and should end in one. */
    private var startAfterPermissionFlow = false

    private var permissionDialog: AlertDialog? = null

    private val scanLock = Any()
    private var scanInFlight = false

    /** Size of the staged shim, once this process has written it. */
    @Volatile private var stagedShimSize = 0L

    /**
     * Serialises staging. The resume path and the setup button can both run it
     * at once, and they share one .part file - interleave those two and the
     * winner renames a copy the loser is still writing into.
     */
    private val shimStageLock = Any()

    /**
     * Whether any RetroArch override still carries our marker. Polled off the
     * main thread because it walks a few hundred files on external storage, and
     * kept here so the UI never does that walk itself.
     */
    @Volatile private var retroArchConfigIsOurs = false
    private var lastPreselectedCore: String? = null
    private lateinit var tvShimProbe: TextView

    private val foregroundMonitor by lazy { ForegroundAppMonitor(this) }

    private val isServiceRunning: Boolean
        get() = OverlayService.isRunning

    private val screenCaptureLauncher = registerForActivityResult(
        ActivityResultContracts.StartActivityForResult()
    ) { result ->
        if (result.resultCode == Activity.RESULT_OK && result.data != null) {
            startOverlayService(result.resultCode, result.data!!)
            showRestartGameNotice()
        } else {
            Toast.makeText(this, R.string.toast_no_capture_permission, Toast.LENGTH_SHORT).show()
        }
    }

    /**
     * Applies the stored language before any resource is resolved.
     *
     * Following the SYSTEM language needs nothing here - Android already picks
     * values-zh/ or falls back to values/. This exists for the override, and
     * has to be attachBaseContext rather than anything later: by onCreate the
     * theme and the layout have already been resolved against the old locale.
     */
    override fun attachBaseContext(newBase: Context) {
        super.attachBaseContext(LocaleHelper.wrap(newBase))
    }

    /**
     * Hides the status bar on this screen.
     *
     * The strip of notification icons sat above a page whose whole design is
     * one panel filling the display, and it belonged to neither - a row of
     * other apps' business across the top of this one.
     *
     * What this CANNOT do is block the notification shade. Only a privileged
     * app can, and no combination of window flags has ever been a substitute:
     * TRANSIENT_BARS is the strongest an ordinary app gets, and it means a
     * swipe from the top edge brings the bar back for a few seconds rather
     * than opening the shade outright. Saying otherwise here would be
     * promising something the platform does not sell.
     *
     * Re-applied on every focus gain because the system restores the bars
     * whenever anything takes focus away - a dialog, the shade itself, a
     * permission prompt - and without this the strip comes back for good the
     * first time the player grants anything.
     */
    private fun hideStatusBar() {
        WindowCompat.setDecorFitsSystemWindows(window, false)
        WindowInsetsControllerCompat(window, window.decorView).apply {
            hide(WindowInsetsCompat.Type.statusBars())
            systemBarsBehavior =
                WindowInsetsControllerCompat.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
        }
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus) hideStatusBar()
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        hideStatusBar()
        setContentView(R.layout.activity_main)

        initViews()
        checkHardwareCapabilities()
        updatePermissionButtons()
        healLeftoverRetroArchConfig()
        // Recorded before the first onResume, so the transition check there
        // does not immediately repeat the scan this line starts.
        storageAccessSeen = RetroArchConfigManager.hasAllFilesAccess()
        syncLaunchFiles()

        // Ask on the first launch that still needs something, every launch,
        // until there is nothing left to ask for. Someone who quit half way
        // through resumes at the one they stopped at; someone who turned a
        // permission back off in Settings is asked for that one again.
        if (firstMissingPermission() != null) beginPermissionFlow(startWhenDone = false)
    }

    override fun onDestroy() {
        permissionDialog?.dismiss()
        permissionDialog = null
        super.onDestroy()
    }

    /**
     * Puts RetroArch's config back if a previous session did not get to.
     *
     * The service restores on stop, but it cannot always run: ending the
     * projection - which is what quitting the emulator does - lets the system
     * kill a mediaProjection foreground service outright, and nothing runs
     * after that. RetroArch is then left drawing its viewport into a corner,
     * which reads as "RetroArch is broken".
     *
     * Opening this app is exactly what someone does next, so heal here too. It
     * is only ever a no-op or a repair: the restore touches nothing but files
     * carrying our own marker line.
     */
    private fun healLeftoverRetroArchConfig() {
        Thread {
            try {
                /*
                 * Never while a session is live.
                 *
                 * A running capture session has RetroArch's viewport written
                 * ON PURPOSE - that is the session. Healing it here undoes the
                 * thing that is currently working, and the player sees
                 * "restored a leftover config" pop up for no reason they can
                 * connect to anything, which is exactly what was reported after
                 * switching to this app from a running PlayStation session. The
                 * only reason it looked harmless is that RetroArch had already
                 * read the override and does not read it again.
                 *
                 * Direct mode never writes those keys, so skipping costs
                 * nothing there either; and a service that IS running has
                 * already healed any leftovers at its own start.
                 */
                if (OverlayService.isRunning) {
                    Log.i(TAG, "enhancement is running - not healing its own config")
                    return@Thread
                }
                val manager = RetroArchConfigManager(applicationContext)
                retroArchConfigIsOurs = manager.hasModifiedFiles()
                if (!retroArchConfigIsOurs) return@Thread
                val result = manager.restoreFromLatestBackup()
                retroArchConfigIsOurs = manager.hasModifiedFiles()
                Log.i(TAG, "healed leftover RetroArch config: ${result.message}")
                runOnUiThread {
                    // A failure gets said out loud too. This heal running,
                    // reporting nothing, and leaving the viewport in place is
                    // precisely how RetroArch stayed stuck in its corner while
                    // every screen in this app claimed to be clean.
                    Toast.makeText(
                        this,
                        if (result.ok) getString(R.string.toast_restored_stale_config)
                        else result.message,
                        Toast.LENGTH_LONG
                    ).show()
                }
            } catch (e: Exception) {
                Log.w(TAG, "healing leftover config failed", e)
            }
        }.apply { name = "ConfigHeal"; isDaemon = true }.start()
    }

    private fun initViews() {
        tvStatusText = findViewById(R.id.tvStatusText)
        tvDeviceInfo = findViewById(R.id.tvDeviceInfo)
        btnToggleService = findViewById(R.id.btnToggleService)
        btnGrantOverlay = findViewById(R.id.btnGrantOverlay)
        btnGrantUsage = findViewById(R.id.btnGrantUsage)
        btnGrantStorage = findViewById(R.id.btnGrantStorage)

        btnGrantStorage.setOnClickListener {
            grantFromCard(Perm.STORAGE, R.string.toast_all_files_ready)
        }
        tvTargetApp = findViewById(R.id.tvTargetApp)
        btnPickTargetApp = findViewById(R.id.btnPickTargetApp)

        btnGrantUsage.setOnClickListener {
            grantFromCard(Perm.USAGE, R.string.toast_usage_ready)
        }

        btnPickTargetApp.setOnClickListener { showTargetAppPicker() }

        rowLanguage = findViewById(R.id.rowLanguage)
        tvLanguageValue = findViewById(R.id.tvLanguageValue)
        rowLanguage.setOnClickListener { showLanguagePicker() }

        rowUpdate = findViewById(R.id.rowUpdate)
        tvUpdateStatus = findViewById(R.id.tvUpdateStatus)
        tvUpdateAction = findViewById(R.id.tvUpdateAction)
        tvUpdateStatus.text =
            getString(R.string.settings_version_installed, UpdateChecker.installedVersion(this))
        rowUpdate.setOnClickListener { checkForUpdate() }

        edgeGlow = findViewById(R.id.edgeGlow)
        statusPulse = findViewById(R.id.statusPulse)
        tvStatusHint = findViewById(R.id.tvStatusHint)
        tvVersionPill = findViewById(R.id.tvVersionPill)
        imgLogoMark = findViewById(R.id.imgLogoMark)
        tvVersionPill.text =
            getString(R.string.version_pill, UpdateChecker.installedVersion(this))
        updateLanguageLabel()

        tvConsole = findViewById(R.id.tvConsole)
        tvOutputPlan = findViewById(R.id.tvOutputPlan)
        btnPickConsole = findViewById(R.id.btnPickConsole)
        btnPickConsole.setOnClickListener { showConsolePicker() }

        btnGrantOverlay.setOnClickListener {
            grantFromCard(Perm.OVERLAY, R.string.toast_overlay_ready)
        }

        btnToggleService.setOnClickListener {
            // Played on the press, not on the service's state change. Both
            // paths take a moment - a bind and a pipeline bring-up one way, a
            // teardown the other - and feedback that waits for them to finish
            // is feedback for something the player has already stopped
            // wondering about.
            if (isServiceRunning) {
                edgeGlow.play(EdgeGlowView.Mode.STOP)
                stopOverlayService()
            } else {
                /*
                 * Gated here, not only inside requestStartPipeline.
                 *
                 * Someone who has just installed the app can reach this button
                 * without ever touching the permission card - it is the largest
                 * thing on the screen and it says "start". Someone who turned a
                 * permission back off afterwards reaches it with the card
                 * already hidden, because the card hides itself once all three
                 * were granted. Both land here, and both get walked through
                 * whatever is actually missing before anything starts.
                 */
                if (firstMissingPermission() != null) {
                    beginPermissionFlow(startWhenDone = true)
                    return@setOnClickListener
                }
                edgeGlow.play(EdgeGlowView.Mode.START)
                requestStartPipeline()
            }
            // The state poll runs once a second, which is fine for a service
            // that stopped itself somewhere else but far too slow right after a
            // press: the band would finish while the label still said the
            // opposite. Two nudges land inside the animation.
            btnToggleService.postDelayed({ updateServiceStateUi() }, 300L)
            btnToggleService.postDelayed({ updateServiceStateUi() }, 900L)
        }

        // Hidden by default: direct mode reads the resolution out of the
        // frames. It comes back when screen capture is on the table, because
        // that route computes RetroArch's viewport from the declared console
        // and cannot work without one - see updateShimProbeUi.
        // Never shown. The console is worked out from the core name, for the
        // capture route as well - see preselectConsoleFromCore - so a picker
        // would only be one more thing on screen that nobody needs to touch.
        findViewById<View>(R.id.cardConsole).visibility = View.GONE
        cardPermissions = findViewById(R.id.cardPermissions)
        cardSetup = findViewById(R.id.cardSetup)

        rowSetupButtons = findViewById(R.id.rowSetupButtons)
        btnShimProbe = findViewById(R.id.btnShimProbe)
        btnShimDump = findViewById(R.id.btnShimDump)
        btnShimStart = findViewById(R.id.btnShimStart)
        tvShimProbe = findViewById(R.id.tvShimProbe)
        btnShimProbe.setOnClickListener { showSetupGuide(coreOnly = true) }
        btnShimStart.setOnClickListener { applyLaunchFiles() }
        btnShimDump.setOnClickListener { confirmRestoreLaunchFiles() }
        cardSpecial = findViewById(R.id.cardSpecial)
        tvSpecialMode = findViewById(R.id.tvSpecialMode)
        btnShimCapture = findViewById(R.id.btnShimCapture)
        btnShimCapture.setOnClickListener { requestStartCapturePipeline() }

        // After the first layout, so the cards have their final visibility -
        // most of them hide themselves once setup is done, and animating a
        // card that is about to become GONE leaves a gap that slides.
        wireCardFolding()
        findViewById<ScrollView>(R.id.scrollContent).post { animateContentIn() }
    }

    /** The service can stop itself while this Activity stays resumed (floating
     *  menu, notification, watchdog), so poll instead of relying on onResume. */
    private val stateRefreshRunnable = object : Runnable {
        override fun run() {
            updateServiceStateUi()
            updateShimProbeUi()
            btnToggleService.postDelayed(this, 1000)
        }
    }

    /**
     * The one-time setup, or just its RetroArch half.
     *
     * [coreOnly] is the "1 · Install the core" button, which is the same
     * instructions minus the step that comes after them - there is no reason
     * for the two to drift, and someone re-reading the first half should see
     * the same words they saw the first time.
     */
    private fun showSetupGuide(coreOnly: Boolean = false) {
        // Staged BEFORE the dialog, not alongside it.
        //
        // These instructions name a path and tell someone to go and pick that
        // file in another app. Kicking the copy off on a parallel thread and
        // showing the words immediately meant the words could be false - and
        // when the copy failed outright the only trace was one Log.w line,
        // leaving a dialog pointing confidently at a file that was never
        // written. That is exactly how this presented: "the core is not in the
        // cores directory".
        Thread {
            val staged = stageShimCore()
            runOnUiThread {
                if (isFinishing) return@runOnUiThread
                val retroArch = getString(R.string.shim_guide_retroarch, shimCoreFile.absolutePath)
                AlertDialog.Builder(this)
                    .setTitle(
                        if (coreOnly) R.string.shim_guide_core_title else R.string.shim_guide_title
                    )
                    .setMessage(
                        when {
                            !staged -> getString(R.string.shim_stage_failed, shimCoreFile.absolutePath)
                            coreOnly -> retroArch
                            else -> retroArch + "\n\n" + getString(R.string.shim_guide_launcher)
                        }
                    )
                    .setPositiveButton(R.string.shim_guide_start) { _, _ ->
                        if (staged) openRetroArch() else openAllFilesAccessSettings()
                    }
                    .setNegativeButton(R.string.btn_cancel, null)
                    .show()
            }
        }.apply { name = "ShimStage"; isDaemon = true }.start()
    }

    /** Where the setup instructions say the core will be. */
    private val shimCoreFile: File
        get() = File(
            Environment.getExternalStorageDirectory(),
            "RetroAIScaler/cores/vbam_shim_libretro_android.so"
        )

    /**
     * Writes the shim out of the APK to where RetroArch's core installer can
     * reach it. Returns whether the file is now there and complete.
     *
     * Call it from anywhere, as often as you like: it is a no-op once the
     * staged copy matches the asset. It used to happen only as a side effect of
     * raising the setup dialog, which is why a fresh install could sit there
     * with an empty cores directory - see [maybeStageShimCore].
     */
    private fun stageShimCore(): Boolean = synchronized(shimStageLock) {
        val target = shimCoreFile
        // The size of a copy this method itself made, so the fast path costs
        // one stat. Deliberately NOT AssetManager.openFd: that throws for a
        // compressed asset, and whether a .so under assets/ is stored or
        // deflated is an AGP packaging default, not something this code should
        // depend on. It is stored today; if that ever flipped, keying the
        // check off openFd would turn setup into "the core could not be
        // written" forever, on every device.
        /*
         * An APK update MUST overwrite the staged copy.
         *
         * The core the player installs into RetroArch is this file, so a
         * staged copy left over from the previous version means they install
         * the previous shim - and every fix in the new one is silently absent,
         * on a build that reports itself as up to date. Nothing about that
         * looks like a failure from either side.
         *
         * Today the size cache lives in a field that resets with the process,
         * so the first stage after any launch rewrites the file whatever it
         * held. That is the correct behaviour arrived at by accident: persist
         * this cache as an "optimisation" - the obvious next change, since it
         * saves a 109KB copy per launch - and a same-sized shim from a new APK
         * would be skipped. The version check states the requirement so it
         * survives that edit, rather than relying on where the field happens
         * to live.
         */
        val version = packageManager.getPackageInfo(packageName, 0).longVersionCode
        val prefs = getSharedPreferences("ui_state", MODE_PRIVATE)
        val stagedFor = prefs.getLong(KEY_STAGED_VERSION, -1L)
        if (stagedFor != version) {
            Log.i(TAG, "app version changed ($stagedFor -> $version); re-staging the core")
            stagedShimSize = 0L
            prefs.edit().putLong(KEY_STAGED_VERSION, version).apply()
        }

        val known = stagedShimSize
        if (known > 0L && target.isFile && target.length() == known) return true
        return runCatching {
            target.parentFile?.mkdirs()
            // Through a temporary file: RetroArch's installer is pointed at
            // this path by name, and a half-written core is worse than a
            // missing one - it installs and then fails to load.
            val tmp = File(target.parentFile, "${target.name}.part")
            val written = assets.open(SHIM_ASSET).use { input ->
                tmp.outputStream().use { input.copyTo(it) }
            }
            if (tmp.length() != written) {
                tmp.delete()
                throw IOException("staged ${tmp.length()} bytes, wrote $written")
            }
            if (!(tmp.renameTo(target) || (target.delete() && tmp.renameTo(target)))) {
                tmp.delete()
                throw IOException("could not move the staged core into place")
            }
            stagedShimSize = written
            Log.i(TAG, "staged the shim core ($written bytes) at ${target.absolutePath}")
            true
        }.getOrElse {
            Log.w(TAG, "could not stage the shim core at ${target.absolutePath}", it)
            false
        }
    }

    /**
     * Puts the core on disk as soon as the app is allowed to write it.
     *
     * Driven from onResume rather than from setup, because the permission that
     * gates it is granted in Settings - the app is not even in the foreground
     * at the moment it becomes possible. Cheap after the first success: it
     * compares one file length.
     */
    private fun maybeStageShimCore() {
        if (!RetroArchConfigManager.hasAllFilesAccess()) return
        Thread { stageShimCore() }.apply { name = "ShimStage"; isDaemon = true }.start()
    }

    private fun openAllFilesAccessSettings() {
        runCatching { startActivity(RetroArchConfigManager.allFilesAccessIntent(this)) }
    }

    /**
     * Opens the emulator, because the next three steps are all inside it.
     *
     * Whichever app is the enhancement target, rather than a hardcoded package:
     * the same person may be running a differently-packaged RetroArch, and it
     * is already the one thing this app is pointed at.
     */
    private fun openRetroArch() {
        val pkg = TargetAppPreference.get(this) ?: foregroundMonitor.detectRetroArch()
        val intent = pkg?.let { packageManager.getLaunchIntentForPackage(it) }
        if (intent == null) {
            Toast.makeText(this, R.string.target_app_not_found, Toast.LENGTH_LONG).show()
            return
        }
        startActivity(intent)
    }

    /**
     * Says that the frontend has to be reloaded, at the moment it becomes true.
     *
     * The frontend most people here run is a fork of Pegasus that replaced
     * "rescan at every startup" with a static scan, to save five seconds of
     * startup. Nothing we write under Roms takes effect until it is told to
     * look again, and restarting it is not enough - the scan is persisted.
     *
     * Without this the app would quietly rewrite launch entries, report every
     * console as set up, and the player would launch a game and get no
     * enhancement at all with nothing anywhere saying why. That exact failure
     * cost a day of debugging on this side; it must not be shipped pointing at
     * the player.
     *
     * Shown when something actually changed, which after the first run is
     * never - so this is twice in the life of an install, not a nag.
     */
    private fun showReloadNotice() {
        AlertDialog.Builder(this)
            .setTitle(R.string.reload_notice_title)
            .setMessage(getString(R.string.reload_notice_body))
            .setPositiveButton(R.string.shim_guide_ok, null)
            .show()
    }

    /**
     * Picks the console from the core name, for the capture route.
     *
     * The shim connects and reports which core it is proxying even when that
     * core renders on the GPU and sends no frames at all - so the console is
     * known without a single pixel arriving, and the player does not have to
     * work out that swanstation means PlayStation.
     *
     * Only ever a preselection: the picker is right there, and a core that maps
     * to nothing leaves whatever was chosen before.
     */
    private fun preselectConsoleFromCore() {
        // The static dies with the process and this button can be pressed much
        // later, so the name is persisted alongside the flag that put the
        // button on screen in the first place.
        val core = ShimFrameService.coreFile
            ?: HardwareCoreNotice.coreFile()
            ?: return
        if (core == lastPreselectedCore) return
        lastPreselectedCore = core
        val console = consoleForCore(core) ?: return
        if (console == ProfilePreference.currentConsole(this)) return
        ProfilePreference.setConsole(this, console)
        Log.i(TAG, "capture fallback: $core is ${console.name}, preselected it")
        updateConsoleLabel()
    }

    private fun confirmRestoreLaunchFiles() {
        AlertDialog.Builder(this)
            .setTitle(R.string.shim_restore)
            .setMessage(getString(R.string.shim_guide_body_restore))
            .setPositiveButton(R.string.btn_confirm) { _, _ -> restoreLaunchFiles() }
            .setNegativeButton(R.string.btn_cancel, null)
            .show()
    }

    /** The link runs on its own threads, so the only way this Activity learns
     *  anything about it is to look. */
    private fun updateShimProbeUi() {
        /*
         * The special-mode card exists exactly as long as the situation does.
         *
         * Screen recording is not a mode to choose between, it is the answer to
         * one thing: a core that renders on the GPU, which the direct frame
         * source cannot see into. So it gets its own card rather than a fourth
         * button in the setup row, and that card is absent until such a core is
         * actually met - and gone again the moment the session for it ends or
         * the app is restarted (see HardwareCoreNotice).
         */
        // Sticky for the session once raised: the shim only reports it while a
        // game is running, so clearing it the moment RetroArch closes would
        // erase the message before the player is back here to read it.
        findViewById<View>(R.id.tvStaleCore).visibility =
            if (ShimFrameService.staleCoreInstalled) View.VISIBLE else View.GONE

        val needsCapture = HardwareCoreNotice.pending()
        cardSpecial.visibility = if (needsCapture) View.VISIBLE else View.GONE
        if (needsCapture) {
            preselectConsoleFromCore()
            // Name the platform. "Some core renders on the GPU" is a fact about
            // our implementation; "PlayStation cannot be read directly" is a
            // fact about the thing they were just playing.
            val console = (ShimFrameService.coreFile ?: HardwareCoreNotice.coreFile())
                ?.let { consoleForCore(it) }
            tvSpecialMode.text = if (console != null) {
                getString(R.string.special_mode_desc_console, console.label(this))
            } else {
                getString(R.string.special_mode_desc)
            }
        }

        /*
         * Setup is a thing you do once, so it stops being a thing you look at.
         *
         * Everything on this screen was a control the whole time, which read as
         * a box of switches rather than something to play with. Once the
         * launcher is pointed at the shim there is nothing here to press again
         * - only a line saying so, and the way back out.
         */
        val done = shimConvertedCount > 0
        rowSetupButtons.visibility = if (done) View.GONE else View.VISIBLE
        btnShimProbe.visibility = if (done) View.GONE else View.VISIBLE
        btnShimStart.visibility = if (done) View.GONE else View.VISIBLE

        val converted = shimConvertedCount
        val total = shimCoreCount
        /*
         * Undo is also the only way back for RetroArch's own config, so it must
         * not go dead while there is still something to undo.
         *
         * It used to be enabled purely on "some launch entry points at the
         * shim". Undo those once and the button greys out - and if a capture
         * session had left a viewport override behind, the last control that
         * could take it off was now unpressable, on a screen that no longer has
         * a "restore RetroArch config" button at all. We can fix that from a
         * shell; a player would reinstall everything and still have RetroArch
         * drawing into a corner.
         */
        btnShimDump.isEnabled = converted > 0 || retroArchConfigIsOurs
        tvShimProbe.text = when {
            total == 0 -> getString(R.string.shim_link_idle)
            converted == 0 -> getString(R.string.shim_status_none)
            else -> getString(R.string.shim_status, converted, total)
        }
    }

    override fun onResume() {
        super.onResume()
        updatePermissionButtons()
        maybeStageShimCore()
        // Each permission is granted in a Settings screen, so coming back here
        // is how the flow finds out it worked.
        advancePermissionFlow()
        /*
         * Rescan when storage access appears, not just in onCreate.
         *
         * On a fresh install nothing on external storage is readable yet, so
         * the onCreate scan finds no launch files, takes its early exit, and
         * never reaches the "nothing is set up" guide. Granting the permission
         * happens in Settings - by the time it is granted this Activity has
         * long since run onCreate, so without this the first run that could
         * have set anything up is the one run that says nothing at all.
         */
        val storage = RetroArchConfigManager.hasAllFilesAccess()
        if (storage && !storageAccessSeen) syncLaunchFiles()
        storageAccessSeen = storage
        btnToggleService.removeCallbacks(stateRefreshRunnable)
        btnToggleService.post(stateRefreshRunnable)
    }

    override fun onPause() {
        super.onPause()
        btnToggleService.removeCallbacks(stateRefreshRunnable)
    }

    /**
     * The three permissions, in the order the first run asks for them.
     *
     * The order matters only in that it is FIXED. The flow always resumes at
     * the first one still missing, so "carry on from where it stopped" is
     * derived from what the system reports rather than from a stored step
     * counter - which means closing the app half way through, and revoking one
     * of them in Settings a week later, are the same code path. There is no
     * progress state to get out of step with reality, because there is no
     * progress state.
     */
    private enum class Perm { OVERLAY, USAGE, STORAGE }

    private fun isGranted(p: Perm): Boolean = when (p) {
        Perm.OVERLAY -> Settings.canDrawOverlays(this)
        Perm.USAGE -> ForegroundAppMonitor.hasUsageAccess(this)
        Perm.STORAGE -> RetroArchConfigManager.hasAllFilesAccess()
    }

    private fun firstMissingPermission(): Perm? = Perm.values().firstOrNull { !isGranted(it) }

    private fun permissionIntent(p: Perm): Intent = when (p) {
        Perm.OVERLAY -> Intent(
            Settings.ACTION_MANAGE_OVERLAY_PERMISSION,
            Uri.parse("package:$packageName")
        )
        Perm.USAGE -> ForegroundAppMonitor.usageAccessSettingsIntent()
        Perm.STORAGE -> RetroArchConfigManager.allFilesAccessIntent(this)
    }

    private fun permissionTitle(p: Perm): Int = when (p) {
        Perm.OVERLAY -> R.string.permission_overlay_title
        Perm.USAGE -> R.string.permission_usage_title
        Perm.STORAGE -> R.string.permission_storage_title
    }

    private fun permissionDesc(p: Perm): Int = when (p) {
        Perm.OVERLAY -> R.string.permission_overlay_desc
        Perm.USAGE -> R.string.permission_usage_desc
        Perm.STORAGE -> R.string.permission_storage_desc
    }

    /**
     * Walks someone through the three permissions, one screen at a time.
     *
     * None of these is a runtime permission dialog - every one of them is a
     * separate Settings activity, so the app loses the foreground for each and
     * comes back through onResume. That is what drives the flow: each return
     * re-asks "what is still missing" and either presents the next one or ends.
     */
    private fun beginPermissionFlow(startWhenDone: Boolean) {
        startAfterPermissionFlow = startWhenDone
        permissionFlowActive = true
        advancePermissionFlow()
    }

    private fun advancePermissionFlow() {
        if (!permissionFlowActive || isFinishing) return
        val next = firstMissingPermission()
        if (next == null) {
            permissionFlowActive = false
            permissionDialog?.dismiss()
            permissionDialog = null
            updatePermissionButtons()
            // Now that external storage is readable, the scan can finally see
            // the launch files - and this is the first moment it can. Without
            // this, the run that completes the permissions is a run that never
            // offers the core setup that comes next.
            maybeStageShimCore()
            syncLaunchFiles()
            /*
             * Granting the last permission does NOT start the engine, even
             * when the walk was opened by pressing start.
             *
             * Permissions are only the first of two setup stages: the core
             * still has to be installed in RetroArch, and someone who has just
             * finished the permission walk has by definition not done that yet
             * - so an engine that starts itself here starts against a RetroArch
             * that cannot feed it. Worse, it starts something they did not ask
             * for a second time; the press that opened this walk was answered
             * by the walk. The setup guide the scan above raises is what should
             * be in front of them now.
             */
            startAfterPermissionFlow = false
            Toast.makeText(this, R.string.perm_flow_ready, Toast.LENGTH_SHORT).show()
            return
        }
        // Returning from Settings fires onResume while the previous dialog is
        // already gone (the positive button dismisses it), so this only guards
        // against a second resume arriving before anything was pressed.
        if (permissionDialog?.isShowing == true) return

        val body = buildString {
            if (startAfterPermissionFlow) {
                append(getString(R.string.perm_flow_needed_to_start))
                append("\n\n")
            }
            append(getString(permissionDesc(next)))
            append("\n\n")
            append(getString(R.string.perm_flow_step, next.ordinal + 1, Perm.values().size))
        }
        permissionDialog = AlertDialog.Builder(this)
            .setTitle(permissionTitle(next))
            .setMessage(body)
            .setPositiveButton(R.string.perm_flow_go) { _, _ -> openPermissionSettings(next) }
            // An explicit way out. It stops the chaperone for this session
            // only: it returns on the next launch, and immediately if the
            // start button is pressed.
            .setNegativeButton(R.string.perm_flow_later) { _, _ -> abandonPermissionFlow() }
            .setOnCancelListener { abandonPermissionFlow() }
            .show()
    }

    /**
     * A row of the permission card. Opens the one that was pressed rather than
     * jumping to the first gap - the press said which - but joins the walk, so
     * coming back carries on to whatever is still missing instead of returning
     * to a card with two more buttons and nothing saying which is next.
     */
    private fun grantFromCard(p: Perm, alreadyGranted: Int) {
        if (isGranted(p)) {
            Toast.makeText(this, alreadyGranted, Toast.LENGTH_SHORT).show()
            return
        }
        permissionFlowActive = true
        startAfterPermissionFlow = false
        openPermissionSettings(p)
    }

    private fun abandonPermissionFlow() {
        permissionFlowActive = false
        startAfterPermissionFlow = false
    }

    private fun openPermissionSettings(p: Perm) {
        // The two list-style screens drop you in front of a long list with
        // nothing indicating which row is ours.
        when (p) {
            Perm.OVERLAY -> null
            Perm.USAGE -> R.string.toast_find_in_list
            Perm.STORAGE -> R.string.toast_open_all_files_switch
        }?.let { Toast.makeText(this, it, Toast.LENGTH_LONG).show() }

        runCatching { startActivity(permissionIntent(p)) }.onFailure {
            Log.w(TAG, "no settings activity for $p", it)
            Toast.makeText(this, R.string.perm_flow_no_settings, Toast.LENGTH_LONG).show()
            abandonPermissionFlow()
        }
    }

    private fun updatePermissionButtons() {
        val hasOverlay = Settings.canDrawOverlays(this)
        btnGrantOverlay.setText(if (hasOverlay) R.string.btn_granted else R.string.btn_grant)
        btnGrantOverlay.isEnabled = !hasOverlay

        val hasUsage = ForegroundAppMonitor.hasUsageAccess(this)
        btnGrantUsage.setText(if (hasUsage) R.string.btn_granted else R.string.btn_grant)
        btnGrantUsage.isEnabled = !hasUsage

        val hasStorage = RetroArchConfigManager.hasAllFilesAccess()
        btnGrantStorage.setText(if (hasStorage) R.string.btn_granted else R.string.btn_grant)
        btnGrantStorage.isEnabled = !hasStorage

        /*
         * Once all three are granted there is nothing to grant, and three rows
         * of "Granted ✓" are just three rows. They come back the moment one is
         * revoked, which is the only time they say anything.
         */
        cardPermissions.visibility =
            if (hasOverlay && hasUsage && hasStorage) View.GONE else View.VISIBLE

        updateTargetAppLabel()
        updateConsoleLabel()
    }

    /**
     * The platform is chosen here rather than only in the floating menu: the
     * service writes RetroArch's config the moment enhancement starts, and it
     * needs to know which core to configure before any menu has been opened.
     */
    /**
     * Steps the cards in, once, on the first layout.
     *
     * Once, and only on first layout: the state refresh runs on a one-second
     * timer, and an entrance animation hung off it would leave the screen
     * breathing at the reader forever. It also has to be driven from the
     * scroll content's own children rather than a list of ids, or the next
     * card added to the layout silently misses it.
     *
     * WHOLE STEPS, AND NO FADE. This used to glide up under a decelerate curve
     * while fading from transparent, which is the house style of every other
     * Android app and the exact opposite of design.md §6 - nothing here eases,
     * and nothing here changes opacity. Six positions with hard jumps between
     * them is what a machine with no blending hardware could actually have
     * done.
     */
    private fun animateContentIn() {
        val column = findViewById<ScrollView>(R.id.scrollContent)
            .getChildAt(0) as? ViewGroup ?: return
        val travel = 8f * resources.displayMetrics.density * ENTRANCE_STEPS
        for (i in 0 until column.childCount) {
            val card = column.getChildAt(i)
            if (card.visibility != View.VISIBLE) continue
            card.translationY = travel
            card.animate()
                .translationY(0f)
                .setStartDelay(60L * i)
                .setDuration(240L)
                .setInterpolator(SteppedInterpolator(ENTRANCE_STEPS))
                .start()
        }
    }

    /**
     * Quantises a 0..1 animation to [steps] discrete values.
     *
     * `ceil` rather than `floor` so the last step lands exactly on 1 - a
     * floored version stops one step short and leaves every card permanently
     * offset by its own step size, which is the kind of bug that looks like a
     * layout mistake rather than an animation one.
     */
    private class SteppedInterpolator(private val steps: Int) : TimeInterpolator {
        override fun getInterpolation(input: Float): Float =
            ceil(input * steps) / steps
    }

    private fun updateLanguageLabel() {
        tvLanguageValue.text = LocaleHelper.labelOf(this, LocaleHelper.stored(this))
    }

    /**
     * Asks GitHub for the latest release and offers the browser if it is newer.
     *
     * No automatic download and no install: this app is not privileged to
     * install packages, and asking for that permission so a settings row can
     * save one tap would be a poor trade. The browser is where an APK download
     * belongs, where the player can see what they are getting.
     */
    private fun checkForUpdate() {
        if (updateCheckRunning) return
        updateCheckRunning = true
        tvUpdateStatus.text = getString(R.string.settings_checking)
        tvUpdateAction.text = getString(R.string.settings_checking)
        UpdateChecker.check(this) { result ->
            // The check runs on its own thread; everything below touches views.
            runOnUiThread {
                updateCheckRunning = false
                tvUpdateAction.text = getString(R.string.settings_check_now)
                when (result) {
                    is UpdateChecker.Result.Available -> {
                        tvUpdateStatus.text =
                            getString(R.string.settings_update_found, result.version)
                        tvUpdateStatus.setTextColor(
                            ContextCompat.getColor(this, R.color.accent_green)
                        )
                        showUpdateDialog(result)
                    }
                    is UpdateChecker.Result.UpToDate -> {
                        tvUpdateStatus.text =
                            getString(R.string.settings_up_to_date, result.version)
                        tvUpdateStatus.setTextColor(
                            ContextCompat.getColor(this, R.color.text_label)
                        )
                    }
                    is UpdateChecker.Result.Failed -> {
                        tvUpdateStatus.text =
                            getString(R.string.settings_update_failed, result.reason)
                        tvUpdateStatus.setTextColor(
                            ContextCompat.getColor(this, R.color.accent_orange)
                        )
                    }
                }
            }
        }
    }

    private fun showUpdateDialog(found: UpdateChecker.Result.Available) {
        AlertDialog.Builder(this)
            .setTitle(R.string.dialog_update_title)
            .setMessage(
                getString(
                    R.string.dialog_update_message,
                    UpdateChecker.installedVersion(this),
                    found.version
                )
            )
            .setPositiveButton(R.string.dialog_update_open) { _, _ ->
                val intent = Intent(Intent.ACTION_VIEW, Uri.parse(found.url))
                    .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
                // A handheld with no browser installed is unusual but not
                // impossible, and an uncaught ActivityNotFoundException here
                // would take the whole screen down over a settings row.
                runCatching { startActivity(intent) }.onFailure {
                    Toast.makeText(this, UpdateChecker.releasesUrl(), Toast.LENGTH_LONG).show()
                }
            }
            .setNegativeButton(R.string.btn_cancel, null)
            .show()
    }

    /**
     * Recreates the Activity so the new language is applied through
     * attachBaseContext.
     *
     * The running service is NOT restarted: the floating menu inflates its
     * views once when the service starts, so its strings are fixed for that
     * session. Tearing the pipeline down to change a label would cost the user
     * their capture window and their RetroArch config write, which is a far
     * worse trade than one line of text - so say so instead of doing it.
     */
    private fun showLanguagePicker() {
        val options = AppLanguage.values()
        val labels = options.map { LocaleHelper.labelOf(this, it) }.toTypedArray()
        AlertDialog.Builder(this)
            .setTitle(R.string.dialog_pick_language_title)
            .setItems(labels) { _, which ->
                if (options[which] == LocaleHelper.stored(this)) return@setItems
                LocaleHelper.store(this, options[which])
                if (isServiceRunning) {
                    Toast.makeText(
                        this,
                        R.string.toast_language_restart_service,
                        Toast.LENGTH_LONG
                    ).show()
                }
                recreate()
            }
            .setNegativeButton(R.string.btn_cancel, null)
            .show()
    }

    private fun showConsolePicker() {
        // Switching while enhancement runs does not work and never did, which
        // was not visible from here.
        //
        // The console is read once when the service starts: OverlayService
        // loads the profile in applyConfigOnStart, and FloatingBallManager
        // snapshots it in its constructor. Nothing notifies a running service
        // that this key changed. So the renderer keeps inferring at the old
        // console's native resolution, RetroArch keeps the viewport written for
        // the old console - which is what showed up as "RA comes up black
        // after switching" - and the floating menu keeps offering the old
        // console's settings.
        //
        // Rather than build half a hot-switch, refuse: enhancement has to stop,
        // and stopping it is also what restores RetroArch's config. Note that
        // force-stopping the app instead KILLS that restore mid-way (it runs on
        // a non-daemon thread at service stop, AGENT.md 2), which leaves the
        // previous console's viewport in place and is the other half of the
        // same black screen.
        if (isServiceRunning) {
            AlertDialog.Builder(this)
                .setTitle(R.string.dialog_stop_first_title)
                .setMessage(R.string.dialog_stop_first_message)
                .setPositiveButton(R.string.dialog_stop_and_pick) { _, _ ->
                    stopOverlayService()
                    updateServiceStateUi()
                    showConsoleList()
                }
                .setNegativeButton(R.string.btn_cancel, null)
                .show()
            return
        }
        showConsoleList()
    }

    private fun showConsoleList() {
        val consoles = ConsoleType.values()
        val labels = consoles
            .map { getString(R.string.console_picker_item, it.label(this), it.nativeWidth, it.nativeHeight) }
            .toTypedArray()
        AlertDialog.Builder(this)
            .setTitle(R.string.dialog_pick_console_title)
            .setItems(labels) { _, which ->
                // Only the console key changes; that console's own saved
                // settings are then loaded as-is.
                ProfilePreference.setConsole(this, consoles[which])
                updateConsoleLabel()
            }
            .setNegativeButton(R.string.btn_cancel, null)
            .show()
    }

    private fun updateConsoleLabel() {
        val profile = ProfilePreference.load(this)
        tvConsole.text = getString(
            R.string.console_picker_item,
            profile.console.label(this), profile.console.nativeWidth, profile.console.nativeHeight
        )

        val metrics = android.util.DisplayMetrics()
        @Suppress("DEPRECATION")
        windowManager.defaultDisplay.getRealMetrics(metrics)
        val out = profile.getOutputRect(metrics.widthPixels, metrics.heightPixels)
        val k = profile.getOutputScale(metrics.widthPixels, metrics.heightPixels)
        val src = profile.getPlannedSourceRect(metrics.widthPixels, metrics.heightPixels)
        tvOutputPlan.text = getString(
            R.string.console_plan,
            src.width(), src.height(), profile.sourceCorner.label(this),
            out.width(), out.height(), k
        )
    }

    private fun updateTargetAppLabel() {
        val stored = TargetAppPreference.get(this)
        val detected = stored ?: foregroundMonitor.detectRetroArch()
        tvTargetApp.text = if (detected == null) {
            getString(R.string.target_app_not_found)
        } else {
            val suffix = if (stored == null) getString(R.string.target_app_auto_suffix) else ""
            getString(R.string.target_app_label, foregroundMonitor.labelFor(detected), suffix)
        }
    }

    /**
     * The overlay follows exactly one app. Defaults to RetroArch but any
     * emulator works, so let the user pick.
     */
    private fun showTargetAppPicker() {
        val apps = foregroundMonitor.launchableApps()
        if (apps.isEmpty()) {
            Toast.makeText(this, R.string.toast_no_apps, Toast.LENGTH_SHORT).show()
            return
        }
        val labels = apps.map { "${it.label}\n${it.packageName}" }.toTypedArray()
        AlertDialog.Builder(this)
            .setTitle(R.string.dialog_pick_app_title)
            .setItems(labels) { _, which ->
                TargetAppPreference.set(this, apps[which].packageName)
                updateTargetAppLabel()
                if (isServiceRunning) {
                    Toast.makeText(this, R.string.toast_restart_to_apply, Toast.LENGTH_LONG).show()
                }
            }
            .setNegativeButton(R.string.btn_cancel, null)
            .show()
    }

    /** The service can stop itself (watchdog, notification, menu), so the
     *  button must be driven by the service's real state, not a local flag. */
    private fun updateServiceStateUi() {
        if (isServiceRunning) {
            // RUNNING: the accent is spent on the state, so the button does
            // not get it. design.md §2 allows exactly one orange element per
            // screen, and on this screen the answer to "is it on" outranks the
            // control that turns it off - which should not be inviting a press
            // anyway.
            tvStatusText.text = getString(R.string.status_service_running)
            tvStatusText.setTextColor(ContextCompat.getColor(this, R.color.px_primary))
            tvStatusHint.setText(R.string.status_hint_running)
            tvStatusHint.setTextColor(ContextCompat.getColor(this, R.color.px_body))
            tvDeviceInfo.setTextColor(ContextCompat.getColor(this, R.color.px_body_mid))
            imgLogoMark.setImageResource(R.drawable.ic_logo_mark)
            setPageDrained(false)
            btnToggleService.text = getString(R.string.btn_stop_service)
            btnToggleService.setBackgroundResource(R.drawable.bg_btn_secondary)
        } else {
            // STOPPED: the whole screen drains and the orange moves to the
            // button, which is now the only live thing on it. The mark and the
            // hardware line go with it - a full-contrast logo above a page
            // that has gone quiet reads as the app still running.
            tvStatusText.text = getString(R.string.status_service_stopped)
            tvStatusText.setTextColor(ContextCompat.getColor(this, R.color.px_ink))
            tvStatusHint.setText(R.string.status_hint_stopped)
            tvStatusHint.setTextColor(ContextCompat.getColor(this, R.color.px_body_mid))
            tvDeviceInfo.setTextColor(ContextCompat.getColor(this, R.color.px_mute))
            imgLogoMark.setImageResource(R.drawable.ic_logo_mark_muted)
            setPageDrained(true)
            btnToggleService.text = getString(R.string.btn_start_service)
            btnToggleService.setBackgroundResource(R.drawable.bg_btn_primary)
        }
        btnToggleService.setTextColor(ContextCompat.getColor(this, R.color.px_canvas))
        statusPulse.active = isServiceRunning
    }

    /**
     * Swaps every card and the header rule between the full-contrast set and
     * the flat one.
     *
     * Backgrounds only - no alpha on the cards themselves. Fading them would
     * take the text down with them and leave a page that is hard to read
     * rather than one that is quiet, and design.md has no partial alpha in it
     * anyway: "drained" here means a different set of colours, not the same
     * colours at lower opacity.
     *
     * Both card backgrounds are padded the same, so nothing reflows when this
     * runs - only the shadow and the border weight change.
     */
    private fun setPageDrained(drained: Boolean) {
        val card = if (drained) R.drawable.bg_card_muted else R.drawable.bg_card_inner
        for (id in drainableCards) {
            findViewById<View>(id)?.setBackgroundResource(card)
        }
        findViewById<View>(R.id.headerDivider)?.setBackgroundResource(
            if (drained) R.drawable.bg_divider_dashes_mute
            else R.drawable.bg_divider_dashes
        )
    }

    /**
     * One collapsible card: the row you tap, its chevron, and what it hides.
     *
     * [key] is what the open/shut state is stored under. It is remembered on
     * purpose - collapsing a card is a statement about what you want to see on
     * this screen from now on, and one that reset every time the Activity came
     * back would be a control that undoes itself.
     */
    private data class CardFold(
        val headerId: Int,
        val chevronId: Int,
        val bodyId: Int,
        val key: String
    )

    private val cardFolds = listOf(
        CardFold(R.id.headerSetup, R.id.chevronSetup, R.id.bodySetup, "setup"),
        CardFold(R.id.headerSpecial, R.id.chevronSpecial, R.id.bodySpecial, "special"),
        CardFold(R.id.headerConsole, R.id.chevronConsole, R.id.bodyConsole, "console"),
        CardFold(R.id.headerPermissions, R.id.chevronPermissions,
                 R.id.bodyPermissions, "permissions"),
        CardFold(R.id.headerSettings, R.id.chevronSettings, R.id.bodySettings, "settings")
    )

    private fun wireCardFolding() {
        val prefs = getSharedPreferences("ui_state", MODE_PRIVATE)
        val scroll = findViewById<ScrollView>(R.id.scrollContent)
        for (fold in cardFolds) {
            val header = findViewById<View>(fold.headerId)
            val body = findViewById<View>(fold.bodyId)
            val chevron = findViewById<ImageView>(fold.chevronId)

            val open = prefs.getBoolean("card_" + fold.key, true)
            body.visibility = if (open) View.VISIBLE else View.GONE
            chevron.rotation = if (open) 0f else -90f

            header.setOnClickListener {
                val show = body.visibility != View.VISIBLE
                // The scene root is the whole scroll column, not the card: the
                // cards below an opening one move, and a transition scoped to
                // the card would slide its contents in while everything under
                // it jumped.
                (scroll.getChildAt(0) as? ViewGroup)?.let { column ->
                    TransitionManager.beginDelayedTransition(
                        column,
                        AutoTransition().apply {
                            duration = 180L
                            interpolator = SteppedInterpolator(FOLD_STEPS)
                        }
                    )
                }
                body.visibility = if (show) View.VISIBLE else View.GONE
                chevron.animate().rotation(if (show) 0f else -90f)
                    .setDuration(180L)
                    .setInterpolator(SteppedInterpolator(FOLD_STEPS))
                    .start()
                prefs.edit().putBoolean("card_" + fold.key, show).apply()
            }
        }
    }

    private fun checkHardwareCapabilities() {
        val abi = android.os.Build.SUPPORTED_ABIS.joinToString(", ")
        val cores = Runtime.getRuntime().availableProcessors()
        // Report what was actually detected - the big cluster is discovered at
        // runtime from cpufreq, not assumed to be a specific SoC.
        // The second line used to describe thread affinity and the inference
        // backend. True, and of no use to anyone holding the device: what a
        // player needs on this screen is the order to do things in.
        // Trimmed to what a player can act on. The full ABI list was three
        // entries wide and the only one that matters is the first: this app
        // ships arm64 only.
        val primaryAbi = android.os.Build.SUPPORTED_ABIS.firstOrNull() ?: abi
        tvDeviceInfo.text = "${android.os.Build.HARDWARE}  ·  $cores cores  ·  $primaryAbi"
    }

    /**
     * Starts enhancement the direct way: frames from inside the emulator.
     *
     * This is now what the main button does, and screen capture is no longer a
     * mode the player picks. The capture route still exists and is still the
     * only one that works for cores that draw on the GPU, so it is reachable -
     * but as an exception offered when it is needed, not as a choice to be
     * understood up front.
     */
    private fun requestStartPipeline() {
        if (!Settings.canDrawOverlays(this)) {
            Toast.makeText(this, R.string.toast_grant_overlay_first, Toast.LENGTH_SHORT).show()
            return
        }
        if (!ShimFrameService.isRunning) {
            ContextCompat.startForegroundService(this, Intent(this, ShimFrameService::class.java))
        }
        ContextCompat.startForegroundService(
            this,
            Intent(this, OverlayService::class.java)
                .putExtra(OverlayService.EXTRA_SHIM_MODE, true)
        )
    }

    /**
     * The screen-capture route, for cores the shim cannot see into.
     *
     * Cannot be offered automatically: capture needs the projection consent
     * dialog, and only an Activity can show one - which is exactly why the
     * service can do no more than say which button to press.
     */
    private fun requestStartCapturePipeline() {
        if (!Settings.canDrawOverlays(this)) {
            Toast.makeText(this, R.string.toast_grant_overlay_first, Toast.LENGTH_SHORT).show()
            return
        }
        preselectConsoleFromCore()
        if (!capturedPictureWouldFit()) return
        /*
         * The link service stays up through a capture session.
         *
         * It has no frames to carry - the core renders on the GPU, that is the
         * whole reason we are here - but the shim still attaches to it from
         * inside RetroArch and holds that socket for as long as RetroArch
         * lives. That is the service's real job here: it is the emulator's
         * heartbeat, and the only way this app can tell "quit" from "in the
         * background". It used to be stopped right here, which cost nothing
         * visible and threw that away.
         */
        if (!ShimFrameService.isRunning) {
            ContextCompat.startForegroundService(this, Intent(this, ShimFrameService::class.java))
        }
        val mpManager = getSystemService(Context.MEDIA_PROJECTION_SERVICE) as MediaProjectionManager
        screenCaptureLauncher.launch(mpManager.createScreenCaptureIntent())
    }

    /**
     * Refuses a capture session that could only draw the picture at 1x, before
     * asking for the screen-recording permission it would waste.
     *
     * Whole-screen capture mirrors our own output, so RetroArch has to be
     * parked in a corner at native size and the enhanced picture has to fit in
     * what is left (§1). For a Dreamcast that does not work anywhere: 640x480
     * native on a 1280x960 panel leaves a largest free band of 1280x464, eight
     * pixels short of even a 1:1 output, and on a 1920x1080 panel the best that
     * fits is exactly 1x. An enhanced picture no bigger than the raw one, next
     * to the raw one, is not a worse result than stopping - it is a wrong one,
     * and it used to be reached by falling back to painting the whole screen,
     * which sampled our own output back in.
     *
     * So say which platform, which numbers, and that it is the screen rather
     * than the setup.
     */
    private fun capturedPictureWouldFit(): Boolean {
        val metrics = DisplayMetrics()
        @Suppress("DEPRECATION")
        windowManager.defaultDisplay.getRealMetrics(metrics)
        val profile = ProfilePreference.load(this)
        if (profile.getOutputScale(metrics.widthPixels, metrics.heightPixels) >= 2) return true

        AlertDialog.Builder(this)
            .setTitle(R.string.capture_wont_fit_title)
            .setMessage(
                getString(
                    R.string.capture_wont_fit_body,
                    profile.console.label(this),
                    profile.console.nativeWidth,
                    profile.console.nativeHeight,
                    metrics.widthPixels,
                    metrics.heightPixels
                )
            )
            .setPositiveButton(R.string.shim_guide_ok, null)
            .show()
        return false
    }

    /**
     * Says the one thing left to do after consent, and only that.
     *
     * It used to explain WHY as well - that RetroArch reads its override only
     * when it loads content, so the running session cannot pick it up. True,
     * and beside the point at the moment someone is standing there waiting to
     * play: the two sentences that are actually instructions were competing
     * with a sentence that was documentation. §11.3 is where the reason lives.
     */
    private fun showRestartGameNotice() {
        AlertDialog.Builder(this)
            .setTitle(R.string.capture_ready_title)
            .setMessage(R.string.capture_ready_body)
            // Gets out of the way afterwards. Capture deliberately does not
            // start while this app is the thing on screen, so staying here
            // would leave someone looking at a settings page that is, quite
            // correctly, doing nothing.
            .setPositiveButton(R.string.shim_guide_ok) { _, _ -> finish() }
            .setCancelable(false)
            .show()
    }

    private fun startOverlayService(resultCode: Int, data: Intent) {
        val intent = Intent(this, OverlayService::class.java).apply {
            putExtra(OverlayService.EXTRA_PROJECTION_RESULT_CODE, resultCode)
            putExtra(OverlayService.EXTRA_PROJECTION_DATA, data)
        }
        ContextCompat.startForegroundService(this, intent)
        // No toast here: the capture window is measured off a real frame, so
        // there is nothing for the user to line up by hand. The service's own
        // "已配置 <平台>，请重启 RetroArch" is the one that still tells them
        // something they have to act on.
    }

    private fun stopOverlayService() {
        stopService(Intent(this, OverlayService::class.java))
        stopService(Intent(this, ShimFrameService::class.java))
    }

    /**
     * Reads what the device has, and publishes what the shim should cover.
     *
     * Deliberately does NOT touch the launch files. Rewriting them silently on
     * every start meant the app could change how a player's whole library
     * launches without ever saying so, and then report every console as set up
     * while the frontend was still holding a stale scan and nothing was
     * actually enhanced. Editing those files is now something the player asks
     * for, once, by pressing a button - and gets told what to do next.
     */
    private fun syncLaunchFiles() {
        // One at a time. Completing the permission walk and the storage
        // false->true transition in onResume both ask for a scan, and on the
        // resume that grants the last permission they both fire - two scans
        // racing to raise the same setup dialog, stacked on top of each other.
        synchronized(scanLock) {
            if (scanInFlight) return
            scanInFlight = true
        }
        Thread {
            try {
                val manager = PegasusConfigManager()
                val scan = manager.scan()
                if (scan.files.isEmpty()) {
                    Log.i(TAG, "no frontend launch files found - nothing to sync")
                    return@Thread
                }
                // Publishing the core list is safe to do silently: it only
                // tells the shim what to replicate itself for, and changes
                // nothing the frontend reads.
                manager.writeCoresList(scan.cores)
                shimCoreCount = scan.cores.size
                shimConvertedCount = scan.converted.size
                // Same walk the heal does, and it has to happen even when the
                // heal took its early exit (a live session), or Undo would be
                // greyed out for the whole of that session.
                retroArchConfigIsOurs = runCatching {
                    RetroArchConfigManager(applicationContext).hasModifiedFiles()
                }.getOrDefault(false)
                Log.i(TAG, "scan: ${scan.cores.size} cores, ${scan.converted.size} converted")
                runOnUiThread {
                    updateShimProbeUi()
                    if (isFinishing) return@runOnUiThread
                    // Nothing set up means nothing works yet, and a button
                    // someone has to notice is a worse way to say so than
                    // simply saying it.
                    // Not while the permission walk is still going: that
                    // dialog would land on top of this one, and the core
                    // cannot be installed before storage access exists
                    // anyway. The walk re-runs this scan when it finishes.
                    if (shimConvertedCount == 0 && !permissionFlowActive) showSetupGuide()
                }
            } catch (e: Exception) {
                Log.w(TAG, "syncing the launch files failed", e)
            } finally {
                // In a finally, not at the end of the body: the "no launch
                // files" case returns early, and that is the exact case a
                // fresh install takes every time.
                synchronized(scanLock) { scanInFlight = false }
            }
        }.apply { name = "LaunchSync"; isDaemon = true }.start()
    }

    /** Points the launch entries at the shim, on the player's say-so. */
    private fun applyLaunchFiles() {
        Thread {
            val manager = PegasusConfigManager()
            val scan = manager.scan()
            manager.writeCoresList(scan.cores)
            val result = runCatching { manager.applyShim() }
                .getOrElse { PegasusConfigManager.Result(0, 0, it.message ?: "failed") }
            val after = manager.scan()
            shimCoreCount = after.cores.size
            shimConvertedCount = after.converted.size
            Log.i(TAG, "apply: ${result.message}")
            runOnUiThread {
                updateShimProbeUi()
                if (isFinishing) return@runOnUiThread
                if (result.changed > 0) showReloadNotice()
                else Toast.makeText(
                    this, getString(R.string.toast_nothing_to_apply), Toast.LENGTH_LONG
                ).show()
            }
        }.apply { name = "LaunchApply"; isDaemon = true }.start()
    }

    /**
     * Undo, and undo everything.
     *
     * This button used to put the launch lines back and stop there, which was
     * wrong in the one way an undo must not be: it left the OTHER thing this
     * app writes - RetroArch's per-core viewport override, from a screen
     * capture session - in place. The player then reloaded the frontend, opened
     * a game, and found RetroArch drawing into the bottom-right corner with the
     * app already saying it had undone everything. Whichever console's override
     * was written is not necessarily the one they were playing, so the damage
     * usually surfaces on a completely different platform later, with nothing
     * connecting it back to here.
     *
     * The config half is a no-op on a machine that only ever ran direct mode -
     * that route writes no RetroArch keys at all - so this costs nothing in the
     * normal case and is the only way back in the abnormal one.
     */
    private fun restoreLaunchFiles() {
        Thread {
            val result = runCatching { PegasusConfigManager().restore() }
                .getOrElse { PegasusConfigManager.Result(0, 0, it.message ?: "failed") }
            shimConvertedCount = 0
            Log.i(TAG, "launch restore: ${result.message}")

            val config = RetroArchConfigManager(applicationContext)
            val configResult = runCatching {
                if (config.hasModifiedFiles()) config.restoreFromLatestBackup() else null
            }.getOrElse {
                Log.w(TAG, "restoring RetroArch's config failed", it)
                RetroArchBackupManager.Result(false, it.message ?: "failed")
            }
            configResult?.let { Log.i(TAG, "config restore on undo: ${it.message}") }
            retroArchConfigIsOurs = runCatching { config.hasModifiedFiles() }.getOrDefault(false)

            runOnUiThread {
                updateShimProbeUi()
                if (isFinishing) return@runOnUiThread
                // Only when there was something to say. A clean machine gets
                // the reload notice and nothing else.
                configResult?.let {
                    Toast.makeText(
                        this,
                        if (it.ok) getString(R.string.toast_restored_stale_config) else it.message,
                        Toast.LENGTH_LONG
                    ).show()
                }
                showReloadNotice()
            }
        }.apply { name = "LaunchRestore"; isDaemon = true }.start()
    }
}
