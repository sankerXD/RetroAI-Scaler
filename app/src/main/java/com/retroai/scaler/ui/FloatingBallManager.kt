package com.retroai.scaler.ui

import android.animation.ValueAnimator
import android.annotation.SuppressLint
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.graphics.PixelFormat
import android.os.Handler
import android.os.Looper
import android.transition.AutoTransition
import android.transition.TransitionManager
import android.util.DisplayMetrics
import android.util.Log
import android.view.Gravity
import android.view.LayoutInflater
import android.view.MotionEvent
import android.view.View
import android.view.ViewGroup
import android.view.WindowManager
import android.view.animation.DecelerateInterpolator
import android.widget.Button
import android.widget.ImageView
import android.widget.SeekBar
import android.widget.TextView
import android.widget.Toast
import com.google.android.material.chip.Chip
import com.google.android.material.chip.ChipGroup
import com.google.android.material.switchmaterial.SwitchMaterial
import com.retroai.scaler.R
import com.retroai.scaler.capture.DatasetRecorder
import com.retroai.scaler.detector.RetroArchConfigManager
import com.retroai.scaler.jni.NativeBridge
import java.util.concurrent.Executors
import java.util.concurrent.atomic.AtomicInteger

/**
 * Manages the Floating Ball, Auto-Hide / Touch-Wake Edge Tab, and Expanded Menu.
 */
class FloatingBallManager(
    private val context: Context,
    private val windowManager: WindowManager,
    private val nativeBridge: NativeBridge,
    private val onProfileChanged: (RenderProfile) -> Unit,
    private val onServiceStopRequested: () -> Unit
) {
    companion object {
        private const val TAG = "FloatingBall"
        private const val AUTO_HIDE_DELAY_MS = 3500L
        private const val BALL_SIZE_PX = 56

        /** Burst length and spacing - about two seconds of an animation. */
        private const val BURST_FRAMES = 15
        private const val BURST_INTERVAL_MS = 130L
    }

    private val mainHandler = Handler(Looper.getMainLooper())

    /**
     * ncnn model loading runs here, never on the main thread.
     *
     * nativeLoadEspcnModel() takes the pipeline mutex and, on the very first
     * call, brings up the whole Vulkan stack inside ncnn (instance, device,
     * pipeline cache). unloadEspcn() is no cheaper: it joins the inference
     * thread, which for Ultra means waiting out a 50 ms+ forward pass. Doing
     * either on the main thread while the capture thread holds that same mutex
     * every frame is what produced the "menu opens, app stops responding" ANR.
     *
     * Single-threaded on purpose: loads must apply in the order they were
     * requested, and two ncnn::Net constructions must not overlap.
     */
    private val engineExecutor = Executors.newSingleThreadExecutor { r ->
        Thread(r, "EspcnLoader").apply { isDaemon = true }
    }

    /**
     * Bumped on every engine/scale change. A load that finishes after the user
     * has already picked something else must not report its result, or a slow
     * Ultra load would toast-and-fall-back over the newer selection.
     */
    private val engineGeneration = AtomicInteger(0)

    /**
     * Corpus capture. Runs on its own thread because the grab blocks waiting
     * for the render thread to service it, and writing a PNG touches storage.
     */
    private val recorder by lazy { DatasetRecorder(context, nativeBridge) }
    private val captureExecutor = Executors.newSingleThreadExecutor { r ->
        Thread(r, "DatasetCapture").apply { isDaemon = true }
    }
    private var isAutoCapturing = false
    /**
     * The corpus capture controls are no longer on the panel - the dataset is
     * collected, and the buttons were developer tooling in a player-facing
     * menu. The machinery below stays reachable so a future collection run
     * needs a layout entry back, not a rewrite.
     */
    private var captureButton: Button? = null
    private var autoCaptureButton: Button? = null
    private var calibrateButton: Button? = null
    private var lastCaptureMessage: String? = null

    var profile: RenderProfile = ProfilePreference.load(context)

    /**
     * The real native resolution of the frames arriving, when we know it.
     *
     * With screen capture the player had to declare the console, because the
     * whole viewport rewrite was computed from it before RetroArch ever drew
     * anything. Frames from the emulator carry their own size, so this is
     * measured instead of declared - and it has to be, because this number is
     * uNativeRes: get it wrong and every engine samples off-grid and the
     * picture goes soft, which is the same failure AGENT.md §10.1 describes
     * from the other direction.
     */
    private var nativeSizeOverride: Pair<Int, Int>? = null
    private var lastCoreFile: String? = null
        private set

    // Views
    private var floatingBallView: View? = null
    private var edgeTabView: View? = null
    private var menuView: View? = null

    // Layout Params
    private lateinit var ballParams: WindowManager.LayoutParams
    private lateinit var edgeTabParams: WindowManager.LayoutParams
    private lateinit var menuParams: WindowManager.LayoutParams

    private var screenWidth = 0
    private var screenHeight = 0
    private var density = 1.0f
    private var isDockedOnRight = false

    // State
    private var isMenuShowing = false
    private var isBallHidden = false

    private val autoHideRunnable = Runnable { hideBallToEdgeTab() }

    private val hudUpdateRunnable = object : Runnable {
        override fun run() {
            if (isMenuShowing) {
                updateHudStats()
                mainHandler.postDelayed(this, 500)
            }
        }
    }

    fun init() {
        val metrics = DisplayMetrics()
        @Suppress("DEPRECATION")
        windowManager.defaultDisplay.getRealMetrics(metrics)
        screenWidth = metrics.widthPixels
        screenHeight = metrics.heightPixels
        density = metrics.density

        setupLayoutParams()
        inflateViews()
        showFloatingBall()
        resetAutoHideTimer()
    }

    /**
     * Switches the layout between "keep the output clear of the capture window"
     * and "lay the output straight over it", once the probe has established
     * which one applies. Drops the measured rect: the capture window is about
     * to move between the corner and the centre.
     */
    fun applyCaptureMode(mode: CaptureMode) {
        if (profile.captureMode == mode) return
        profile.captureMode = mode
        profile.detectedSourceRect = null
        applyRenderProfile()
    }

    /**
     * Re-seats everything that was measured against the old screen after the
     * display rotates.
     *
     * The measured capture window is dropped rather than transformed: it is a
     * rect in the previous orientation's pixels, and RetroArch re-lays out its
     * own viewport on rotation anyway, so the old numbers describe a window
     * that no longer exists. The service re-runs detection once the game is
     * back on screen.
     */
    fun onScreenSizeChanged(newWidth: Int, newHeight: Int) {
        if (newWidth == screenWidth && newHeight == screenHeight) return
        screenWidth = newWidth
        screenHeight = newHeight
        profile.detectedSourceRect = null

        // The ball is placed in absolute screen pixels, so after a portrait
        // <-> landscape swap it can sit past the new edge, out of reach.
        val ballSize = dp(BALL_SIZE_PX)
        ballParams.x = ballParams.x.coerceIn(0, (screenWidth - ballSize).coerceAtLeast(0))
        ballParams.y = ballParams.y.coerceIn(0, (screenHeight - ballSize).coerceAtLeast(0))
        if (floatingBallView?.isAttachedToWindow == true) {
            windowManager.updateViewLayout(floatingBallView, ballParams)
        }
        if (edgeTabView?.isAttachedToWindow == true) {
            edgeTabParams.x = if (isDockedOnRight) screenWidth - edgeTabParams.width else 0
            edgeTabParams.y = ballParams.y
            windowManager.updateViewLayout(edgeTabView, edgeTabParams)
        }
    }

    /**
     * Called by the service once the native renderer exists (model loading and
     * config pushes are no-ops before nativeInit).
     */
    /**
     * Takes the native resolution from the frames themselves.
     *
     * Where the size matches a console we know, its saved settings are loaded
     * too, so switching from Game Boy to Mega Drive brings that console's mask
     * and scanline choices with it - the per-console profiles keep working
     * without anyone having to pick from a list.
     *
     * Switching at runtime is refused in capture mode for a reason that does
     * not apply here: there, the console determined a viewport rewritten into
     * RetroArch's config and only read at content load, so changing it mid-run
     * left RetroArch drawing for the previous console. Direct mode writes no
     * config at all, so following the frames is simply correct.
     *
     * A size we do not recognise - most arcade boards, and any console not in
     * the six-entry list - still gets the right uNativeRes and keeps whatever
     * profile is current. That is a strictly better answer than the capture
     * path could give, where an unlisted console could not be played at all.
     */
    fun adoptNativeSize(width: Int, height: Int, coreFile: String?): Boolean {
        if (width <= 0 || height <= 0) return false
        if (nativeSizeOverride == (width to height) && coreFile == lastCoreFile) return false
        nativeSizeOverride = width to height
        lastCoreFile = coreFile

        // Resolution first, because it settles what a core name cannot - mGBA
        // plays both Game Boy and Game Boy Advance. Core name second, because
        // it settles what resolution cannot: fceumm crops NES overscan to
        // 248x224, which is nearer SFC's 256x224 than FC's own 256x240.
        val matched = ConsoleType.entries.firstOrNull {
            it.nativeWidth == width && it.nativeHeight == height
        } ?: coreFile?.let { consoleForCore(it) }
        if (matched != null && matched != profile.console) {
            ProfilePreference.setConsole(context, matched)
            profile = ProfilePreference.load(context)
            /*
             * The menu has to be told, or it keeps showing the previous
             * console's answers.
             *
             * Settings are saved per console, so switching game legitimately
             * loads different ones - but nothing was refreshing the controls,
             * so the chips went on displaying whatever was last selected while
             * the renderer used the values just loaded. Someone reads 5x off
             * the menu on three consoles in a row and gets 4x, 3x and 6x, with
             * the menu and the picture disagreeing and no way to tell which is
             * lying.
             */
            menuView?.let {
                syncMenuToProfile(it)
                syncEngineChipToProfile()
            }
        }

        // The scale is NOT set from the geometry. It follows the console, which
        // is where the player's own choice is stored - so switching console
        // brings back what they picked for it rather than a number derived
        // behind their back and overwritten every time they change game.
        Log.i(TAG, "frames are ${width}x$height from ${coreFile ?: "?"} -> " +
            (matched?.name ?: "unrecognised, keeping ${profile.console.name}") +
            ", output ${outputMultiple(width, height)}x, AI ${profile.aiScale.label}")
        pushAllSettings()
        return true
    }

    /** Whole output pixels covering one game pixel, at the current size. */
    private fun outputMultiple(nativeWidth: Int, nativeHeight: Int): Int =
        if (nativeWidth <= 0 || nativeHeight <= 0) 1
        else minOf(screenWidth / nativeWidth, screenHeight / nativeHeight).coerceAtLeast(1)

    /**
     * Re-reads the saved settings, for when something outside changed which
     * console is current.
     *
     * The profile here is an object loaded once; writing the preference does
     * not reach it. So preselecting the console for the capture fallback set
     * the preference to PlayStation while this went on holding a Famicom, and
     * the viewport was computed 256x240 for a console that is 320x240.
     */
    fun reloadProfile() {
        profile = ProfilePreference.load(context)
        nativeSizeOverride = null
        lastCoreFile = null
        menuView?.let {
            syncMenuToProfile(it)
            syncEngineChipToProfile()
        }
        pushAllSettings()
        Log.i(TAG, "profile reloaded for ${profile.console.name}")
    }

    fun pushAllSettings() {
        // The engine owns its effects, including across a restart: a profile
        // saved while the lighting was still a separate switch would otherwise
        // come back with an effect on that the current engine does not carry.
        applyEnginePreset()
        applyEngine()
        applyRenderProfile()
    }

    private fun dp(value: Int): Int = (value * density).toInt()

    private fun setupLayoutParams() {
        ballParams = WindowManager.LayoutParams(
            WindowManager.LayoutParams.WRAP_CONTENT,
            WindowManager.LayoutParams.WRAP_CONTENT,
            WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY,
            WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE or
                    WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS,
            PixelFormat.TRANSLUCENT
        ).apply {
            gravity = Gravity.TOP or Gravity.START
            x = dp(12)
            y = screenHeight / 3
        }

        edgeTabParams = WindowManager.LayoutParams(
            dp(20),
            dp(72),
            WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY,
            WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE or
                    WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS,
            PixelFormat.TRANSLUCENT
        ).apply {
            gravity = Gravity.TOP or Gravity.START
            x = 0
            y = screenHeight / 3
        }

        val menuWidth = (screenWidth * 0.82f).toInt().coerceIn(dp(300), dp(420))
        menuParams = WindowManager.LayoutParams(
            menuWidth,
            (screenHeight * 0.85f).toInt(),
            WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY,
            WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE or
                    WindowManager.LayoutParams.FLAG_WATCH_OUTSIDE_TOUCH or
                    WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN,
            PixelFormat.TRANSLUCENT
        ).apply {
            gravity = Gravity.CENTER
        }
    }

    @SuppressLint("ClickableViewAccessibility", "InflateParams")
    private fun inflateViews() {
        val themedContext = androidx.appcompat.view.ContextThemeWrapper(context, R.style.Theme_RetroAIScaler)
        val inflater = LayoutInflater.from(themedContext)

        floatingBallView = inflater.inflate(R.layout.layout_floating_ball, null)
        setupBallTouchListener()

        edgeTabView = inflater.inflate(R.layout.layout_floating_edge_tab, null)
        edgeTabView?.setOnClickListener { wakeBallFromEdge() }

        menuView = inflater.inflate(R.layout.layout_floating_menu, null)
        setupMenuInteractions()
    }

    @SuppressLint("ClickableViewAccessibility")
    private fun setupBallTouchListener() {
        var initialX = 0
        var initialY = 0
        var touchStartX = 0f
        var touchStartY = 0f
        var isDragging = false

        floatingBallView?.setOnTouchListener { _, event ->
            resetAutoHideTimer()
            when (event.action) {
                MotionEvent.ACTION_DOWN -> {
                    initialX = ballParams.x
                    initialY = ballParams.y
                    touchStartX = event.rawX
                    touchStartY = event.rawY
                    isDragging = false
                    true
                }
                MotionEvent.ACTION_MOVE -> {
                    val dx = (event.rawX - touchStartX).toInt()
                    val dy = (event.rawY - touchStartY).toInt()
                    if (Math.abs(dx) > dp(6) || Math.abs(dy) > dp(6)) {
                        isDragging = true
                    }
                    ballParams.x = (initialX + dx).coerceIn(0, screenWidth - dp(BALL_SIZE_PX))
                    ballParams.y = (initialY + dy).coerceIn(0, screenHeight - dp(BALL_SIZE_PX))
                    if (floatingBallView?.isAttachedToWindow == true) {
                        windowManager.updateViewLayout(floatingBallView, ballParams)
                    }
                    true
                }
                MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                    if (!isDragging) {
                        toggleMenu()
                    } else {
                        snapBallToEdge()
                    }
                    true
                }
                else -> false
            }
        }
    }

    private fun snapBallToEdge() {
        val midX = screenWidth / 2
        val ballWidth = floatingBallView?.width?.takeIf { it > 0 } ?: dp(BALL_SIZE_PX)
        val targetX = if (ballParams.x + ballWidth / 2 < midX) {
            isDockedOnRight = false
            dp(4)
        } else {
            isDockedOnRight = true
            screenWidth - ballWidth - dp(4)
        }

        ValueAnimator.ofInt(ballParams.x, targetX).apply {
            duration = 200
            interpolator = DecelerateInterpolator()
            addUpdateListener {
                ballParams.x = it.animatedValue as Int
                if (floatingBallView?.isAttachedToWindow == true) {
                    windowManager.updateViewLayout(floatingBallView, ballParams)
                }
            }
            start()
        }
    }

    /** Auto-Hide: the ball is swapped for a slim, near-transparent edge tab. */
    private fun hideBallToEdgeTab() {
        if (isMenuShowing || isBallHidden) return
        isBallHidden = true

        floatingBallView?.let {
            if (it.isAttachedToWindow) windowManager.removeView(it)
        }

        edgeTabParams.x = if (isDockedOnRight) screenWidth - edgeTabParams.width else 0
        edgeTabParams.y = ballParams.y
        edgeTabView?.let {
            if (!it.isAttachedToWindow) windowManager.addView(it, edgeTabParams)
        }
    }

    /** Touch-Wake: tapping the edge tab restores the full ball. */
    private fun wakeBallFromEdge() {
        if (!isBallHidden) return
        isBallHidden = false

        edgeTabView?.let {
            if (it.isAttachedToWindow) windowManager.removeView(it)
        }
        showFloatingBall()
        floatingBallView?.apply {
            alpha = 0f
            scaleX = 0.8f
            scaleY = 0.8f
            animate().alpha(1f).scaleX(1f).scaleY(1f).setDuration(150).start()
        }
        resetAutoHideTimer()
    }

    private fun showFloatingBall() {
        floatingBallView?.let {
            if (!it.isAttachedToWindow) {
                windowManager.addView(it, ballParams)
            }
        }
    }

    private fun resetAutoHideTimer() {
        mainHandler.removeCallbacks(autoHideRunnable)
        if (!isMenuShowing) {
            mainHandler.postDelayed(autoHideRunnable, AUTO_HIDE_DELAY_MS)
        }
    }

    @SuppressLint("ClickableViewAccessibility")
    private fun setupMenuInteractions() {
        val root = menuView ?: return

        root.setOnTouchListener { _, event ->
            if (event.action == MotionEvent.ACTION_OUTSIDE) {
                hideMenu()
                true
            } else {
                false
            }
        }

        root.findViewById<ImageView>(R.id.btnCloseMenu).setOnClickListener { hideMenu() }

        // 3. AI Switch
        root.findViewById<SwitchMaterial>(R.id.switchAiEnable)
            .setOnCheckedChangeListener { _, isChecked ->
                profile.isAiEnabled = isChecked
                applyRenderProfile()
            }

        // 2. AI reconstruction factor (NOT the on-screen size)
        root.findViewById<ChipGroup>(R.id.chipGroupScale)
            .setOnCheckedStateChangeListener { _, checkedIds ->
                if (checkedIds.isEmpty()) return@setOnCheckedStateChangeListener
                profile.aiScale = when (checkedIds.first()) {
                    R.id.chipScale1x -> AiScale.X1
                    R.id.chipScale2x -> AiScale.X2
                    R.id.chipScale3x -> AiScale.X3
                    R.id.chipScale4x -> AiScale.X4
                    R.id.chipScale5x -> AiScale.X5
                    R.id.chipScale6x -> AiScale.X6
                    else -> profile.aiScale
                }
                collapseAfterChoice(root)
                applyEngine()
                applyRenderProfile()
            }

        // 3b. Upscale engine
        root.findViewById<ChipGroup>(R.id.chipGroupEngine)
            .setOnCheckedStateChangeListener { _, checkedIds ->
                if (checkedIds.isEmpty()) return@setOnCheckedStateChangeListener
                profile.engine = when (checkedIds.first()) {
                    R.id.chipEnginePixelEdge -> UpscaleEngine.PIXEL_EDGE
                    R.id.chipEngineHd2d -> UpscaleEngine.HD2D
                    R.id.chipEngineShader -> UpscaleEngine.SHADER
                    R.id.chipEngineEspcnFast -> UpscaleEngine.ESPCN_FAST
                    R.id.chipEngineEspcnHq -> UpscaleEngine.ESPCN_HQ
                    R.id.chipEngineEspcnUltra -> UpscaleEngine.ESPCN_ULTRA
                    else -> profile.engine
                }
                collapseAfterChoice(root)
                applyEnginePreset()
                syncScaleChipsEnabled(root)
                applyEngine()
                applyRenderProfile()
            }

        /*
         * The capture-window section is gone from the menu.
         *
         * Locating the game picture, showing the capture frame and restoring
         * RetroArch's config were all answers to a problem that no longer
         * exists: the picture comes from the emulator at its own resolution, so
         * there is no window to find, nothing to line up, and no config of
         * RetroArch's that we changed. detectSourceWindow(), the guide toggle
         * and restoreRetroArchConfig() stay in this file - the capture route
         * still needs every one of them.
         */

        calibrateButton = root.findViewById<Button>(R.id.btnCalibrateAi).apply {
            setOnClickListener {
                // The label carries the whole interaction, including the result.
                // A Toast is invisible from here - TYPE_TOAST sits at window
                // layer 2005 and this overlay at 2038, so the enhanced picture
                // is painted straight over it.
                setText(R.string.calibrate_running)
                nativeBridge.nativeCalibrateAi()
            }
        }

        // 5. Retro Shaders
        val tvScanline = root.findViewById<TextView>(R.id.tvScanlineLabel)
        tvScanline.text = context.getString(R.string.menu_scanline, (profile.scanlineIntensity * 100).toInt())
        root.findViewById<SeekBar>(R.id.seekbarScanline).apply {
            progress = (profile.scanlineIntensity * 100).toInt()
            setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
                override fun onProgressChanged(seekBar: SeekBar?, progress: Int, fromUser: Boolean) {
                    profile.scanlineIntensity = progress / 100f
                    tvScanline.text = context.getString(R.string.menu_scanline, progress)
                    applyRenderProfile()
                }
                override fun onStartTrackingTouch(seekBar: SeekBar?) {}
                override fun onStopTrackingTouch(seekBar: SeekBar?) {}
            })
        }

        root.findViewById<ChipGroup>(R.id.chipGroupMask)
            .setOnCheckedStateChangeListener { _, checkedIds ->
                if (checkedIds.isEmpty()) return@setOnCheckedStateChangeListener
                profile.maskType = when (checkedIds.first()) {
                    R.id.chipMaskAperture -> MaskType.APERTURE
                    R.id.chipMaskShadow -> MaskType.SHADOW
                    R.id.chipMaskSlot -> MaskType.SLOT
                    R.id.chipMaskLcdDmg -> MaskType.LCD_DMG
                    R.id.chipMaskLcdGbc -> MaskType.LCD_GBC
                    else -> MaskType.NONE
                }
                // A panel whose cell grid is at the CRT default is a panel you
                // cannot see, and the first thing anyone does after picking one
                // is wonder whether it did anything. The two effects want very
                // different amounts of the same slider - a phosphor triad reads
                // at 15%, a dot matrix needs to be plainly there - so selecting
                // a panel from a CRT-ish setting moves it once, visibly, with
                // the slider following so nothing is hidden.
                if (profile.maskType.isPanel && profile.lcdGridIntensity < 0.30f) {
                    profile.lcdGridIntensity = 0.55f
                }
                collapseAfterChoice(root)
                syncRetroControls(root)
                applyRenderProfile()
            }

        root.findViewById<SeekBar>(R.id.seekbarLcdGrid).apply {
            progress = (profile.lcdGridIntensity * 100).toInt()
            setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
                override fun onProgressChanged(seekBar: SeekBar?, progress: Int, fromUser: Boolean) {
                    profile.lcdGridIntensity = progress / 100f
                    root.findViewById<TextView>(R.id.tvLcdGridLabel).text =
                        gridLabel(profile.maskType, profile.lcdGridIntensity)
                    applyRenderProfile()
                }
                override fun onStartTrackingTouch(seekBar: SeekBar?) {}
                override fun onStopTrackingTouch(seekBar: SeekBar?) {}
            })
        }

        val tvGlare = root.findViewById<TextView>(R.id.tvPanelGlareLabel)
        root.findViewById<SeekBar>(R.id.seekbarPanelGlare).apply {
            progress = (profile.panelGlare * 100).toInt()
            setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
                override fun onProgressChanged(seekBar: SeekBar?, progress: Int, fromUser: Boolean) {
                    profile.panelGlare = progress / 100f
                    tvGlare.text = context.getString(R.string.menu_panel_glare, progress)
                    applyRenderProfile()
                }
                override fun onStartTrackingTouch(seekBar: SeekBar?) {}
                override fun onStopTrackingTouch(seekBar: SeekBar?) {}
            })
        }

        val tvGhost = root.findViewById<TextView>(R.id.tvPanelGhostLabel)
        root.findViewById<SeekBar>(R.id.seekbarPanelGhost).apply {
            progress = (profile.panelGhost * 100).toInt()
            setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
                override fun onProgressChanged(seekBar: SeekBar?, progress: Int, fromUser: Boolean) {
                    profile.panelGhost = progress / 100f
                    tvGhost.text = context.getString(R.string.menu_panel_ghost, progress)
                    applyRenderProfile()
                }
                override fun onStartTrackingTouch(seekBar: SeekBar?) {}
                override fun onStopTrackingTouch(seekBar: SeekBar?) {}
            })
        }

        syncRetroControls(root)

        // 6. Stop service - always reachable escape hatch
        root.findViewById<Button>(R.id.btnStopService).setOnClickListener {
            onServiceStopRequested()
        }

        // Last, so the chip listeners above are already attached and every
        // group starts closed showing the value it was restored with.
        labelMaskChips(root)
        wireExpanders(root)
        syncMenuToProfile(root)
    }

    /**
     * Loads (or drops) the ncnn weights for the selected engine, and switches
     * the shader's edge-reconstruction path on or off.
     */
    /**
     * The engine carries its own effects. HD-2D is a bundle - the lighting, the
     * focus band and the bloom at the levels settled on the device - and every
     * other engine clears all three, so choosing one can never leave a stray
     * effect running from a previous choice.
     */
    /**
     * The reconstruction factor sizes the NETWORK's output, so it means nothing
     * to an engine that has no network - the shader paths sample the capture
     * directly and are drawn at whatever integer multiple the screen allows.
     * The chips used to stay live and simply do nothing, which reads as a bug
     * because it is indistinguishable from one.
     */
    private fun syncScaleChipsEnabled(root: View) {
        // Every scale stays on offer, including ones above the multiple the
        // picture is drawn at.
        //
        // Hiding them was defensible on paper - reconstructing detail that is
        // then minified away, onto a grid the output is not drawn on - and
        // wrong in the eye. On a small panel a 6x reconstruction shown at 5x
        // still looks sharper than a 5x one, and the non-integer step between
        // them is not visible. The rule that actually matters is that the
        // OUTPUT is a whole multiple of the native resolution; what the network
        // reconstructs on the way there is a quality-for-cost trade, and the
        // person looking at the screen is better placed to make it.
        val usable = profile.engine.usesNetwork
        val group = root.findViewById<ChipGroup>(R.id.chipGroupScale)
        for (i in 0 until group.childCount) {
            group.getChildAt(i).apply {
                isEnabled = usable
                alpha = if (usable) 1.0f else 0.4f
            }
        }
    }

    private fun applyEnginePreset() {
        profile.hd2dEnabled = profile.engine.hd2dStrength > 0f
        profile.hd2dStrength = profile.engine.hd2dStrength
        profile.dofStrength = profile.engine.dofStrength
        profile.bloomStrength = profile.engine.bloomStrength
    }

    private fun applyEngine() {
        // Cheap uniform writes stay here: they take the pipeline mutex for a
        // fraction of a frame, not for a Vulkan bring-up.
        nativeBridge.nativeSetPixelEdge(profile.engine.isPixelEdge)
        nativeBridge.nativeSetMaskType(profile.maskType.id)
        // Pushed with the mask, not only from the menu. This is the path a
        // session start takes, and a panel restored from the saved profile with
        // its glare and lag left at the renderer's defaults is a panel that
        // looks wrong until the player happens to touch a slider.
        nativeBridge.nativeSetPanel(profile.panelGlare, profile.panelGhost)

        // Snapshot what the user picked. The worker must not read `profile`,
        // which keeps changing on the main thread.
        // HD-2D needs the depth net regardless of which upscaler is showing
        // the picture, so it wins the model slot while it is on.
        val baseName = if (profile.hd2dEnabled) "retrodepth_base"
                       else profile.modelAssetBaseName()
        val scaleFactor = profile.aiScale.factor
        val inChannels = if (profile.hd2dEnabled) 3 else profile.engine.modelInChannels
        val outChannels = if (profile.hd2dEnabled) 1 else profile.engine.modelOutChannels
        // The depth net maps native resolution to itself.
        val modelScale = if (profile.hd2dEnabled || profile.engine.ignoresAiScale) 1 else scaleFactor
        val engineName = profile.engine.label(context)
        val generation = engineGeneration.incrementAndGet()

        engineExecutor.execute {
            if (baseName == null) {
                nativeBridge.nativeUnloadEspcnModel()
                return@execute
            }
            val failure: String? = try {
                val param = context.assets.open("models/$baseName.param").use {
                    it.readBytes().toString(Charsets.UTF_8)
                }
                val bin = context.assets.open("models/$baseName.bin").use { it.readBytes() }
                // Ask for the GPU for every network; ncnn falls back to CPU when
                // there is no Vulkan device.
                if (nativeBridge.nativeLoadEspcnModel(param, bin, modelScale, true, inChannels, outChannels)) {
                    null
                } else {
                    context.getString(R.string.toast_engine_load_failed, engineName)
                }
            } catch (e: Exception) {
                context.getString(R.string.toast_model_missing)
            }

            // A newer selection already superseded this one - stay quiet and
            // leave whatever that newer load installed alone.
            if (failure == null || generation != engineGeneration.get()) return@execute

            nativeBridge.nativeUnloadEspcnModel()
            mainHandler.post {
                if (generation != engineGeneration.get()) return@post
                Toast.makeText(context, failure, Toast.LENGTH_LONG).show()
                profile.engine = UpscaleEngine.PIXEL_EDGE
                nativeBridge.nativeSetPixelEdge(true)
                syncEngineChipToProfile()
            }
        }
    }

    /**
     * Moves the engine chip back onto whatever is actually loaded. Only needed
     * on the fallback path: the load now finishes long after the tap, so
     * without this the chip would keep advertising an ESPCN variant that was
     * dropped. Re-checking re-enters the listener once, which lands on
     * PIXEL_EDGE and unloads - idempotent, and it terminates immediately.
     */
    private val autoCaptureRunnable = object : Runnable {
        override fun run() {
            if (!isAutoCapturing) return
            captureCorpusFrame(skipSimilar = true)
            mainHandler.postDelayed(this, 2000L)
        }
    }

    /**
     * Burst: BURST_FRAMES grabs in quick succession, keeping every one.
     *
     * Battle effects are the hardest thing to collect and the most valuable to
     * have - flashes, particles and big colour washes are exactly where a
     * repainting model has the most to invent. They also last a fraction of a
     * second, so a 2 s poll walks straight past them and a single tap needs
     * reflexes nobody has.
     *
     * The similarity filter is off here on purpose. Consecutive frames of an
     * animation genuinely differ, and anything that does slip through is
     * caught by the offline pass, which compares against the whole corpus
     * rather than just the previous frame. Capture liberally, filter later.
     */
    private var burstRemaining = 0

    private val burstRunnable = object : Runnable {
        override fun run() {
            if (burstRemaining <= 0) return
            burstRemaining--
            captureCorpusFrame(skipSimilar = false)
            if (burstRemaining > 0) mainHandler.postDelayed(this, BURST_INTERVAL_MS)
        }
    }

    private fun startBurst() {
        burstRemaining = BURST_FRAMES
        mainHandler.removeCallbacks(burstRunnable)
        mainHandler.post(burstRunnable)
    }

    /**
     * Reports on the button rather than through a Toast.
     *
     * A Toast is never seen here: TYPE_TOAST sits at window layer 2005 and our
     * overlay at TYPE_APPLICATION_OVERLAY 2038, so the enhanced picture is
     * drawn straight over it. The button label is always visible while the
     * menu is open, which is exactly when this feedback is wanted, and a
     * running count says more than a per-capture confirmation anyway.
     */
    private fun captureCorpusFrame(skipSimilar: Boolean) {
        val console = profile.console
        captureExecutor.execute {
            val result = recorder.captureOnce(console, skipSimilar)
            lastCaptureMessage = result.message
            mainHandler.post {
                updateCaptureButtonText()
                updateAutoCaptureText()
            }
        }
    }

    private fun updateCaptureButtonText() {
        val button = captureButton ?: return
        val count = recorder.countFor(profile.console)
        button.text = when {
            burstRemaining > 0 -> context.getString(R.string.capture_burst, burstRemaining)
            lastCaptureMessage == null -> context.getString(R.string.capture_button)
            else -> context.getString(R.string.capture_button_count, count)
        }
    }

    private fun updateAutoCaptureText(button: Button? = autoCaptureButton) {
        val target = button ?: return
        target.text = if (isAutoCapturing) {
            // The last outcome is worth surfacing: most auto-capture calls are
            // deliberate skips, and without it a stalled counter looks broken.
            context.getString(R.string.capture_auto_stop, recorder.countFor(profile.console), lastCaptureMessage ?: "")
        } else {
            context.getString(R.string.capture_auto_start)
        }
    }

    private fun updateGuideButtonText(button: Button) {
        button.setText(if (profile.showSourceGuide) R.string.menu_hide_guide else R.string.menu_show_guide)
    }

    private fun syncEngineChipToProfile() {
        val group = menuView?.findViewById<ChipGroup>(R.id.chipGroupEngine) ?: return
        group.check(
            when (profile.engine) {
                UpscaleEngine.PIXEL_EDGE -> R.id.chipEnginePixelEdge
                UpscaleEngine.SHADER -> R.id.chipEngineShader
                UpscaleEngine.ESPCN_FAST -> R.id.chipEngineEspcnFast
                UpscaleEngine.ESPCN_HQ -> R.id.chipEngineEspcnHq
                UpscaleEngine.ESPCN_ULTRA -> R.id.chipEngineEspcnUltra
                // Not offered in the menu; nothing to check.
                UpscaleEngine.HD2D -> R.id.chipEngineHd2d
                else -> R.id.chipEnginePixelEdge
            }
        )
    }

    /** Reflects the (per-console) saved settings back into the controls. */
    private fun syncMenuToProfile(root: View) {
        root.findViewById<ChipGroup>(R.id.chipGroupMask).check(maskChipId(profile.maskType))
        root.findViewById<ChipGroup>(R.id.chipGroupScale).check(
            when (profile.aiScale) {
                AiScale.X1 -> R.id.chipScale1x
                AiScale.X2 -> R.id.chipScale2x
                AiScale.X3 -> R.id.chipScale3x
                AiScale.X4 -> R.id.chipScale4x
                AiScale.X5 -> R.id.chipScale5x
                AiScale.X6 -> R.id.chipScale6x
            }
        )
        root.findViewById<ChipGroup>(R.id.chipGroupEngine).check(
            when (profile.engine) {
                UpscaleEngine.PIXEL_EDGE -> R.id.chipEnginePixelEdge
                UpscaleEngine.SHADER -> R.id.chipEngineShader
                UpscaleEngine.ESPCN_FAST -> R.id.chipEngineEspcnFast
                UpscaleEngine.ESPCN_HQ -> R.id.chipEngineEspcnHq
                UpscaleEngine.ESPCN_ULTRA -> R.id.chipEngineEspcnUltra
                // Not offered in the menu; nothing to check.
                UpscaleEngine.HD2D -> R.id.chipEngineHd2d
                else -> R.id.chipEnginePixelEdge
            }
        )
        root.findViewById<SwitchMaterial>(R.id.switchAiEnable).isChecked = profile.isAiEnabled
        syncScaleChipsEnabled(root)
        root.findViewById<SeekBar>(R.id.seekbarScanline).progress =
            (profile.scanlineIntensity * 100).toInt()
        root.findViewById<SeekBar>(R.id.seekbarLcdGrid).progress =
            (profile.lcdGridIntensity * 100).toInt()
        syncRetroControls(root)
        syncExpanderValues(root)
    }

    private fun gridLabel(mask: MaskType, value: Float): String = context.getString(
        if (mask.isPanel) R.string.menu_panel_grid else R.string.menu_mask,
        (value * 100).toInt()
    )

    private fun maskChipId(mask: MaskType): Int = when (mask) {
        MaskType.APERTURE -> R.id.chipMaskAperture
        MaskType.SHADOW -> R.id.chipMaskShadow
        MaskType.SLOT -> R.id.chipMaskSlot
        MaskType.LCD_DMG -> R.id.chipMaskLcdDmg
        MaskType.LCD_GBC -> R.id.chipMaskLcdGbc
        MaskType.NONE -> R.id.chipMaskNone
    }

    /**
     * Labels every mask chip from the enum, at runtime.
     *
     * The layout used to carry its own text for three of them, hard-coded in
     * English, while the collapsed row read [MaskType.label] - so the row said
     * 荫罩 and the chip under it said "Shadow". Two sources of truth for one
     * label, and only one of them was translated. Writing them from the enum
     * makes the mismatch unrepresentable rather than merely fixed.
     */
    private fun labelMaskChips(root: View) {
        for (mask in MaskType.entries) {
            root.findViewById<Chip>(maskChipId(mask)).text = mask.label(context)
        }
    }

    /**
     * One collapsible chip group: the row you tap, its chevron, the chips it
     * hides, and the label that says what is selected while they are hidden.
     */
    private data class Expander(
        val headerId: Int,
        val chevronId: Int,
        val groupId: Int,
        val valueId: Int
    )

    private val expanders = listOf(
        Expander(R.id.rowScaleHeader, R.id.icScaleChevron,
                 R.id.chipGroupScale, R.id.tvScaleValue),
        Expander(R.id.rowEngineHeader, R.id.icEngineChevron,
                 R.id.chipGroupEngine, R.id.tvEngineValue),
        Expander(R.id.rowMaskHeader, R.id.icMaskChevron,
                 R.id.chipGroupMask, R.id.tvMaskValue)
    )

    /**
     * Makes the three chip groups collapsible, as an accordion.
     *
     * They were horizontally scrolling rows, and six engines, six factors and
     * now six screen types do not fit the overlay's width - so half of each
     * group lived off the right edge behind a gesture nothing announced. The
     * two panels added this round landed exactly there, which is how the
     * problem surfaced.
     *
     * Stacking them into wrapped rows instead would have traded a hidden
     * control for a wall of eighteen chips. Collapsed, each group is one line
     * that states its current value; opened, it wraps and shows everything with
     * nothing off screen. Opening one closes the others, so the menu's height
     * is bounded by the largest group rather than by their sum.
     */
    private fun wireExpanders(root: View) {
        for (e in expanders) {
            root.findViewById<View>(e.headerId).setOnClickListener {
                val open = root.findViewById<View>(e.groupId).visibility != View.VISIBLE
                setExpanded(root, e, open, animate = true)
            }
        }
        setExpanded(root, null, open = false, animate = false)
    }

    /** Opens [target] (or closes everything when it is null) and shuts the rest. */
    private fun setExpanded(root: View, target: Expander?, open: Boolean, animate: Boolean) {
        if (animate) {
            // The scene root has to be the whole menu, not the group: the
            // groups below an opening one move, and a transition scoped to the
            // group would slide its chips in while everything under them jumped.
            TransitionManager.beginDelayedTransition(
                root as ViewGroup,
                AutoTransition().apply {
                    duration = 170L
                    interpolator = DecelerateInterpolator()
                }
            )
        }
        for (e in expanders) {
            val show = open && e.groupId == target?.groupId
            root.findViewById<View>(e.groupId).visibility =
                if (show) View.VISIBLE else View.GONE
            val chevron = root.findViewById<ImageView>(e.chevronId)
            val angle = if (show) 180f else 0f
            if (animate) {
                chevron.animate().rotation(angle).setDuration(170L)
                    .setInterpolator(DecelerateInterpolator()).start()
            } else {
                chevron.rotation = angle
            }
        }
    }

    /**
     * Closes the open group once a choice is made.
     *
     * Picking a chip is the end of that interaction, and leaving the group open
     * afterwards means every selection permanently costs the height of the
     * group that made it.
     */
    private fun collapseAfterChoice(root: View) {
        setExpanded(root, null, open = false, animate = true)
        // The row that just closed has to be showing the choice that closed it.
        syncExpanderValues(root)
    }

    /** The value shown on each collapsed row. */
    private fun syncExpanderValues(root: View) {
        root.findViewById<TextView>(R.id.tvScaleValue).text =
            if (profile.engine.usesNetwork) profile.aiScale.label
            else context.getString(R.string.menu_group_value_na)
        root.findViewById<TextView>(R.id.tvEngineValue).text = profile.engine.label(context)
        root.findViewById<TextView>(R.id.tvMaskValue).text = profile.maskType.label(context)
    }

    /**
     * Reflects the selected glass into the controls that belong to it.
     *
     * The scanline slider is disabled under a panel rather than hidden. A
     * scanline on an LCD is not a matter of taste, it is a beam profile on a
     * display that has no beam - the shader ignores it outright - and a control
     * that silently does nothing reads exactly like a bug. Greyed out says the
     * setting still exists and this display cannot have it.
     */
    private fun syncRetroControls(root: View) {
        val panel = profile.maskType.isPanel

        root.findViewById<TextView>(R.id.tvLcdGridLabel).text =
            gridLabel(profile.maskType, profile.lcdGridIntensity)
        root.findViewById<SeekBar>(R.id.seekbarLcdGrid).progress =
            (profile.lcdGridIntensity * 100).toInt()

        root.findViewById<SeekBar>(R.id.seekbarScanline).apply {
            isEnabled = !panel
            alpha = if (panel) 0.4f else 1.0f
        }
        root.findViewById<TextView>(R.id.tvScanlineLabel).alpha = if (panel) 0.4f else 1.0f

        root.findViewById<View>(R.id.groupPanelControls).visibility =
            if (panel) View.VISIBLE else View.GONE
        root.findViewById<TextView>(R.id.tvPanelGlareLabel).text =
            context.getString(R.string.menu_panel_glare, (profile.panelGlare * 100).toInt())
        root.findViewById<SeekBar>(R.id.seekbarPanelGlare).progress =
            (profile.panelGlare * 100).toInt()
        root.findViewById<TextView>(R.id.tvPanelGhostLabel).text =
            context.getString(R.string.menu_panel_ghost, (profile.panelGhost * 100).toInt())
        root.findViewById<SeekBar>(R.id.seekbarPanelGhost).progress =
            (profile.panelGhost * 100).toInt()
    }

    /**
     * Writes the current capture window into RetroArch's per-core overrides.
     * The main retroarch.cfg is unreachable on Android 11+ (it lives under
     * Android/data), so overrides are the only writable path.
     */
    private fun applyRetroArchConfig() {
        if (!RetroArchConfigManager.hasAllFilesAccess()) {
            Toast.makeText(context, R.string.toast_need_all_files_main, Toast.LENGTH_LONG).show()
            context.startActivity(RetroArchConfigManager.allFilesAccessIntent(context))
            return
        }

        val manager = RetroArchConfigManager(context)
        if (manager.findConfigRoot() == null) {
            Toast.makeText(context, R.string.toast_no_ra_config_dir, Toast.LENGTH_LONG).show()
            return
        }

        val folders = manager.coreFoldersFor(profile.console)
        if (folders.isEmpty()) {
            Toast.makeText(
                context,
                context.getString(R.string.toast_no_core_dir_for, profile.console.label(context)),
                Toast.LENGTH_LONG
            ).show()
            return
        }

        // Never write without a snapshot in place. The service takes one at
        // startup; this is the last-chance check.
        val backup = manager.ensureFreshBackup()
        if (!backup.ok) {
            Toast.makeText(context, context.getString(R.string.toast_backup_failed, backup.message), Toast.LENGTH_LONG).show()
            return
        }

        val result = manager.applyViewport(
            folders,
            profile.console.nativeWidth * profile.sourceScale,
            profile.console.nativeHeight * profile.sourceScale,
            profile.sourceCorner.biasX,
            profile.sourceCorner.biasY,
            profile.disableRaShader
        )

        if (result.ok) {
            // The emulator is about to draw at a different size/place, so any
            // previously measured capture window is now wrong. Keeping it would
            // silently sample the wrong area and look like the picture "moved".
            invalidateDetectedWindow()
        }
        Toast.makeText(
            context,
            if (result.ok) context.getString(R.string.toast_config_written, result.message) else result.message,
            Toast.LENGTH_LONG
        ).show()
    }

    /**
     * Measures where the emulator is really drawing and locks the capture
     * window onto it. Beats predicting the position: RetroArch's placement
     * depends on its video driver, its integer-scaling mode and whatever the
     * repack's own overrides do.
     */
    fun detectSourceWindow(silent: Boolean = false) {
        if (!silent) Toast.makeText(context, R.string.toast_detecting, Toast.LENGTH_SHORT).show()

        // Our own floating windows are part of the captured screen too - the
        // ball is a bright round blob and the detector happily locked onto it.
        // Take them off screen for the measurement.
        val ballWasVisible = floatingBallView?.isAttachedToWindow == true
        val menuWasVisible = isMenuShowing
        hideOwnWindowsForDetection()

        // Native size, NOT native*sourceScale: the emulator may be drawing at
        // any integer multiple and the detector tries them all.
        nativeBridge.nativeRequestSourceDetection(
            profile.console.nativeWidth,
            profile.console.nativeHeight
        )

        val rect = IntArray(4)
        var attempts = 0
        val poll = object : Runnable {
            override fun run() {
                if (nativeBridge.nativeGetDetectedRect(rect)) {
                    val detected = android.graphics.Rect(
                        rect[0], rect[1], rect[0] + rect[2], rect[1] + rect[3]
                    )
                    /*
                     * A window covering the whole screen is not a capture
                     * window - it is RetroArch drawing full screen because the
                     * viewport override has not taken effect.
                     *
                     * §10.2's aspect-ratio gate rejects the menu case, and
                     * cannot reject this one: a 4:3 console on a 4:3 panel is
                     * an exact integer multiple of itself at full screen, so
                     * 1280x960 reads as a perfectly good 4x PlayStation window.
                     * Accepting it sets source equal to output, and with
                     * protect on, the entire output is discarded - the enhancer
                     * draws nothing at all and the screen shows RetroArch's own
                     * picture, with no error anywhere saying why.
                     *
                     * Refusing says which of the two actually went wrong.
                     */
                    val screenArea = screenWidth.toLong() * screenHeight
                    if (detected.width().toLong() * detected.height() > screenArea * 9 / 10) {
                        Log.w(TAG, "detected ${detected.width()}x${detected.height()}" +
                            " - that is the whole screen, so RetroArch is not in" +
                            " its viewport; refusing it")
                        restoreOwnWindowsAfterDetection(ballWasVisible, menuWasVisible)
                        if (!silent) {
                            Toast.makeText(
                                context,
                                context.getString(R.string.toast_detect_fullscreen),
                                Toast.LENGTH_LONG
                            ).show()
                        }
                        return
                    }
                    profile.detectedSourceRect = detected
                    applyRenderProfile()
                    restoreOwnWindowsAfterDetection(ballWasVisible, menuWasVisible)
                    if (!silent) {
                        Toast.makeText(
                            context,
                            context.getString(R.string.toast_detect_locked, detected.width(), detected.height(), detected.left, detected.top),
                            Toast.LENGTH_LONG
                        ).show()
                    }
                    return
                }
                if (++attempts < 20) {
                    mainHandler.postDelayed(this, 150)
                } else {
                    restoreOwnWindowsAfterDetection(ballWasVisible, menuWasVisible)
                    if (!silent) {
                        Toast.makeText(
                            context,
                            context.getString(R.string.toast_detect_failed),
                            Toast.LENGTH_LONG
                        ).show()
                    }
                }
            }
        }
        mainHandler.postDelayed(poll, 300)
    }

    private fun hideOwnWindowsForDetection() {
        menuView?.let { if (it.isAttachedToWindow) windowManager.removeView(it) }
        floatingBallView?.let { if (it.isAttachedToWindow) windowManager.removeView(it) }
        edgeTabView?.let { if (it.isAttachedToWindow) windowManager.removeView(it) }
    }

    private fun restoreOwnWindowsAfterDetection(ballWasVisible: Boolean, menuWasVisible: Boolean) {
        if (ballWasVisible || isBallHidden) showFloatingBall()
        if (menuWasVisible) {
            menuView?.let { if (!it.isAttachedToWindow) windowManager.addView(it, menuParams) }
            isMenuShowing = true
            }
        isBallHidden = false
        resetAutoHideTimer()
    }

    /** Drops a measured capture window that no longer matches the config. */
    private fun invalidateDetectedWindow() {
        if (profile.detectedSourceRect == null) return
        profile.detectedSourceRect = null
        applyRenderProfile()
    }

    fun clearDetectedWindow() {
        profile.detectedSourceRect = null
        applyRenderProfile()
        Toast.makeText(context, R.string.toast_corner_restored, Toast.LENGTH_SHORT).show()
    }

    private fun restoreRetroArchConfig() {
        if (!RetroArchConfigManager.hasAllFilesAccess()) {
            Toast.makeText(context, R.string.toast_need_all_files, Toast.LENGTH_LONG).show()
            return
        }
        // Restores from the newest snapshot and KEEPS it, so repeated
        // apply/restore cycles never run out of a safety net.
        val result = RetroArchConfigManager(context).restoreFromLatestBackup()
        // Restoring changes the emulator's layout back, so the lock is stale too.
        if (result.ok) invalidateDetectedWindow()
        Toast.makeText(context, result.message, Toast.LENGTH_LONG).show()
    }

    /** Output pixels covering one game pixel - both retro effects scale with it. */
    private fun outputPixelsPerGamePixel(): Float {
        // From the measured size when we have one: the retro effects are scaled
        // by this, and with the picture coming from the emulator the declared
        // console's dimensions are not what is on screen.
        nativeSizeOverride?.let { (w, h) -> return outputMultiple(w, h).toFloat() }
        val out = profile.getOutputRect(screenWidth, screenHeight)
        if (profile.console.nativeWidth <= 0) return 0f
        return minOf(
            out.width().toFloat() / profile.console.nativeWidth,
            out.height().toFloat() / profile.console.nativeHeight
        )
    }

    private fun applyRenderProfile() {
        nativeBridge.nativeSetMaskType(profile.maskType.id)
        nativeBridge.nativeSetPanel(profile.panelGlare, profile.panelGhost)
        nativeBridge.nativeSetHd2d(profile.hd2dEnabled, profile.hd2dStrength)
        nativeBridge.nativeSetDof(profile.dofStrength)
        nativeBridge.nativeSetBloom(profile.bloomStrength)
        val (nativeW, nativeH) = nativeSizeOverride
            ?: (profile.console.nativeWidth to profile.console.nativeHeight)
        nativeBridge.nativeSetRenderConfig(
            profile.isAiEnabled,
            nativeW,
            nativeH,
            profile.scanlineIntensity,
            profile.lcdGridIntensity
        )
        ProfilePreference.save(context, profile)
        // The service owns the geometry push: it knows the real screen size
        // of the overlay surface.
        onProfileChanged(profile)
    }

    private fun toggleMenu() {
        if (isMenuShowing) hideMenu() else showMenu()
    }

    fun showMenu() {
        if (isMenuShowing) return
        mainHandler.removeCallbacks(autoHideRunnable)
        if (isBallHidden) wakeBallFromEdge()
        isMenuShowing = true

        positionMenuAwayFromSource()
        menuView?.let {
            if (!it.isAttachedToWindow) windowManager.addView(it, menuParams)
        }
        mainHandler.post(hudUpdateRunnable)
    }

    /**
     * The menu is a normal window, so MediaProjection captures it like anything
     * else. If it overlaps the capture window even by a few pixels, that sliver
     * gets sampled and blown up across the output - it looks like a ghostly
     * reflection of the menu inside the game picture. So park the menu in the
     * corner opposite the capture window.
     */
    private fun positionMenuAwayFromSource() {
        val src = profile.getSourceRect(screenWidth, screenHeight)
        val onRight = src.centerX() > screenWidth / 2
        val onBottom = src.centerY() > screenHeight / 2

        menuParams.gravity = (if (onRight) Gravity.START else Gravity.END) or
                (if (onBottom) Gravity.TOP else Gravity.BOTTOM)
        menuParams.x = dp(8)
        menuParams.y = dp(8)

        // Keep it clear of the capture window's band as well as beside it.
        val freeHeight = if (onBottom) src.top - dp(16) else screenHeight - src.bottom - dp(16)
        val freeWidth = if (onRight) src.left - dp(16) else screenWidth - src.right - dp(16)
        val wanted = (screenWidth * 0.82f).toInt().coerceIn(dp(300), dp(420))

        menuParams.width = if (freeWidth > dp(280)) minOf(wanted, freeWidth) else wanted
        menuParams.height = maxOf(freeHeight, (screenHeight * 0.6f).toInt())
            .coerceAtMost((screenHeight * 0.92f).toInt())

        if (menuView?.isAttachedToWindow == true) {
            windowManager.updateViewLayout(menuView, menuParams)
        }
    }

    private fun hideMenu() {
        if (!isMenuShowing) return
        isMenuShowing = false
        mainHandler.removeCallbacks(hudUpdateRunnable)

        menuView?.let {
            if (it.isAttachedToWindow) windowManager.removeView(it)
        }
        resetAutoHideTimer()
    }

    /**
     * The calibration button's label IS its output.
     *
     * Reports min / median / max, in that order of importance. The minimum is
     * the answer - by the end of a 3 s back-to-back burst the GPU is at its top
     * clock and nothing else is interleaved, so the fastest run is the network's
     * real cost on this frame size. The spread to the maximum says how much of
     * the burst was spent still climbing.
     *
     * Driven off the same 500 ms stats poll as the HUD, so a run that finishes
     * while the menu is closed still shows its result when it is reopened.
     */
    private fun updateCalibrateButtonText(stats: FloatArray) {
        val button = calibrateButton ?: return
        val floorMs = stats[9]
        val state = stats[10].toInt()
        val bestMs = stats[11]
        val runMinMs = stats[12]
        val medMs = stats[13]
        val runs = stats[15].toInt()
        val floor = if (floorMs > 0.01f) context.getString(R.string.calibrate_live, floorMs)
                    else context.getString(R.string.calibrate_live_none)
        button.text = when {
            state == 1 -> context.getString(R.string.calibrate_running)
            state == 2 && runs > 0 ->
                context.getString(R.string.calibrate_done, bestMs, floor, runMinMs, medMs, runs)
            else -> context.getString(R.string.calibrate_idle, floor)
        }
    }

    private fun updateHudStats() {
        val stats = FloatArray(16)
        if (!nativeBridge.nativeGetPerformanceStats(stats)) return

        val (fps, captureMs, aiMs, renderMs) = stats.toList()
        val swapMs = stats[4]
        updateCalibrateButtonText(stats)
        floatingBallView?.findViewById<TextView>(R.id.tvBallFps)?.text = "%.0f".format(fps)
        // Which backend ncnn actually landed on. Asking for the GPU does not
        // guarantee getting it - with no Vulkan device it silently falls back
        // to CPU, and a cost that looks alarming on the GPU is simply expected
        // on two big cores. Showing it here beats grepping logcat at load time.
        val backend = when (stats[5].toInt()) {
            1 -> "GPU/Vulkan"
            0 -> "CPU/NEON"
            else -> null
        }
        // AI runs on its own thread and the swap blocks on vsync, so neither
        // belongs in the frame's work cost - reporting them together would
        // make a vsync-limited pipeline look compute-bound.
        //
        // ONE number, and it is the rolling median rather than the last result.
        //
        // The floor, p95 and the GPU/CPU split are all still computed - they
        // are what the calibration button reports and what any future
        // investigation needs - but they do not belong here. A player reading
        // this line wants to know roughly what the enhancement costs; five
        // figures with three different statistical meanings is a debugging
        // surface, and putting a debugging surface in the player's menu makes
        // it worse for both audiences.
        val aiText = if (aiMs > 0.01f) {
            val suffix = if (backend != null) {
                context.getString(R.string.hud_ai_async_backend, backend)
            } else {
                context.getString(R.string.hud_ai_async)
            }
            context.getString(R.string.hud_ai, aiMs, suffix)
        } else {
            context.getString(R.string.hud_ai_off)
        }
        menuView?.findViewById<TextView>(R.id.tvPerformanceHud)?.text =
            context.getString(R.string.hud_fps, fps) + "\n" +
                    context.getString(
                        R.string.hud_gpu, captureMs + renderMs, captureMs, renderMs, swapMs
                    ) + "\n" + aiText
    }

    fun release() {
        // Let an in-flight load finish rather than killing the thread mid
        // ncnn::Net construction; the service's own teardown already waits on
        // the pipeline before the renderer goes away.
        engineExecutor.shutdown()
        isAutoCapturing = false
        captureExecutor.shutdown()
        mainHandler.removeCallbacksAndMessages(null)
        floatingBallView?.let { if (it.isAttachedToWindow) windowManager.removeView(it) }
        edgeTabView?.let { if (it.isAttachedToWindow) windowManager.removeView(it) }
        menuView?.let { if (it.isAttachedToWindow) windowManager.removeView(it) }
        floatingBallView = null
        edgeTabView = null
        menuView = null
        // Held children go with the menu they belong to; keeping them would be
        // a reference into a removed view hierarchy for the rest of the process.
        captureButton = null
        autoCaptureButton = null
        calibrateButton = null
    }
}
