package com.lar.runner

import android.app.Activity
import android.app.ActivityManager
import android.content.ClipboardManager
import android.content.Context
import android.content.SharedPreferences
import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.Path
import android.graphics.RectF
import android.graphics.Typeface
import android.graphics.drawable.GradientDrawable
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.text.InputType
import android.util.Log
import android.util.TypedValue
import android.view.Choreographer
import android.view.Gravity
import android.view.HapticFeedbackConstants
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.Surface
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.View
import android.view.ViewGroup
import android.view.WindowInsets
import android.view.WindowManager
import android.view.inputmethod.BaseInputConnection
import android.view.inputmethod.EditorInfo
import android.view.inputmethod.InputConnection
import android.view.inputmethod.InputMethodManager
import android.widget.FrameLayout
import android.widget.HorizontalScrollView
import android.widget.LinearLayout
import android.widget.TextView
import com.lar.runner.runtime.InputMode
import com.lar.runner.wayland.KeyMapper
import com.lar.runner.wayland.WaylandBridge
import kotlin.math.abs
import kotlin.math.hypot
import kotlin.math.min

class WaylandWindowActivity : Activity(), WaylandBridge.WindowActivityCallbacks {
    companion object {
        private const val TAG = "WaylandWindowActivity"
        const val EXTRA_WINDOW_ID = "lar.window_id"
        const val EXTRA_TITLE = "lar.window_title"
        const val EXTRA_INPUT_MODE = "lar.input_mode"

        const val UI_PREFS = "lar_ui_prefs"
        const val PREF_INPUT_MODE = "input_mode"
        const val PREF_FLOATING_KB_BTN = "floating_kb_button"
        const val PREF_DISPLAY_SCALE_PCT = "display_scale_pct"
        private const val PREF_EDGE_HANDLE_Y_FRAC = "edge_handle_y_frac"

        fun computeScaledDimension(physicalPx: Int, scalePct: Int): Int {
            if (physicalPx <= 0) return physicalPx
            val pct = scalePct.coerceIn(50, 100)
            if (pct >= 100) return physicalPx
            val scaled = ((physicalPx.toLong() * pct) / 100L).toInt().coerceAtLeast(320)
            // Keep dimensions even for clean YUV/GPU alignment.
            return scaled and 1.inv()
        }

        private const val AUTO_CLOSE_BAR_MS = 180L
    }

    private val uiHandler = Handler(Looper.getMainLooper())
    private lateinit var prefs: SharedPreferences

    private var windowId: Long = -1L
    private lateinit var rootContainer: FrameLayout
    private lateinit var surfaceView: WaylandSurfaceView
    private lateinit var cursorOverlay: CursorOverlayView

    // Draggable right-edge handle + sleek 2-row floating controls dock with pinned ✕ close
    private lateinit var edgeHandle: View
    private lateinit var controlsDock: View
    private lateinit var floatingKbBtn: TextView
    private lateinit var inputModeBtn: TextView
    private lateinit var barKeyboardBtn: TextView
    private lateinit var rightClickBtn: TextView
    private lateinit var ctrlBtn: TextView
    private lateinit var altBtn: TextView

    private var inputMode: InputMode = InputMode.TOUCH
    private var showFloatingKbButton = false
    private var displayScalePct = 100
    private var barOpen = false
    private var keyboardOpen = false
    private var topInsetPx = 0
    private var bottomInsetPx = 0
    private var edgeHandleYFrac = 0.34f
    private var vsyncActive = false
    private val vsyncCallback = object : Choreographer.FrameCallback {
        override fun doFrame(frameTimeNanos: Long) {
            if (!vsyncActive) return
            WaylandBridge.onVsync()
            Choreographer.getInstance().postFrameCallback(this)
        }
    }

    private var stickyCtrl = false
    private var stickyAlt = false

    private val autoCloseBarRunnable = Runnable {
        if (barOpen && !keyboardOpen) {
            setBarOpen(false)
        }
    }

    private fun dp(v: Int): Int = TypedValue.applyDimension(
        TypedValue.COMPLEX_UNIT_DIP,
        v.toFloat(),
        resources.displayMetrics
    ).toInt()

    private fun dpF(v: Float): Float = TypedValue.applyDimension(
        TypedValue.COMPLEX_UNIT_DIP,
        v,
        resources.displayMetrics
    )

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)

        windowId = intent.getLongExtra(EXTRA_WINDOW_ID, -1L)
        if (windowId <= 0L) {
            Log.e(TAG, "Invalid windowId=$windowId, finishing")
            finish()
            return
        }

        prefs = getSharedPreferences(UI_PREFS, Context.MODE_PRIVATE)
        val extraMode = intent.getStringExtra(EXTRA_INPUT_MODE)
        inputMode = InputMode.fromCli(extraMode ?: prefs.getString(PREF_INPUT_MODE, InputMode.TOUCH.cliValue))
        showFloatingKbButton = prefs.getBoolean(PREF_FLOATING_KB_BTN, false)
        displayScalePct = prefs.getInt(PREF_DISPLAY_SCALE_PCT, 100).coerceIn(50, 100)
        edgeHandleYFrac = prefs.getFloat(PREF_EDGE_HANDLE_Y_FRAC, 0.34f).coerceIn(0.14f, 0.80f)

        window.addFlags(WindowManager.LayoutParams.FLAG_DRAWS_SYSTEM_BAR_BACKGROUNDS)
        window.statusBarColor = Color.BLACK
        window.navigationBarColor = Color.BLACK
        configureHighRefreshRateWindow()

        val initialTitle = WaylandBridge.registerActivity(windowId, this)
        updateWindowTitle(intent.getStringExtra(EXTRA_TITLE) ?: initialTitle)

        // Full-screen unobstructed viewport — zero permanent toolbars blocking the Linux app.
        rootContainer = FrameLayout(this).apply {
            setBackgroundColor(Color.BLACK)
        }

        cursorOverlay = CursorOverlayView(this)
        surfaceView = WaylandSurfaceView(
            context = this,
            windowId = windowId,
            getInputMode = { inputMode },
            getDisplayScalePct = { displayScalePct },
            cursorOverlay = cursorOverlay,
            consumeStickyMods = { consumeStickyMods() },
            onSurfaceTouchDown = {
                // Tapping outside on the Linux app while the keyboard is closed effortlessly dismisses the dock.
                if (barOpen && !keyboardOpen) {
                    setBarOpen(false)
                }
            }
        )

        rootContainer.addView(
            surfaceView,
            FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT
            )
        )
        rootContainer.addView(
            cursorOverlay,
            FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT
            )
        )

        // Subtle thumb-reachable draggable handle on the right edge (never covers top titlebars or bottom nav).
        edgeHandle = buildRightEdgeHandle()
        rootContainer.addView(
            edgeHandle,
            FrameLayout.LayoutParams(dp(22), dp(64), Gravity.TOP or Gravity.END)
        )

        // Floating 2-row controls dock with pinned primary row (✕ is ALWAYS visible, zero scrolling needed).
        controlsDock = buildFloatingControlsDock()
        controlsDock.visibility = View.GONE
        rootContainer.addView(
            controlsDock,
            FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
                Gravity.TOP or Gravity.CENTER_HORIZONTAL
            ).apply {
                leftMargin = dp(12)
                rightMargin = dp(12)
            }
        )

        floatingKbBtn = buildFloatingKeyboardButton()
        rootContainer.addView(
            floatingKbBtn,
            FrameLayout.LayoutParams(dp(44), dp(44), Gravity.BOTTOM or Gravity.END).apply {
                rightMargin = dp(14)
                bottomMargin = dp(18)
            }
        )

        rootContainer.setOnApplyWindowInsetsListener { v, insets ->
            val (top, bottom) = computeInsets(insets)
            if (top != topInsetPx || bottom != bottomInsetPx) {
                topInsetPx = top
                bottomInsetPx = bottom
                positionOverlays()
            }
            v.onApplyWindowInsets(insets)
        }
        rootContainer.addOnLayoutChangeListener { _, _, _, _, _, _, _, _, _ ->
            positionOverlays()
        }

        setContentView(rootContainer)
        updateInputModeUi()
        updateOverlayVisibility()
        surfaceView.requestFocus()
        syncAndroidClipboardToWayland()
    }

    private fun computeInsets(insets: WindowInsets): Pair<Int, Int> {
        var top = 0
        var bottom = 0
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            val sys = insets.getInsetsIgnoringVisibility(
                WindowInsets.Type.statusBars() or WindowInsets.Type.displayCutout()
            )
            top = sys.top
            bottom = insets.getInsetsIgnoringVisibility(WindowInsets.Type.navigationBars()).bottom
        } else {
            @Suppress("DEPRECATION")
            top = insets.systemWindowInsetTop
            @Suppress("DEPRECATION")
            bottom = insets.systemWindowInsetBottom
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
                val cut = insets.displayCutout
                if (cut != null && cut.safeInsetTop > top) {
                    top = cut.safeInsetTop
                }
            }
        }
        return top to bottom
    }

    private fun positionOverlays() {
        val totalH = rootContainer.height.takeIf { it > 0 } ?: resources.displayMetrics.heightPixels
        val usableTop = topInsetPx + dp(56)
        val usableBottom = (totalH - bottomInsetPx - dp(96)).coerceAtLeast(usableTop + 1)
        val targetY = (usableTop + ((usableBottom - usableTop) * edgeHandleYFrac)).toInt()
            .coerceIn(usableTop, usableBottom)

        (edgeHandle.layoutParams as? FrameLayout.LayoutParams)?.let { lp ->
            if (lp.topMargin != targetY) {
                lp.topMargin = targetY
                edgeHandle.layoutParams = lp
            }
        }
        (controlsDock.layoutParams as? FrameLayout.LayoutParams)?.let { lp ->
            val dockTop = topInsetPx + dp(8)
            if (lp.topMargin != dockTop) {
                lp.topMargin = dockTop
                controlsDock.layoutParams = lp
            }
        }
    }

    /**
     * Ultra-minimal edge tab on the right screen border (thumb-reachable, never collides with
     * Linux app titlebars at the top or Android gesture bar at the bottom).
     * - Tap or swipe left: opens the controls dock.
     * - Drag vertically: repositions the tab along the right edge and saves its position.
     */
    private fun buildRightEdgeHandle(): View {
        val zone = FrameLayout(this).apply {
            contentDescription = "Open Linux controls"
            isFocusable = false
            isFocusableInTouchMode = false
        }
        val tab = FrameLayout(this).apply {
            val r = dpF(8f)
            background = GradientDrawable().apply {
                setColor(Color.argb(210, 18, 18, 24))
                cornerRadii = floatArrayOf(r, r, 0f, 0f, 0f, 0f, r, r)
                setStroke(dp(1), Color.argb(60, 255, 255, 255))
            }
        }
        val grip = View(this).apply {
            background = GradientDrawable().apply {
                setColor(Color.argb(185, 255, 255, 255))
                cornerRadius = dpF(2f)
            }
        }
        tab.addView(grip, FrameLayout.LayoutParams(dp(3), dp(22), Gravity.CENTER))
        zone.addView(tab, FrameLayout.LayoutParams(dp(10), dp(48), Gravity.CENTER_VERTICAL or Gravity.END))

        var downX = 0f
        var downY = 0f
        var startTopMargin = 0
        var draggingVertically = false
        var openedBySwipe = false
        val slop = dpF(10f)
        val swipeInThreshold = dpF(18f)

        zone.setOnTouchListener { v, ev ->
            when (ev.actionMasked) {
                MotionEvent.ACTION_DOWN -> {
                    downX = ev.rawX
                    downY = ev.rawY
                    startTopMargin = (v.layoutParams as? FrameLayout.LayoutParams)?.topMargin ?: 0
                    draggingVertically = false
                    openedBySwipe = false
                    true
                }
                MotionEvent.ACTION_MOVE -> {
                    val dx = ev.rawX - downX
                    val dy = ev.rawY - downY
                    if (!draggingVertically && !openedBySwipe && dx <= -swipeInThreshold && abs(dx) > abs(dy)) {
                        openedBySwipe = true
                        v.performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP)
                        setBarOpen(true)
                    } else if (!openedBySwipe && (draggingVertically || (abs(dy) > slop && abs(dy) > abs(dx)))) {
                        draggingVertically = true
                        val totalH = rootContainer.height.takeIf { it > 0 } ?: resources.displayMetrics.heightPixels
                        val minY = topInsetPx + dp(56)
                        val maxY = (totalH - bottomInsetPx - dp(96)).coerceAtLeast(minY + 1)
                        val newY = (startTopMargin + dy.toInt()).coerceIn(minY, maxY)
                        (v.layoutParams as? FrameLayout.LayoutParams)?.let { lp ->
                            lp.topMargin = newY
                            v.layoutParams = lp
                        }
                        edgeHandleYFrac = (newY - minY).toFloat() / (maxY - minY).toFloat()
                    }
                    true
                }
                MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                    if (draggingVertically) {
                        prefs.edit().putFloat(PREF_EDGE_HANDLE_Y_FRAC, edgeHandleYFrac).apply()
                    } else if (!openedBySwipe && ev.actionMasked == MotionEvent.ACTION_UP) {
                        v.performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP)
                        setBarOpen(true)
                    }
                    true
                }
                else -> false
            }
        }
        return zone
    }

    /**
     * Compact 2-row Material 3 floating dock:
     * - Row 1 (pinned, non-scrolling): Touch/Mouse toggle, ⌨ Keyboard, R-Click, Paste, and a prominent ✕ close button.
     * - Row 2 (scrollable strip): Esc, Tab, Ctrl, Alt, Arrow keys, Home, End.
     * Can be dismissed via ✕, swiping up/right on the dock, tapping outside on the app, or pressing Back.
     */
    private fun buildFloatingControlsDock(): View {
        val swipeDismiss = dpF(24f)
        val dock = object : LinearLayout(this) {
            private var downX = 0f
            private var downY = 0f
            override fun onInterceptTouchEvent(ev: MotionEvent): Boolean {
                when (ev.actionMasked) {
                    MotionEvent.ACTION_DOWN -> {
                        downX = ev.rawX
                        downY = ev.rawY
                    }
                    MotionEvent.ACTION_MOVE -> {
                        val dx = ev.rawX - downX
                        val dy = ev.rawY - downY
                        if (dy <= -swipeDismiss && abs(dy) > abs(dx)) {
                            closeBar()
                            return true
                        }
                    }
                }
                return super.onInterceptTouchEvent(ev)
            }
        }.apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(10), dp(8), dp(10), dp(8))
            elevation = dpF(12f)
            background = GradientDrawable().apply {
                setColor(Color.argb(242, 18, 18, 24))
                cornerRadius = dpF(20f)
                setStroke(dp(1), Color.argb(55, 255, 255, 255))
            }
        }

        fun makeChip(
            label: String,
            bgColor: Int = Color.parseColor("#2A2A35"),
            padH: Int = 11,
            onClick: () -> Unit
        ): TextView = TextView(this).apply {
            text = label
            textSize = 12f
            setTypeface(Typeface.SANS_SERIF, Typeface.BOLD)
            setTextColor(Color.parseColor("#F2F2F7"))
            gravity = Gravity.CENTER
            isFocusable = false
            isFocusableInTouchMode = false
            background = roundedChip(bgColor)
            setPadding(dp(padH), dp(8), dp(padH), dp(8))
            setOnClickListener {
                it.performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP)
                surfaceView.requestFocus()
                onClick()
            }
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT,
                ViewGroup.LayoutParams.WRAP_CONTENT
            ).apply {
                rightMargin = dp(6)
            }
        }

        // Row 1: Pinned primary actions — ✕ is ALWAYS visible on the right!
        val primaryRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
        }

        inputModeBtn = makeChip("Touch", padH = 13) {
            toggleInputModeFromBar()
        }
        primaryRow.addView(inputModeBtn)

        barKeyboardBtn = makeChip("⌨", padH = 13) {
            setKeyboardOpen(!keyboardOpen)
        }
        primaryRow.addView(barKeyboardBtn)

        rightClickBtn = makeChip("R-Click", Color.parseColor("#3E3259"), padH = 11) {
            surfaceView.emitTrackpadRightClick()
        }
        primaryRow.addView(rightClickBtn)

        val pasteBtn = makeChip("Paste", Color.parseColor("#243A59"), padH = 11) {
            pasteFromAndroidClipboard(typeFallback = false)
        }
        pasteBtn.setOnLongClickListener {
            surfaceView.requestFocus()
            pasteFromAndroidClipboard(typeFallback = true)
            true
        }
        primaryRow.addView(pasteBtn)

        primaryRow.addView(View(this), LinearLayout.LayoutParams(0, 1, 1f))

        val closeBtn = TextView(this).apply {
            text = "✕"
            textSize = 13f
            setTypeface(Typeface.SANS_SERIF, Typeface.BOLD)
            setTextColor(Color.parseColor("#FFDAD6"))
            gravity = Gravity.CENTER
            isFocusable = false
            isFocusableInTouchMode = false
            background = roundedChip(Color.parseColor("#5C252C"))
            setPadding(dp(13), dp(8), dp(13), dp(8))
            setOnClickListener {
                it.performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP)
                closeBar()
            }
        }
        primaryRow.addView(closeBtn)
        dock.addView(primaryRow)

        // Row 2: Compact scrollable Linux/terminal keys
        val keysRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(0, dp(7), 0, 0)
        }
        keysRow.addView(makeChip("Esc") { sendKeyTap(1) })
        keysRow.addView(makeChip("Tab") { sendKeyTap(15) })

        ctrlBtn = makeChip("Ctrl") {
            stickyCtrl = !stickyCtrl
            updateModifierVisuals()
        }
        keysRow.addView(ctrlBtn)

        altBtn = makeChip("Alt") {
            stickyAlt = !stickyAlt
            updateModifierVisuals()
        }
        keysRow.addView(altBtn)

        keysRow.addView(makeChip("←") { sendKeyTap(105) })
        keysRow.addView(makeChip("↓") { sendKeyTap(108) })
        keysRow.addView(makeChip("↑") { sendKeyTap(103) })
        keysRow.addView(makeChip("→") { sendKeyTap(106) })
        keysRow.addView(makeChip("Home") { sendKeyTap(102) })
        keysRow.addView(makeChip("End") { sendKeyTap(107) })

        val keysScroll = HorizontalScrollView(this).apply {
            isHorizontalScrollBarEnabled = false
            isFocusable = false
            isFocusableInTouchMode = false
            addView(keysRow)
        }
        dock.addView(keysScroll)

        return dock
    }

    private fun buildFloatingKeyboardButton(): TextView = TextView(this).apply {
        text = "⌨"
        textSize = 18f
        gravity = Gravity.CENTER
        setTextColor(Color.WHITE)
        isFocusable = false
        isFocusableInTouchMode = false
        background = GradientDrawable().apply {
            setColor(Color.argb(204, 28, 28, 30))
            cornerRadius = dpF(22f)
            setStroke(dp(1), Color.argb(55, 255, 255, 255))
        }
        setOnClickListener {
            it.performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP)
            setKeyboardOpen(!keyboardOpen)
        }
    }

    private fun toggleInputModeFromBar() {
        inputMode = if (inputMode == InputMode.TOUCH) InputMode.TRACKPAD else InputMode.TOUCH
        prefs.edit().putString(PREF_INPUT_MODE, inputMode.cliValue).apply()
        WaylandBridge.nextWindowInputMode = inputMode
        updateInputModeUi()
        if (!keyboardOpen) {
            uiHandler.removeCallbacks(autoCloseBarRunnable)
            uiHandler.postDelayed(autoCloseBarRunnable, AUTO_CLOSE_BAR_MS)
        }
    }

    private fun setBarOpen(open: Boolean) {
        uiHandler.removeCallbacks(autoCloseBarRunnable)
        if (!open) {
            closeBar()
            return
        }
        barOpen = true
        controlsDock.visibility = View.VISIBLE
        updateOverlayVisibility()
    }

    private fun closeBar() {
        uiHandler.removeCallbacks(autoCloseBarRunnable)
        if (keyboardOpen) {
            setKeyboardOpen(false)
        }
        barOpen = false
        controlsDock.visibility = View.GONE
        stickyCtrl = false
        stickyAlt = false
        updateModifierVisuals()
        updateOverlayVisibility()
    }

    private fun setKeyboardOpen(open: Boolean) {
        keyboardOpen = open
        val imm = getSystemService(Context.INPUT_METHOD_SERVICE) as InputMethodManager
        if (open) {
            barOpen = true
            controlsDock.visibility = View.VISIBLE
            surfaceView.requestFocus()
            imm.showSoftInput(surfaceView, InputMethodManager.SHOW_IMPLICIT)
        } else {
            imm.hideSoftInputFromWindow(surfaceView.windowToken, 0)
        }
        barKeyboardBtn.background = roundedChip(
            if (keyboardOpen) Color.parseColor("#4F46E5") else Color.parseColor("#2A2A35")
        )
        updateOverlayVisibility()
    }

    private fun updateOverlayVisibility() {
        val visible = barOpen || keyboardOpen
        edgeHandle.visibility = if (visible) View.GONE else View.VISIBLE
        floatingKbBtn.visibility = if (showFloatingKbButton && !visible) View.VISIBLE else View.GONE
    }

    private fun updateInputModeUi() {
        val isTrackpad = inputMode == InputMode.TRACKPAD
        inputModeBtn.text = if (isTrackpad) "↖ Mouse" else "Touch"
        inputModeBtn.background = roundedChip(
            if (isTrackpad) Color.parseColor("#4F46E5") else Color.parseColor("#323240")
        )
        rightClickBtn.visibility = if (isTrackpad) View.VISIBLE else View.GONE
        cursorOverlay.setCursorVisible(isTrackpad)
        if (isTrackpad) {
            surfaceView.syncCursorToWayland()
        }
    }

    private fun roundedChip(colorInt: Int): GradientDrawable = GradientDrawable().apply {
        setColor(colorInt)
        cornerRadius = dpF(12f)
    }

    private fun updateModifierVisuals() {
        ctrlBtn.background = roundedChip(
            if (stickyCtrl) Color.parseColor("#4F46E5") else Color.parseColor("#2A2A35")
        )
        altBtn.background = roundedChip(
            if (stickyAlt) Color.parseColor("#4F46E5") else Color.parseColor("#2A2A35")
        )
    }

    private fun consumeStickyMods(): Int {
        var mods = 0
        if (stickyCtrl) mods = mods or KeyMapper.MOD_CTRL
        if (stickyAlt) mods = mods or KeyMapper.MOD_ALT
        if (mods != 0) {
            stickyCtrl = false
            stickyAlt = false
            runOnUiThread { updateModifierVisuals() }
        }
        return mods
    }

    private fun sendKeyTap(evdevCode: Int) {
        if (windowId <= 0L) return
        val mods = consumeStickyMods()
        WaylandBridge.sendKey(windowId, evdevCode, true, mods)
        WaylandBridge.sendKey(windowId, evdevCode, false, mods)
    }

    private fun syncAndroidClipboardToWayland(): String? {
        return try {
            val cm = getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager
            val clip = cm.primaryClip ?: return null
            if (clip.itemCount <= 0) return null
            val text = clip.getItemAt(0).coerceToText(this)?.toString() ?: return null
            if (text.isNotEmpty()) {
                WaylandBridge.setClipboardText(text)
            }
            text
        } catch (_: Throwable) {
            null
        }
    }

    private fun pasteFromAndroidClipboard(typeFallback: Boolean) {
        val text = syncAndroidClipboardToWayland() ?: return
        if (text.isEmpty() || windowId <= 0L) return
        if (typeFallback) {
            for (ch in text) {
                val stroke = KeyMapper.charToKeyStroke(ch) ?: continue
                WaylandBridge.sendKey(windowId, stroke.evdevCode, true, stroke.mods)
                WaylandBridge.sendKey(windowId, stroke.evdevCode, false, stroke.mods)
            }
        } else {
            val titleLower = title?.toString()?.lowercase() ?: ""
            val isTerminal = titleLower.contains("foot") || titleLower.contains("terminal") ||
                titleLower.contains("bash") || titleLower.contains("sh")
            val mods = if (isTerminal) {
                KeyMapper.MOD_CTRL or KeyMapper.MOD_SHIFT
            } else {
                KeyMapper.MOD_CTRL
            }
            WaylandBridge.sendKey(windowId, 47 /* KEY_V */, true, mods)
            WaylandBridge.sendKey(windowId, 47 /* KEY_V */, false, mods)
        }
    }

    private fun configureHighRefreshRateWindow() {
        try {
            val disp = display ?: return
            val active = disp.mode
            val best = disp.supportedModes
                .filter { it.physicalWidth == active.physicalWidth && it.physicalHeight == active.physicalHeight }
                .maxByOrNull { it.refreshRate }
                ?: return
            val lp = window.attributes
            lp.preferredDisplayModeId = best.modeId
            lp.preferredRefreshRate = best.refreshRate
            window.attributes = lp
            Log.i(TAG, "Configured window display mode id=${best.modeId} @ ${"%.1f".format(best.refreshRate)}Hz")
        } catch (t: Throwable) {
            Log.w(TAG, "High refresh rate window setup skipped: ${t.message}")
        }
    }

    override fun onResume() {
        super.onResume()
        WaylandBridge.setForegroundActivity(this)
        val savedMode = InputMode.fromCli(prefs.getString(PREF_INPUT_MODE, inputMode.cliValue))
        if (savedMode != inputMode) {
            inputMode = savedMode
            updateInputModeUi()
        } else if (inputMode == InputMode.TOUCH) {
            cursorOverlay.setCursorVisible(false)
        }
        showFloatingKbButton = prefs.getBoolean(PREF_FLOATING_KB_BTN, false)
        val savedScale = prefs.getInt(PREF_DISPLAY_SCALE_PCT, 100).coerceIn(50, 100)
        if (savedScale != displayScalePct) {
            displayScalePct = savedScale
            surfaceView.applyDisplayScale()
        }
        updateOverlayVisibility()
        if (!vsyncActive) {
            vsyncActive = true
            Choreographer.getInstance().postFrameCallback(vsyncCallback)
        }
    }

    override fun onPause() {
        vsyncActive = false
        Choreographer.getInstance().removeFrameCallback(vsyncCallback)
        WaylandBridge.clearForegroundActivity(this)
        super.onPause()
    }

    override fun onNewIntent(intent: android.content.Intent?) {
        super.onNewIntent(intent)
        intent?.getStringExtra(EXTRA_TITLE)?.takeIf { it.isNotBlank() }?.let {
            updateWindowTitle(it)
        }
        val extraMode = intent?.getStringExtra(EXTRA_INPUT_MODE)
            ?: prefs.getString(PREF_INPUT_MODE, inputMode.cliValue)
        val nextMode = InputMode.fromCli(extraMode)
        if (nextMode != inputMode) {
            inputMode = nextMode
            updateInputModeUi()
        }
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (windowId > 0L) {
            WaylandBridge.setFocus(windowId, hasFocus)
            if (hasFocus) {
                syncAndroidClipboardToWayland()
            }
        }
    }

    @Suppress("DEPRECATION")
    override fun onBackPressed() {
        if (barOpen || keyboardOpen) {
            closeBar()
            return
        }
        super.onBackPressed()
    }

    override fun dispatchKeyEvent(event: KeyEvent): Boolean {
        if (event.keyCode == KeyEvent.KEYCODE_BACK) {
            return super.dispatchKeyEvent(event)
        }
        if (event.action == KeyEvent.ACTION_MULTIPLE && windowId > 0L) {
            val chars = event.characters
            if (!chars.isNullOrEmpty()) {
                for (ch in chars) {
                    val stroke = KeyMapper.charToKeyStroke(ch) ?: continue
                    val mods = stroke.mods or consumeStickyMods()
                    WaylandBridge.sendKey(windowId, stroke.evdevCode, true, mods)
                    WaylandBridge.sendKey(windowId, stroke.evdevCode, false, mods)
                }
                return true
            }
        }
        val evdev = KeyMapper.androidKeyCodeToEvdev(event.keyCode)
        if (evdev != null && windowId > 0L) {
            val baseMods = KeyMapper.androidMetaToXkbMods(event.metaState)
            when (event.action) {
                KeyEvent.ACTION_DOWN -> {
                    val mods = baseMods or consumeStickyMods()
                    WaylandBridge.sendKey(windowId, evdev, true, mods)
                    return true
                }
                KeyEvent.ACTION_UP -> {
                    WaylandBridge.sendKey(windowId, evdev, false, baseMods)
                    return true
                }
            }
        }
        return super.dispatchKeyEvent(event)
    }

    override fun onDestroy() {
        uiHandler.removeCallbacks(autoCloseBarRunnable)
        super.onDestroy()
        if (windowId > 0L) {
            WaylandBridge.unregisterActivity(windowId)
            WaylandBridge.detachSurface(windowId)
            if (isFinishing) {
                WaylandBridge.closeWindow(windowId)
            }
        }
    }

    override fun onTitleChanged(title: String) {
        updateWindowTitle(title)
    }

    override fun onWindowMinimized() {
        moveTaskToBack(true)
    }

    override fun onWindowClosed() {
        finishAndRemoveTask()
    }

    override fun onCursorChanged(bitmap: Bitmap?, hotspotX: Int, hotspotY: Int) {
        cursorOverlay.setLinuxCursorBitmap(bitmap, hotspotX, hotspotY)
    }

    private fun updateWindowTitle(title: String) {
        this.title = title
        @Suppress("DEPRECATION")
        setTaskDescription(ActivityManager.TaskDescription(title))
    }
}

/**
 * Renders the genuine Wayland client cursor surface (`wl_pointer.set_cursor`, e.g. Adwaita
 * arrow / I-beam / hand / resize cursor) at the exact hotspot, falling back to a crisp
 * desktop pointer only when the Linux client has not attached a cursor surface.
 */
private class CursorOverlayView(context: Context) : View(context) {
    private var visibleCursor = false
    private var cursorX = 360f
    private var cursorY = 480f
    private var dragging = false

    private var linuxCursor: Bitmap? = null
    private var hotspotX = 0
    private var hotspotY = 0
    private val bitmapPaint = Paint(Paint.ANTI_ALIAS_FLAG or Paint.FILTER_BITMAP_FLAG)
    private val dstRect = RectF()

    private val fillPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.WHITE
        style = Paint.Style.FILL
    }
    private val strokePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.BLACK
        style = Paint.Style.STROKE
        strokeWidth = 3f
        strokeJoin = Paint.Join.ROUND
    }
    private val dragRingPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.argb(140, 129, 140, 248)
        style = Paint.Style.STROKE
        strokeWidth = 4f
    }
    private val arrowPath = Path()

    init {
        isClickable = false
        isFocusable = false
    }

    fun setCursorVisible(visible: Boolean) {
        visibleCursor = visible
        invalidate()
    }

    fun setLinuxCursorBitmap(bitmap: Bitmap?, hx: Int, hy: Int) {
        linuxCursor = bitmap
        hotspotX = hx
        hotspotY = hy
        invalidate()
    }

    fun updatePosition(x: Float, y: Float, isDragging: Boolean) {
        cursorX = x
        cursorY = y
        dragging = isDragging
        invalidate()
    }

    override fun onDraw(canvas: Canvas) {
        if (!visibleCursor) return
        val x = cursorX
        val y = cursorY

        if (dragging) {
            canvas.drawCircle(x, y, 22f, dragRingPaint)
        }

        val bmp = linuxCursor
        if (bmp != null && !bmp.isRecycled) {
            val scale = (resources.displayMetrics.density * 0.65f).coerceIn(1.0f, 2.2f)
            val left = x - hotspotX * scale
            val top = y - hotspotY * scale
            dstRect.set(left, top, left + bmp.width * scale, top + bmp.height * scale)
            canvas.drawBitmap(bmp, null, dstRect, bitmapPaint)
            return
        }

        val s = (resources.displayMetrics.density * 11f).coerceIn(20f, 38f)
        arrowPath.reset()
        arrowPath.moveTo(x, y)
        arrowPath.lineTo(x, y + s)
        arrowPath.lineTo(x + s * 0.28f, y + s * 0.74f)
        arrowPath.lineTo(x + s * 0.46f, y + s * 1.10f)
        arrowPath.lineTo(x + s * 0.60f, y + s * 1.02f)
        arrowPath.lineTo(x + s * 0.42f, y + s * 0.68f)
        arrowPath.lineTo(x + s * 0.72f, y + s * 0.68f)
        arrowPath.close()

        canvas.drawPath(arrowPath, fillPaint)
        canvas.drawPath(arrowPath, strokePaint)
    }
}

private class WaylandSurfaceView(
    context: Context,
    private val windowId: Long,
    private val getInputMode: () -> InputMode,
    private val getDisplayScalePct: () -> Int,
    private val cursorOverlay: CursorOverlayView,
    private val consumeStickyMods: () -> Int,
    private val onSurfaceTouchDown: () -> Unit
) : SurfaceView(context), SurfaceHolder.Callback {

    private val handler = Handler(Looper.getMainLooper())
    private var surfaceAttached = false
    private var physicalW = 0
    private var physicalH = 0
    private var logicalW = 0
    private var logicalH = 0

    private fun toLogicalX(px: Float): Float =
        if (physicalW > 0 && logicalW > 0 && logicalW != physicalW) px * logicalW.toFloat() / physicalW.toFloat() else px

    private fun toLogicalY(py: Float): Float =
        if (physicalH > 0 && logicalH > 0 && logicalH != physicalH) py * logicalH.toFloat() / physicalH.toFloat() else py

    private fun sendScaledPointer(
        action: Int,
        x: Float,
        y: Float,
        button: Int = 0,
        scrollDx: Float = 0f,
        scrollDy: Float = 0f
    ) {
        WaylandBridge.sendPointer(windowId, action, toLogicalX(x), toLogicalY(y), button, scrollDx, scrollDy)
    }

    private fun sendScaledTouch(action: Int, pointerId: Int, x: Float, y: Float) {
        WaylandBridge.sendTouch(windowId, action, pointerId, toLogicalX(x), toLogicalY(y))
    }

    fun applyDisplayScale() {
        if (!surfaceAttached || physicalW <= 0 || physicalH <= 0) return
        val pct = getDisplayScalePct()
        val newW = WaylandWindowActivity.computeScaledDimension(physicalW, pct)
        val newH = WaylandWindowActivity.computeScaledDimension(physicalH, pct)
        if (newW != logicalW || newH != logicalH) {
            logicalW = newW
            logicalH = newH
            WaylandBridge.resizeWindow(windowId, logicalW, logicalH)
            if (getInputMode() == InputMode.TRACKPAD) {
                syncCursorToWayland()
            }
        }
    }

    // Native laptop-style trackpad pointer state (velocity acceleration + 0.5s hold-drag + two-finger gestures)
    private var cursorX = 360f
    private var cursorY = 480f
    private var cursorInitialized = false

    private var activePointerId = MotionEvent.INVALID_POINTER_ID
    private var downTimeMs = 0L
    private var lastEventTimeMs = 0L
    private var lastX = 0f
    private var lastY = 0f
    private var movedDistance = 0f
    private var maxPointers = 0
    private var twoFingerLastX = 0f
    private var twoFingerLastY = 0f
    private var scrollMoved = false
    private var lastTapUpMs = 0L
    private var dragButtonHeld = false

    private val longPressDragRunnable = Runnable {
        if (activePointerId != MotionEvent.INVALID_POINTER_ID &&
            maxPointers == 1 &&
            !dragButtonHeld &&
            movedDistance < 12f * resources.displayMetrics.density
        ) {
            dragButtonHeld = true
            performHapticFeedback(HapticFeedbackConstants.LONG_PRESS)
            sendScaledPointer(
                WaylandBridge.POINTER_BUTTON_DOWN,
                cursorX,
                cursorY,
                button = WaylandBridge.BTN_LEFT
            )
            cursorOverlay.updatePosition(cursorX, cursorY, true)
        }
    }

    init {
        isFocusable = true
        isFocusableInTouchMode = true
        holder.addCallback(this)
    }

    private fun applySurfaceFrameRate(surface: Surface) {
        val hz = WaylandBridge.displayRefreshRateHz
        if (hz <= 60.5f) return
        try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                surface.setFrameRate(
                    hz,
                    Surface.FRAME_RATE_COMPATIBILITY_FIXED_SOURCE,
                    Surface.CHANGE_FRAME_RATE_ALWAYS
                )
            } else if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                surface.setFrameRate(hz, Surface.FRAME_RATE_COMPATIBILITY_DEFAULT)
            }
        } catch (_: Throwable) {
        }
    }

    override fun surfaceCreated(holder: SurfaceHolder) {
        applySurfaceFrameRate(holder.surface)
        val rect = holder.surfaceFrame
        physicalW = rect.width()
        physicalH = rect.height()
        val pct = getDisplayScalePct()
        logicalW = WaylandWindowActivity.computeScaledDimension(physicalW, pct)
        logicalH = WaylandWindowActivity.computeScaledDimension(physicalH, pct)
        if (!cursorInitialized && physicalW > 0 && physicalH > 0) {
            cursorX = physicalW * 0.5f
            cursorY = physicalH * 0.4f
            cursorInitialized = true
            cursorOverlay.updatePosition(cursorX, cursorY, false)
        }
        WaylandBridge.attachSurface(windowId, holder.surface, logicalW, logicalH)
        surfaceAttached = true
        if (getInputMode() == InputMode.TRACKPAD) {
            syncCursorToWayland()
        }
    }

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        physicalW = width
        physicalH = height
        val pct = getDisplayScalePct()
        logicalW = WaylandWindowActivity.computeScaledDimension(width, pct)
        logicalH = WaylandWindowActivity.computeScaledDimension(height, pct)
        if (!cursorInitialized && width > 0 && height > 0) {
            cursorX = width * 0.5f
            cursorY = height * 0.4f
            cursorInitialized = true
        } else if (width > 0 && height > 0) {
            cursorX = cursorX.coerceIn(0f, width.toFloat())
            cursorY = cursorY.coerceIn(0f, height.toFloat())
        }
        cursorOverlay.updatePosition(cursorX, cursorY, dragButtonHeld)
        if (!surfaceAttached) {
            applySurfaceFrameRate(holder.surface)
            WaylandBridge.attachSurface(windowId, holder.surface, logicalW, logicalH)
            surfaceAttached = true
        }
        WaylandBridge.resizeWindow(windowId, logicalW, logicalH)
        if (getInputMode() == InputMode.TRACKPAD) {
            syncCursorToWayland()
        }
    }

    override fun surfaceDestroyed(holder: SurfaceHolder) {
        handler.removeCallbacks(longPressDragRunnable)
        surfaceAttached = false
        WaylandBridge.detachSurface(windowId)
    }

    fun syncCursorToWayland() {
        cursorOverlay.updatePosition(cursorX, cursorY, dragButtonHeld)
        sendScaledPointer(WaylandBridge.POINTER_MOVE, cursorX, cursorY)
    }

    fun emitTrackpadRightClick() {
        sendScaledPointer(
            WaylandBridge.POINTER_BUTTON_DOWN,
            cursorX,
            cursorY,
            button = WaylandBridge.BTN_RIGHT
        )
        sendScaledPointer(
            WaylandBridge.POINTER_BUTTON_UP,
            cursorX,
            cursorY,
            button = WaylandBridge.BTN_RIGHT
        )
    }

    override fun onGenericMotionEvent(event: MotionEvent): Boolean {
        // Use isFromSource() rather than `(source and SOURCE_MOUSE) != 0`, because SOURCE_MOUSE
        // shares the low SOURCE_CLASS_POINTER (0x2) bit with SOURCE_TOUCHSCREEN.
        val isMouse = event.isFromSource(android.view.InputDevice.SOURCE_MOUSE) &&
            (event.pointerCount == 0 || event.getToolType(0) != MotionEvent.TOOL_TYPE_FINGER)
        val isStylus = event.isFromSource(android.view.InputDevice.SOURCE_STYLUS) ||
            (event.pointerCount > 0 && event.getToolType(0) == MotionEvent.TOOL_TYPE_STYLUS)
        if (isMouse || isStylus) {
            val maxW = (width - 1).coerceAtLeast(0).toFloat()
            val maxH = (height - 1).coerceAtLeast(0).toFloat()
            cursorX = event.x.coerceIn(0f, maxW)
            cursorY = event.y.coerceIn(0f, maxH)
            when (event.actionMasked) {
                MotionEvent.ACTION_HOVER_ENTER, MotionEvent.ACTION_HOVER_MOVE -> {
                    cursorOverlay.setCursorVisible(true)
                    cursorOverlay.updatePosition(cursorX, cursorY, false)
                    sendScaledPointer(WaylandBridge.POINTER_MOVE, cursorX, cursorY)
                    return true
                }
                MotionEvent.ACTION_HOVER_EXIT -> {
                    if (isStylus && getInputMode() != InputMode.TRACKPAD) {
                        cursorOverlay.setCursorVisible(false)
                    }
                    return true
                }
                MotionEvent.ACTION_BUTTON_PRESS -> {
                    cursorOverlay.setCursorVisible(true)
                    cursorOverlay.updatePosition(cursorX, cursorY, true)
                    val btn = mapAndroidPointerButton(event.actionButton)
                    sendScaledPointer(WaylandBridge.POINTER_BUTTON_DOWN, cursorX, cursorY, button = btn)
                    return true
                }
                MotionEvent.ACTION_BUTTON_RELEASE -> {
                    cursorOverlay.updatePosition(cursorX, cursorY, false)
                    val btn = mapAndroidPointerButton(event.actionButton)
                    sendScaledPointer(WaylandBridge.POINTER_BUTTON_UP, cursorX, cursorY, button = btn)
                    if (!isMouse && getInputMode() != InputMode.TRACKPAD) {
                        cursorOverlay.setCursorVisible(false)
                    }
                    return true
                }
                MotionEvent.ACTION_SCROLL -> {
                    val v = -event.getAxisValue(MotionEvent.AXIS_VSCROLL) * 28f
                    val h = event.getAxisValue(MotionEvent.AXIS_HSCROLL) * 28f
                    sendScaledPointer(
                        WaylandBridge.POINTER_SCROLL,
                        cursorX,
                        cursorY,
                        scrollDx = h,
                        scrollDy = v
                    )
                    return true
                }
            }
        }
        return super.onGenericMotionEvent(event)
    }

    private fun mapAndroidPointerButton(actionButton: Int): Int = when (actionButton) {
        MotionEvent.BUTTON_SECONDARY, MotionEvent.BUTTON_STYLUS_PRIMARY -> WaylandBridge.BTN_RIGHT
        MotionEvent.BUTTON_TERTIARY, MotionEvent.BUTTON_STYLUS_SECONDARY -> WaylandBridge.BTN_MIDDLE
        else -> WaylandBridge.BTN_LEFT
    }

    private var hardwarePointerActive = false
    private var hardwarePointerIsMouse = false
    private var hardwareMouseDownButton = WaylandBridge.BTN_LEFT

    private fun handleHardwarePointerEvent(event: MotionEvent, isMouse: Boolean): Boolean {
        val maxW = (width - 1).coerceAtLeast(0).toFloat()
        val maxH = (height - 1).coerceAtLeast(0).toFloat()
        cursorX = event.x.coerceIn(0f, maxW)
        cursorY = event.y.coerceIn(0f, maxH)
        cursorOverlay.setCursorVisible(true)
        when (event.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                hardwarePointerActive = true
                hardwarePointerIsMouse = isMouse
                val bs = event.buttonState
                hardwareMouseDownButton = when {
                    (bs and (MotionEvent.BUTTON_SECONDARY or MotionEvent.BUTTON_STYLUS_PRIMARY)) != 0 -> WaylandBridge.BTN_RIGHT
                    (bs and (MotionEvent.BUTTON_TERTIARY or MotionEvent.BUTTON_STYLUS_SECONDARY)) != 0 -> WaylandBridge.BTN_MIDDLE
                    else -> WaylandBridge.BTN_LEFT
                }
                cursorOverlay.updatePosition(cursorX, cursorY, true)
                sendScaledPointer(
                    WaylandBridge.POINTER_BUTTON_DOWN,
                    cursorX,
                    cursorY,
                    button = hardwareMouseDownButton
                )
            }
            MotionEvent.ACTION_MOVE -> {
                cursorOverlay.updatePosition(cursorX, cursorY, true)
                sendScaledPointer(WaylandBridge.POINTER_MOVE, cursorX, cursorY)
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                val keepCursor = hardwarePointerIsMouse || getInputMode() == InputMode.TRACKPAD
                hardwarePointerActive = false
                hardwarePointerIsMouse = false
                cursorOverlay.updatePosition(cursorX, cursorY, false)
                if (!keepCursor) {
                    cursorOverlay.setCursorVisible(false)
                }
                sendScaledPointer(
                    WaylandBridge.POINTER_BUTTON_UP,
                    cursorX,
                    cursorY,
                    button = hardwareMouseDownButton
                )
            }
        }
        return true
    }

    override fun onTouchEvent(event: MotionEvent): Boolean {
        if (event.actionMasked == MotionEvent.ACTION_DOWN) {
            onSurfaceTouchDown()
            if (!hasFocus()) {
                requestFocus()
            }
        }
        // IMPORTANT: Use isFromSource(SOURCE_MOUSE) — `(source and SOURCE_MOUSE) != 0` wrongly
        // matches SOURCE_TOUCHSCREEN because both share the SOURCE_CLASS_POINTER (0x2) bit!
        val isHardwareMouse = event.isFromSource(android.view.InputDevice.SOURCE_MOUSE) &&
            (event.pointerCount == 0 || event.getToolType(0) != MotionEvent.TOOL_TYPE_FINGER)
        val isStylusRightClick = event.pointerCount > 0 &&
            event.getToolType(0) == MotionEvent.TOOL_TYPE_STYLUS &&
            (event.buttonState and (MotionEvent.BUTTON_STYLUS_PRIMARY or MotionEvent.BUTTON_STYLUS_SECONDARY)) != 0
        if (isHardwareMouse || isStylusRightClick || hardwarePointerActive) {
            return handleHardwarePointerEvent(event, isHardwareMouse)
        }
        return if (getInputMode() == InputMode.TRACKPAD) {
            handleTrackpadTouch(event)
        } else {
            handleDirectTouch(event)
        }
    }

    private fun handleTrackpadTouch(event: MotionEvent): Boolean {
        val now = SystemClock.uptimeMillis()
        val w = width.coerceAtLeast(1).toFloat()
        val h = height.coerceAtLeast(1).toFloat()
        val density = resources.displayMetrics.density.coerceAtLeast(1f)
        val tapSlopPx = 10f * density

        when (event.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                activePointerId = event.getPointerId(0)
                downTimeMs = now
                lastEventTimeMs = now
                lastX = event.x
                lastY = event.y
                movedDistance = 0f
                maxPointers = 1
                scrollMoved = false

                if (now - lastTapUpMs < 240L) {
                    dragButtonHeld = true
                    sendScaledPointer(
                        WaylandBridge.POINTER_BUTTON_DOWN,
                        cursorX,
                        cursorY,
                        button = WaylandBridge.BTN_LEFT
                    )
                    cursorOverlay.updatePosition(cursorX, cursorY, true)
                } else {
                    handler.removeCallbacks(longPressDragRunnable)
                    handler.postDelayed(longPressDragRunnable, 480L)
                }
            }
            MotionEvent.ACTION_POINTER_DOWN -> {
                handler.removeCallbacks(longPressDragRunnable)
                maxPointers = maxOf(maxPointers, event.pointerCount)
                if (event.pointerCount >= 2) {
                    twoFingerLastX = (event.getX(0) + event.getX(1)) * 0.5f
                    twoFingerLastY = (event.getY(0) + event.getY(1)) * 0.5f
                }
            }
            MotionEvent.ACTION_MOVE -> {
                if (event.pointerCount >= 2) {
                    val cx = (event.getX(0) + event.getX(1)) * 0.5f
                    val cy = (event.getY(0) + event.getY(1)) * 0.5f
                    val dx = cx - twoFingerLastX
                    val dy = cy - twoFingerLastY
                    twoFingerLastX = cx
                    twoFingerLastY = cy
                    val step = hypot(dx.toDouble(), dy.toDouble()).toFloat()
                    movedDistance += step
                    if (step > 1.2f) {
                        scrollMoved = true
                        sendScaledPointer(
                            WaylandBridge.POINTER_SCROLL,
                            cursorX,
                            cursorY,
                            scrollDx = -dx * 0.85f,
                            scrollDy = -dy * 0.85f
                        )
                    }
                } else if (maxPointers == 1) {
                    val idx = event.findPointerIndex(activePointerId)
                    if (idx < 0) return true
                    val px = event.getX(idx)
                    val py = event.getY(idx)
                    val dx = px - lastX
                    val dy = py - lastY
                    val dt = (now - lastEventTimeMs).coerceAtLeast(1L).toFloat()
                    lastX = px
                    lastY = py
                    lastEventTimeMs = now

                    val dist = hypot(dx.toDouble(), dy.toDouble()).toFloat()
                    movedDistance += dist
                    if (movedDistance >= tapSlopPx) {
                        handler.removeCallbacks(longPressDragRunnable)
                    }
                    if (dist < 0.25f) return true

                    val velocityDpPerMs = (dist / density) / dt
                    val gain = (0.85f + min(velocityDpPerMs * 1.15f, 1.75f))

                    cursorX = (cursorX + dx * gain).coerceIn(0f, (w - 1f).coerceAtLeast(0f))
                    cursorY = (cursorY + dy * gain).coerceIn(0f, (h - 1f).coerceAtLeast(0f))
                    cursorOverlay.updatePosition(cursorX, cursorY, dragButtonHeld)
                    sendScaledPointer(
                        WaylandBridge.POINTER_MOVE,
                        cursorX,
                        cursorY
                    )
                }
            }
            MotionEvent.ACTION_POINTER_UP -> {
                val liftedId = event.getPointerId(event.actionIndex)
                if (liftedId == activePointerId && event.pointerCount > 1) {
                    val newIdx = if (event.actionIndex == 0) 1 else 0
                    activePointerId = event.getPointerId(newIdx)
                    lastX = event.getX(newIdx)
                    lastY = event.getY(newIdx)
                }
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                handler.removeCallbacks(longPressDragRunnable)
                val elapsed = now - downTimeMs
                if (dragButtonHeld) {
                    dragButtonHeld = false
                    sendScaledPointer(
                        WaylandBridge.POINTER_BUTTON_UP,
                        cursorX,
                        cursorY,
                        button = WaylandBridge.BTN_LEFT
                    )
                    cursorOverlay.updatePosition(cursorX, cursorY, false)
                } else if (
                    event.actionMasked == MotionEvent.ACTION_UP &&
                    elapsed < 280L &&
                    movedDistance < tapSlopPx &&
                    !scrollMoved
                ) {
                    val btn = if (maxPointers >= 2) WaylandBridge.BTN_RIGHT else WaylandBridge.BTN_LEFT
                    val clickX = cursorX
                    val clickY = cursorY
                    sendScaledPointer(
                        WaylandBridge.POINTER_BUTTON_DOWN,
                        clickX,
                        clickY,
                        button = btn
                    )
                    handler.postDelayed({
                        sendScaledPointer(
                            WaylandBridge.POINTER_BUTTON_UP,
                            clickX,
                            clickY,
                            button = btn
                        )
                    }, 24L)
                    if (btn == WaylandBridge.BTN_LEFT) {
                        lastTapUpMs = now
                    }
                }
                activePointerId = MotionEvent.INVALID_POINTER_ID
                maxPointers = 0
                scrollMoved = false
            }
        }
        return true
    }

    private fun handleDirectTouch(event: MotionEvent): Boolean {
        when (event.actionMasked) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> {
                val idx = event.actionIndex
                sendScaledTouch(
                    WaylandBridge.TOUCH_DOWN,
                    event.getPointerId(idx),
                    event.getX(idx),
                    event.getY(idx)
                )
            }
            MotionEvent.ACTION_MOVE -> {
                for (idx in 0 until event.pointerCount) {
                    sendScaledTouch(
                        WaylandBridge.TOUCH_MOVE,
                        event.getPointerId(idx),
                        event.getX(idx),
                        event.getY(idx)
                    )
                }
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP -> {
                val idx = event.actionIndex
                sendScaledTouch(
                    WaylandBridge.TOUCH_UP,
                    event.getPointerId(idx),
                    event.getX(idx),
                    event.getY(idx)
                )
            }
            MotionEvent.ACTION_CANCEL -> {
                sendScaledTouch(WaylandBridge.TOUCH_CANCEL, 0, 0f, 0f)
            }
        }
        return true
    }

    override fun onKeyDown(keyCode: Int, event: KeyEvent): Boolean {
        val evdev = KeyMapper.androidKeyCodeToEvdev(keyCode) ?: return super.onKeyDown(keyCode, event)
        val mods = KeyMapper.androidMetaToXkbMods(event.metaState) or consumeStickyMods()
        WaylandBridge.sendKey(windowId, evdev, true, mods)
        return true
    }

    override fun onKeyUp(keyCode: Int, event: KeyEvent): Boolean {
        val evdev = KeyMapper.androidKeyCodeToEvdev(keyCode) ?: return super.onKeyUp(keyCode, event)
        val mods = KeyMapper.androidMetaToXkbMods(event.metaState)
        WaylandBridge.sendKey(windowId, evdev, false, mods)
        return true
    }

    override fun onCheckIsTextEditor(): Boolean = true

    override fun onCreateInputConnection(outAttrs: EditorInfo): InputConnection {
        outAttrs.inputType = InputType.TYPE_CLASS_TEXT or
            InputType.TYPE_TEXT_VARIATION_VISIBLE_PASSWORD or
            InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS
        outAttrs.imeOptions = EditorInfo.IME_FLAG_NO_FULLSCREEN or
            EditorInfo.IME_FLAG_NO_EXTRACT_UI or
            EditorInfo.IME_ACTION_NONE

        return object : BaseInputConnection(this, false) {
            private var composing = ""

            private fun sendChar(ch: Char) {
                val stroke = KeyMapper.charToKeyStroke(ch) ?: return
                val mods = stroke.mods or consumeStickyMods()
                WaylandBridge.sendKey(windowId, stroke.evdevCode, true, mods)
                WaylandBridge.sendKey(windowId, stroke.evdevCode, false, mods)
            }

            private fun sendBackspace(count: Int) {
                repeat(count) {
                    WaylandBridge.sendKey(windowId, 14 /* KEY_BACKSPACE */, true, 0)
                    WaylandBridge.sendKey(windowId, 14 /* KEY_BACKSPACE */, false, 0)
                }
            }

            private fun applyTextDelta(newText: String) {
                var common = 0
                val maxCommon = min(composing.length, newText.length)
                while (common < maxCommon && composing[common] == newText[common]) {
                    common++
                }
                val toDelete = composing.length - common
                if (toDelete > 0) {
                    sendBackspace(toDelete)
                }
                for (i in common until newText.length) {
                    sendChar(newText[i])
                }
            }

            override fun setComposingText(text: CharSequence?, newCursorPosition: Int): Boolean {
                val next = text?.toString() ?: ""
                applyTextDelta(next)
                composing = next
                return true
            }

            override fun finishComposingText(): Boolean {
                composing = ""
                return true
            }

            override fun commitText(text: CharSequence?, newCursorPosition: Int): Boolean {
                val committed = text?.toString() ?: ""
                if (composing.isNotEmpty()) {
                    applyTextDelta(committed)
                    composing = ""
                } else {
                    for (ch in committed) {
                        sendChar(ch)
                    }
                }
                return true
            }

            override fun deleteSurroundingText(beforeLength: Int, afterLength: Int): Boolean {
                composing = ""
                sendBackspace(beforeLength.coerceAtLeast(1))
                return true
            }

            override fun sendKeyEvent(event: KeyEvent): Boolean {
                if (event.action == KeyEvent.ACTION_DOWN && event.keyCode == KeyEvent.KEYCODE_DEL) {
                    composing = ""
                }
                return super.sendKeyEvent(event)
            }
        }
    }
}
