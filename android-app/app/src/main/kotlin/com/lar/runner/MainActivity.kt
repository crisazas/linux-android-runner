package com.lar.runner

import android.app.Activity
import android.app.AlertDialog
import android.content.Context
import android.content.Intent
import android.content.SharedPreferences
import android.content.res.Configuration
import android.graphics.Color
import android.graphics.Typeface
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.text.Editable
import android.text.TextWatcher
import android.util.Log
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.view.WindowManager
import android.widget.EditText
import android.widget.FrameLayout
import android.widget.HorizontalScrollView
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.ProgressBar
import android.widget.ScrollView
import android.widget.TextView
import android.widget.Toast
import com.lar.runner.launcher.LauncherShortcutManager
import com.lar.runner.rootfs.AppCatalog
import com.lar.runner.rootfs.AptPackageItem
import com.lar.runner.rootfs.CatalogApp
import com.lar.runner.rootfs.DebianAptBrowser
import com.lar.runner.rootfs.DesktopEntryParser
import com.lar.runner.rootfs.DistroKind
import com.lar.runner.rootfs.DistroPreset
import com.lar.runner.rootfs.LinuxDesktopApp
import com.lar.runner.rootfs.RootfsManager
import com.lar.runner.runtime.ActiveGpuBackend
import com.lar.runner.runtime.DeviceProfile
import com.lar.runner.runtime.ExecutionMode
import com.lar.runner.runtime.GpuBackendOverride
import com.lar.runner.runtime.InputMode
import com.lar.runner.runtime.RootStatus
import com.lar.runner.runtime.RuntimeLauncher
import com.lar.runner.runtime.StorageShareMode
import com.lar.runner.service.ActiveSessionInfo
import com.lar.runner.service.LinuxSessionService
import com.lar.runner.ui.M3ExpressiveTheme
import com.lar.runner.updater.AppReleaseInfo
import com.lar.runner.updater.AppUpdateManager
import com.lar.runner.updater.UpdateCheckResult
import com.lar.runner.wayland.WaylandBridge
import java.io.BufferedReader
import java.io.File
import java.io.InputStreamReader

class MainActivity : Activity() {
    companion object {
        private const val TAG = "LarMainActivity"
    }

    private enum class NavTab(val id: String, val label: String, val glyph: String) {
        // Clean custom-drawn monochrome glyphs so Android never substitutes colored emoji
        // (such as yellow lightning bolt) in the M3 Expressive navigation bar.
        APPS("apps", "Apps", "⊞"),
        STORE("store", "Store", "＋"),
        RUNNING("running", "Running", "◉"),
        SYSTEM("system", "System", "⚙")
    }

    private lateinit var m3: M3ExpressiveTheme
    private lateinit var launcher: RuntimeLauncher
    private lateinit var rootfsManager: RootfsManager

    // Persistent top & navigation chrome
    private lateinit var topBar: LinearLayout
    private lateinit var topTitle: TextView
    private lateinit var topSubtitle: TextView
    private lateinit var statusChip: TextView
    private lateinit var pageContent: LinearLayout
    private lateinit var pageScroll: ScrollView
    private lateinit var navWrapper: FrameLayout
    private lateinit var bottomNavRow: LinearLayout

    // Live operation banner (visible on every tab during bootstrap / package install)
    private lateinit var busyBanner: LinearLayout
    private lateinit var busyTitle: TextView
    private lateinit var busyBar: ProgressBar

    // App state
    private lateinit var uiPrefs: SharedPreferences
    private var currentTab: NavTab = NavTab.APPS
    private var selectedMode: ExecutionMode = ExecutionMode.ROOTLESS
    private var selectedInputMode: InputMode = InputMode.TOUCH
    private var showFloatingKbButton: Boolean = false
    private var displayScalePct: Int = 100
    private var selectedStorageMode: StorageShareMode = StorageShareMode.READ_ONLY
    private var turnipEnabled: Boolean = true
    private var showInAndroidLauncher: Boolean = false
    private var gpuBackendOverride: GpuBackendOverride = GpuBackendOverride.AUTO
    private var rootStatus: RootStatus = RootStatus.UNAVAILABLE
    private var deviceProfile: DeviceProfile? = null
    private var storeCategoryFilter: String = "All"
    private var storeSearchQuery: String = ""
    private var aptAppsOnlyFilter: Boolean = true
    private var aptSearchResults: List<AptPackageItem> = emptyList()
    private var aptSearching: Boolean = false
    private var aptLastSearchedQuery: String = ""
    private var aptSearchGeneration: Int = 0
    private val uiHandler = Handler(Looper.getMainLooper())
    private var pendingAptSearch: Runnable? = null
    private var lastCustomCommand: String = "/usr/bin/foot /bin/bash"
    private var lastInstallError: String? = null
    private var updateCheckResult: UpdateCheckResult? = null
    private var checkingUpdates: Boolean = false
    private var downloadingUpdate: Boolean = false
    private var includePrereleases: Boolean = true
    private var pendingUpdateApk: File? = null
    private val logLines = ArrayList<String>()

    @Volatile
    private var installing = false

    @Volatile
    private var installingPkgId: String? = null

    private val sessionListener: () -> Unit = {
        runOnUiThread {
            rebuildBottomNav()
            if (currentTab == NavTab.RUNNING || currentTab == NavTab.APPS) {
                renderCurrentTab()
            }
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        m3 = M3ExpressiveTheme(this)
        launcher = RuntimeLauncher(this)
        rootfsManager = RootfsManager(this)
        uiPrefs = getSharedPreferences(WaylandWindowActivity.UI_PREFS, Context.MODE_PRIVATE)
        selectedInputMode = InputMode.fromCli(uiPrefs.getString(WaylandWindowActivity.PREF_INPUT_MODE, InputMode.TOUCH.cliValue))
        showFloatingKbButton = uiPrefs.getBoolean(WaylandWindowActivity.PREF_FLOATING_KB_BTN, false)
        displayScalePct = uiPrefs.getInt(WaylandWindowActivity.PREF_DISPLAY_SCALE_PCT, 100).coerceIn(50, 100)
        gpuBackendOverride = GpuBackendOverride.fromPref(uiPrefs.getString(GpuBackendOverride.PREF_KEY, null))
        selectedStorageMode = StorageShareMode.fromCli(uiPrefs.getString(LauncherShortcutManager.PREF_STORAGE_MODE, StorageShareMode.READ_ONLY.cliValue))
        turnipEnabled = uiPrefs.getBoolean(LauncherShortcutManager.PREF_TURNIP_ENABLED, true)
        showInAndroidLauncher = LauncherShortcutManager.isDrawerIntegrationEnabled(this)
        includePrereleases = AppUpdateManager.isIncludePrereleases(this)

        // Match status and navigation bars to M3 Expressive surface
        window.addFlags(WindowManager.LayoutParams.FLAG_DRAWS_SYSTEM_BAR_BACKGROUNDS)
        window.statusBarColor = m3.surface
        window.navigationBarColor = m3.surfaceContainerLow

        // Smart default: if Root rootfs is already installed and root is present, select Root.
        val savedMode = uiPrefs.getString(LauncherShortcutManager.PREF_EXEC_MODE, null)
        if (savedMode == ExecutionMode.ROOT.cliValue && rootfsManager.isInstalled(ExecutionMode.ROOT) && launcher.isRootAvailable()) {
            selectedMode = ExecutionMode.ROOT
        } else if (savedMode == null && rootfsManager.isInstalled(ExecutionMode.ROOT) && launcher.isRootAvailable()) {
            selectedMode = ExecutionMode.ROOT
        }
        persistLauncherRuntimePrefs()

        val root = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setBackgroundColor(m3.surface)
        }

        // Expressive Top App Bar
        topBar = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(m3.dp(22), m3.dp(42), m3.dp(20), m3.dp(12))
        }
        val titleCol = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        topTitle = TextView(this).apply {
            text = "Apps"
            textSize = 30f
            setTypeface(Typeface.SANS_SERIF, Typeface.BOLD)
            setTextColor(m3.onSurface)
            letterSpacing = -0.02f
        }
        topSubtitle = TextView(this).apply {
            text = "Linux Runner"
            textSize = 13f
            setTextColor(m3.onSurfaceVariant)
            setPadding(0, m3.dp(2), 0, 0)
        }
        titleCol.addView(topTitle)
        titleCol.addView(topSubtitle)

        statusChip = TextView(this).apply {
            text = "…"
            textSize = 11.5f
            setTypeface(Typeface.SANS_SERIF, Typeface.BOLD)
            setTextColor(m3.onTertiaryContainer)
            background = m3.rippleShape(m3.tertiaryContainer, 999f)
            setPadding(m3.dp(14), m3.dp(8), m3.dp(14), m3.dp(8))
            setOnClickListener { switchTab(NavTab.SYSTEM) }
        }
        topBar.addView(titleCol, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        topBar.addView(statusChip)
        root.addView(topBar)

        // Global progress banner for active installs
        busyBanner = m3.makeCard(this, m3.primaryContainer, radiusDp = 20f, padH = 18, padV = 12).apply {
            visibility = View.GONE
        }
        busyTitle = TextView(this).apply {
            textSize = 12.5f
            setTypeface(Typeface.SANS_SERIF, Typeface.BOLD)
            setTextColor(m3.onPrimaryContainer)
        }
        busyBar = ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal).apply {
            max = 100
            isIndeterminate = true
            setPadding(0, m3.dp(8), 0, 0)
        }
        busyBanner.addView(busyTitle)
        busyBanner.addView(busyBar)
        root.addView(
            busyBanner,
            LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                leftMargin = m3.dp(18)
                rightMargin = m3.dp(18)
                bottomMargin = m3.dp(10)
            }
        )

        // Main scrollable page container
        pageContent = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(m3.dp(18), m3.dp(4), m3.dp(18), m3.dp(24))
        }
        pageScroll = ScrollView(this).apply {
            isVerticalScrollBarEnabled = false
            addView(pageContent)
        }
        root.addView(pageScroll, LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f))

        // Material 3 Expressive Floating-Pill Navigation Bar
        navWrapper = FrameLayout(this).apply {
            setBackgroundColor(m3.surfaceContainerLow)
            setPadding(m3.dp(14), m3.dp(10), m3.dp(14), m3.dp(18))
        }
        bottomNavRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER
            background = m3.shape(m3.surfaceContainer, 999f)
            setPadding(m3.dp(8), m3.dp(6), m3.dp(8), m3.dp(6))
        }
        navWrapper.addView(
            bottomNavRow,
            FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT)
        )
        root.addView(navWrapper)

        setContentView(root)
        applyResponsivePagePadding()
        LinuxSessionService.addSessionListener(sessionListener)
        rebuildBottomNav()
        refreshDeviceProfile()
        checkAppUpdatesInBackground(silent = true)
        renderCurrentTab()
        handleIntentExtras(intent)
    }

    override fun onResume() {
        super.onResume()
        WaylandBridge.setForegroundActivity(this)
        selectedInputMode = InputMode.fromCli(uiPrefs.getString(WaylandWindowActivity.PREF_INPUT_MODE, selectedInputMode.cliValue))
        showFloatingKbButton = uiPrefs.getBoolean(WaylandWindowActivity.PREF_FLOATING_KB_BTN, false)
        displayScalePct = uiPrefs.getInt(WaylandWindowActivity.PREF_DISPLAY_SCALE_PCT, 100).coerceIn(50, 100)
        gpuBackendOverride = GpuBackendOverride.fromPref(uiPrefs.getString(GpuBackendOverride.PREF_KEY, null))
        showInAndroidLauncher = LauncherShortcutManager.isDrawerIntegrationEnabled(this)
        includePrereleases = AppUpdateManager.isIncludePrereleases(this)
        pendingUpdateApk?.let { apk ->
            if (apk.isFile && AppUpdateManager.canRequestPackageInstalls(this)) {
                pendingUpdateApk = null
                AppUpdateManager.launchApkInstaller(this, apk)
            }
        }
        syncAndroidLauncherInBackground()
        refreshDeviceProfile()
        rebuildBottomNav()
        renderCurrentTab()
    }

    override fun onPause() {
        WaylandBridge.clearForegroundActivity(this)
        super.onPause()
    }

    override fun onDestroy() {
        LinuxSessionService.removeSessionListener(sessionListener)
        super.onDestroy()
    }

    override fun onNewIntent(intent: Intent) {
        super.onNewIntent(intent)
        handleIntentExtras(intent)
    }

    override fun onConfigurationChanged(newConfig: Configuration) {
        super.onConfigurationChanged(newConfig)
        applyResponsivePagePadding()
        renderCurrentTab()
    }

    private fun currentWidthDp(): Float {
        val dm = resources.displayMetrics
        return dm.widthPixels / dm.density.coerceAtLeast(1f)
    }

    private fun responsiveAppColumns(): Int = when {
        currentWidthDp() >= 900f -> 4
        currentWidthDp() >= 580f -> 3
        else -> 2
    }

    private fun applyResponsivePagePadding() {
        val wDp = currentWidthDp()
        val sidePadDp = when {
            wDp >= 960f -> ((wDp - 880f) / 2f).toInt().coerceAtLeast(28)
            wDp >= 640f -> 28
            else -> 18
        }
        topBar.setPadding(m3.dp(sidePadDp + 4), m3.dp(42), m3.dp(sidePadDp + 2), m3.dp(12))
        pageContent.setPadding(m3.dp(sidePadDp), m3.dp(4), m3.dp(sidePadDp), m3.dp(24))
        val navSideDp = if (wDp >= 960f) ((wDp - 640f) / 2f).toInt().coerceAtLeast(28) else 14
        navWrapper.setPadding(m3.dp(navSideDp), m3.dp(10), m3.dp(navSideDp), m3.dp(18))
    }

    private fun switchTab(tab: NavTab) {
        currentTab = tab
        rebuildBottomNav()
        renderCurrentTab()
        pageScroll.scrollTo(0, 0)
    }

    private fun rebuildBottomNav() {
        bottomNavRow.removeAllViews()
        val runningCount = LinuxSessionService.getActiveSessions().size

        for (tab in NavTab.values()) {
            val active = tab == currentTab
            val item = LinearLayout(this).apply {
                orientation = LinearLayout.VERTICAL
                gravity = Gravity.CENTER
                setPadding(m3.dp(4), m3.dp(6), m3.dp(4), m3.dp(6))
                setOnClickListener { switchTab(tab) }
            }

            val badgeText = if (tab == NavTab.RUNNING && runningCount > 0) {
                "${tab.glyph} $runningCount"
            } else {
                tab.glyph
            }
            val indicator = TextView(this).apply {
                text = badgeText
                textSize = 15f
                setTypeface(Typeface.SANS_SERIF, Typeface.BOLD)
                gravity = Gravity.CENTER
                setTextColor(if (active) m3.onPrimaryContainer else m3.onSurfaceVariant)
                background = if (active) m3.shape(m3.primaryContainer, 999f) else null
                setPadding(m3.dp(20), m3.dp(5), m3.dp(20), m3.dp(5))
            }
            val lbl = TextView(this).apply {
                text = tab.label
                textSize = 11.5f
                gravity = Gravity.CENTER
                setTypeface(Typeface.SANS_SERIF, if (active) Typeface.BOLD else Typeface.NORMAL)
                setTextColor(if (active) m3.onSurface else m3.onSurfaceVariant)
                setPadding(0, m3.dp(3), 0, 0)
            }
            item.addView(indicator)
            item.addView(lbl)
            bottomNavRow.addView(item, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        }
    }

    private fun updateTopChrome() {
        val rootfs = rootfsManager.rootfsDirFor(selectedMode)
        val distro = if (rootfsManager.isInstalled(selectedMode)) AppCatalog.detectDistro(rootfs) else null
        val modeTag = if (selectedMode == ExecutionMode.ROOT) "Root" else "Rootless"
        val gpuBackend = DeviceProfile.resolveActiveGpuBackend(
            rootfs = rootfs,
            enableGpu = turnipEnabled,
            virglServerAvailable = launcher.virglServerBin.isFile,
            glesServerAvailable = launcher.glesServerBin.isFile && launcher.guestEglSo.isFile,
            overrideMode = gpuBackendOverride
        )

        topTitle.text = when (currentTab) {
            NavTab.APPS -> "Linux Apps"
            NavTab.STORE -> "App Store"
            NavTab.RUNNING -> "Running"
            NavTab.SYSTEM -> "System"
        }
        topSubtitle.text = when (currentTab) {
            NavTab.APPS -> distro?.let { "${it.label} · $modeTag · ${selectedInputMode.label}" } ?: "Set up a Linux environment"
            NavTab.STORE -> distro?.let { "Install packages via ${it.pkgManagerName} (${it.label})" } ?: "Install a distro first"
            NavTab.RUNNING -> "Manage active windows & background services"
            NavTab.SYSTEM -> deviceProfile?.let {
                val gpuName = it.gpuRenderer.ifBlank { it.gpuFamily.label }
                "${it.model} · $gpuName · ${it.refreshRateHz}Hz · ${it.cpuCores}c/${it.totalRamGb}GB"
            } ?: "Hardware, storage, GPU & logs"
        }
        statusChip.text = when (gpuBackend) {
            ActiveGpuBackend.TURNIP_ZINK -> "Vulkan · $modeTag"
            ActiveGpuBackend.VIRGL_GLES -> "GPU · $modeTag"
            ActiveGpuBackend.SOFTWARE -> modeTag
        }
        val gpuActive = gpuBackend != ActiveGpuBackend.SOFTWARE
        statusChip.background = m3.rippleShape(
            if (gpuActive) m3.tertiaryContainer else m3.secondaryContainer,
            999f
        )
        statusChip.setTextColor(if (gpuActive) m3.onTertiaryContainer else m3.onSecondaryContainer)
    }

    private fun renderCurrentTab() {
        updateTopChrome()
        pageContent.removeAllViews()
        when (currentTab) {
            NavTab.APPS -> renderAppsTab()
            NavTab.STORE -> renderStoreTab()
            NavTab.RUNNING -> renderRunningTab()
            NavTab.SYSTEM -> renderSystemTab()
        }
    }

    // -------------------------------------------------------------------------
    // TAB 1: APPS (Clean launcher — only installed apps + quick input toggle)
    // -------------------------------------------------------------------------
    private fun renderAppsTab() {
        val rootfs = rootfsManager.rootfsDirFor(selectedMode)
        if (!rootfsManager.isInstalled(selectedMode)) {
            pageContent.addView(buildOnboardingCard())
            return
        }

        // Compact pill selector for default Launch Input (Touch vs Mouse/Trackpad)
        val inputCard = m3.makeCard(this, m3.surfaceContainerLow, radiusDp = 24f, padH = 16, padV = 14)
        val inputRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
        }
        val inputTitle = TextView(this).apply {
            text = "Input Mode"
            textSize = 13.5f
            setTypeface(Typeface.SANS_SERIF, Typeface.BOLD)
            setTextColor(m3.onSurface)
            setPadding(m3.dp(4), 0, m3.dp(14), 0)
        }
        val seg = m3.makeSegmentedToggle(
            this,
            listOf(
                "Touch" to (selectedInputMode == InputMode.TOUCH),
                "Mouse / Pad" to (selectedInputMode == InputMode.TRACKPAD)
            )
        ) { idx ->
            selectedInputMode = if (idx == 0) InputMode.TOUCH else InputMode.TRACKPAD
            uiPrefs.edit().putString(WaylandWindowActivity.PREF_INPUT_MODE, selectedInputMode.cliValue).apply()
            WaylandBridge.nextWindowInputMode = selectedInputMode
            renderCurrentTab()
        }
        inputRow.addView(inputTitle)
        inputRow.addView(seg, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        inputCard.addView(inputRow)
        pageContent.addView(
            inputCard,
            LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                bottomMargin = m3.dp(14)
            }
        )

        // Update available banner (if a newer GitHub Release / Pre-release exists)
        val availRel = updateCheckResult?.takeIf { it.isUpdateAvailable }?.latestRelease
        if (availRel != null) {
            val updBanner = LinearLayout(this).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                background = m3.rippleShape(m3.primaryContainer, 20f)
                setPadding(m3.dp(18), m3.dp(12), m3.dp(12), m3.dp(12))
                setOnClickListener { showUpdateReleaseDialog(availRel) }
            }
            val updCol = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
            updCol.addView(TextView(this).apply {
                text = "Update available: ${availRel.tagName}"
                textSize = 13.5f
                setTypeface(Typeface.SANS_SERIF, Typeface.BOLD)
                setTextColor(m3.onPrimaryContainer)
            })
            updCol.addView(TextView(this).apply {
                text = "Tap to view changelog and install directly in-app"
                textSize = 11.5f
                setTextColor(m3.onPrimaryContainer)
            })
            val updBtn = m3.makePillButton(
                this,
                if (downloadingUpdate) "…" else "Update",
                m3.primary,
                m3.onPrimary,
                padH = 14,
                padV = 8,
                textSp = 12f
            ) {
                if (!downloadingUpdate) showUpdateReleaseDialog(availRel)
            }
            updBanner.addView(updCol, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).apply {
                rightMargin = m3.dp(10)
            })
            updBanner.addView(updBtn)
            pageContent.addView(
                updBanner,
                LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                    bottomMargin = m3.dp(12)
                }
            )
        }

        // Active sessions quick pill if anything is running in background
        val running = LinuxSessionService.getActiveSessions()
        if (running.isNotEmpty()) {
            val pill = LinearLayout(this).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                background = m3.rippleShape(m3.tertiaryContainer, 20f)
                setPadding(m3.dp(18), m3.dp(12), m3.dp(14), m3.dp(12))
                setOnClickListener { switchTab(NavTab.RUNNING) }
            }
            val txt = TextView(this).apply {
                text = "◉  ${running.size} app(s) running in background"
                textSize = 13f
                setTypeface(Typeface.SANS_SERIF, Typeface.BOLD)
                setTextColor(m3.onTertiaryContainer)
            }
            val manage = TextView(this).apply {
                text = "Manage →"
                textSize = 12f
                setTypeface(Typeface.SANS_SERIF, Typeface.BOLD)
                setTextColor(m3.onTertiaryContainer)
            }
            pill.addView(txt, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
            pill.addView(manage)
            pageContent.addView(
                pill,
                LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                    bottomMargin = m3.dp(14)
                }
            )
        }

        val apps = DesktopEntryParser.scanApps(rootfs)
        if (apps.isEmpty()) {
            val emptyCard = m3.makeCard(this, m3.surfaceContainer, radiusDp = 28f, padH = 22, padV = 24)
            val h = TextView(this).apply {
                text = "No GUI apps installed yet"
                textSize = 18f
                setTypeface(Typeface.SANS_SERIF, Typeface.BOLD)
                setTextColor(m3.onSurface)
            }
            val p = TextView(this).apply {
                text = "Open the Store tab to install Foot Terminal, Firefox, GIMP, Turnip Vulkan GPU, and more in one tap."
                textSize = 13.5f
                setTextColor(m3.onSurfaceVariant)
                setPadding(0, m3.dp(6), 0, m3.dp(16))
            }
            val goStore = m3.makePillButton(this, "Browse App Store", m3.primary, m3.onPrimary, padH = 24, padV = 13) {
                switchTab(NavTab.STORE)
            }
            emptyCard.addView(h)
            emptyCard.addView(p)
            emptyCard.addView(goStore)
            pageContent.addView(emptyCard)
            return
        }

        // Adaptive 2/3/4-column M3 Expressive App Grid (phones, tablets, portrait & landscape)
        val cols = responsiveAppColumns()
        var row: LinearLayout? = null
        apps.forEachIndexed { idx, app ->
            val colIdx = idx % cols
            if (colIdx == 0) {
                row = LinearLayout(this).apply {
                    orientation = LinearLayout.HORIZONTAL
                }
                pageContent.addView(
                    row,
                    LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                        bottomMargin = m3.dp(12)
                    }
                )
            }
            val tile = buildAppTile(app, rootfs)
            val lp = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).apply {
                if (colIdx > 0) leftMargin = m3.dp(6)
                if (colIdx < cols - 1) rightMargin = m3.dp(6)
            }
            row?.addView(tile, lp)
        }
        val rem = apps.size % cols
        if (rem != 0) {
            for (c in rem until cols) {
                row?.addView(
                    View(this),
                    LinearLayout.LayoutParams(0, 1, 1f).apply {
                        leftMargin = m3.dp(6)
                        if (c < cols - 1) rightMargin = m3.dp(6)
                    }
                )
            }
        }

        // Prominent "Get More Apps" Expressive tonal button
        val moreBtn = m3.makePillButton(
            this,
            "＋  Install More Apps from Store",
            m3.secondaryContainer,
            m3.onSecondaryContainer,
            padH = 20,
            padV = 14,
            textSp = 13.5f
        ) { switchTab(NavTab.STORE) }
        pageContent.addView(
            moreBtn,
            LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                topMargin = m3.dp(8)
            }
        )
    }

    private fun buildAppTile(app: LinuxDesktopApp, rootfs: File): View {
        val tile = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            background = m3.rippleShape(m3.surfaceContainer, 28f)
            setPadding(m3.dp(16), m3.dp(18), m3.dp(16), m3.dp(14))
            setOnClickListener { launchDesktopCommand(app.execArgs, rootfs, app.name, selectedInputMode) }
            setOnLongClickListener {
                showAppTileMenu(app, rootfs)
                true
            }
        }

        val topRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
        }
        val iconView: View = if (app.iconBitmap != null) {
            ImageView(this).apply {
                setImageBitmap(app.iconBitmap)
                scaleType = ImageView.ScaleType.FIT_CENTER
            }
        } else {
            TextView(this).apply {
                text = app.name.take(2).uppercase()
                gravity = Gravity.CENTER
                textSize = 18f
                setTypeface(Typeface.SANS_SERIF, Typeface.BOLD)
                setTextColor(m3.onPrimaryContainer)
                background = m3.shape(m3.primaryContainer, 18f)
            }
        }
        topRow.addView(iconView, LinearLayout.LayoutParams(m3.dp(50), m3.dp(50)))
        topRow.addView(View(this), LinearLayout.LayoutParams(0, 1, 1f))
        if (LauncherShortcutManager.isPinShortcutSupported(this)) {
            val pinBtn = TextView(this).apply {
                text = "↗"
                textSize = 14f
                gravity = Gravity.CENTER
                contentDescription = "Add ${app.name} to Home Screen"
                setTextColor(m3.onSurfaceVariant)
                background = m3.rippleShape(m3.surfaceContainerHigh, 999f)
                setOnClickListener { pinAppShortcut(app, rootfs) }
            }
            topRow.addView(pinBtn, LinearLayout.LayoutParams(m3.dp(32), m3.dp(32)))
        }
        tile.addView(topRow)

        val nameTv = TextView(this).apply {
            text = app.name
            textSize = 15.5f
            maxLines = 1
            setTypeface(Typeface.SANS_SERIF, Typeface.BOLD)
            setTextColor(m3.onSurface)
            setPadding(0, m3.dp(12), 0, m3.dp(2))
        }
        val descTv = TextView(this).apply {
            text = app.comment
            textSize = 11.5f
            maxLines = 2
            minLines = 2
            setTextColor(m3.onSurfaceVariant)
        }
        tile.addView(nameTv)
        tile.addView(descTv)

        return tile
    }

    private fun buildOnboardingCard(): View {
        val card = m3.makeCard(this, m3.surfaceContainer, radiusDp = 28f, padH = 22, padV = 24)
        val h = TextView(this).apply {
            text = "Welcome to Linux Runner"
            textSize = 22f
            setTypeface(Typeface.SANS_SERIF, Typeface.BOLD)
            setTextColor(m3.onSurface)
        }
        val p = TextView(this).apply {
            text = "Set up Debian Testing ARM64 for ${selectedMode.cliValue} mode. Everything downloads and configures automatically — zero terminal setup required."
            textSize = 13.5f
            setTextColor(m3.onSurfaceVariant)
            setPadding(0, m3.dp(8), 0, m3.dp(18))
        }
        val debBtn = m3.makePillButton(
            this,
            "Install Debian Testing ARM64 (~30 MB)",
            m3.primary,
            m3.onPrimary,
            padH = 20,
            padV = 15,
            textSp = 14f
        ) { startBootstrap(DistroPreset.DEBIAN_TESTING) }

        card.addView(h)
        card.addView(p)
        card.addView(
            debBtn,
            LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT)
        )
        return card
    }

    // -------------------------------------------------------------------------
    // TAB 2: APP STORE (Dedicated Homebrew-style 1-tap package installer)
    // -------------------------------------------------------------------------
    private fun renderStoreTab() {
        val rootfs = rootfsManager.rootfsDirFor(selectedMode)
        if (!rootfsManager.isInstalled(selectedMode)) {
            pageContent.addView(buildOnboardingCard())
            return
        }
        val distro = AppCatalog.detectDistro(rootfs)

        lastInstallError?.let { errMsg ->
            val errCard = LinearLayout(this).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                background = m3.shape(m3.errorContainer, 20f)
                setPadding(m3.dp(16), m3.dp(12), m3.dp(12), m3.dp(12))
            }
            val errTv = TextView(this).apply {
                text = errMsg
                textSize = 12f
                setTextColor(m3.onErrorContainer)
            }
            val dismissBtn = m3.makePillButton(this, "Dismiss", m3.surfaceContainer, m3.onSurface, padH = 12, padV = 6, textSp = 11f) {
                lastInstallError = null
                renderCurrentTab()
            }
            errCard.addView(errTv, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).apply {
                rightMargin = m3.dp(8)
            })
            errCard.addView(dismissBtn)
            pageContent.addView(
                errCard,
                LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                    bottomMargin = m3.dp(12)
                }
            )
        }

        // M3 Search Bar + Direct custom package install + APT index refresh
        val searchRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            background = m3.shape(m3.surfaceContainerHigh, 999f)
            setPadding(m3.dp(18), m3.dp(4), m3.dp(8), m3.dp(4))
        }
        val searchInput = EditText(this).apply {
            hint = if (distro == DistroKind.DEBIAN) {
                "Search 60,000+ Debian APT packages (e.g. blender, vlc, kicad)…"
            } else {
                "Search apps or type any ${distro.pkgManagerName} package…"
            }
            setText(storeSearchQuery)
            setSelection(storeSearchQuery.length)
            setTextColor(m3.onSurface)
            setHintTextColor(m3.onSurfaceVariant)
            background = null
            textSize = 13.5f
            isSingleLine = true
            addTextChangedListener(object : TextWatcher {
                override fun beforeTextChanged(s: CharSequence?, start: Int, count: Int, after: Int) {}
                override fun onTextChanged(s: CharSequence?, start: Int, before: Int, count: Int) {}
                override fun afterTextChanged(s: Editable?) {
                    val q = s?.toString() ?: ""
                    if (q != storeSearchQuery) {
                        storeSearchQuery = q
                        scheduleAptSearch(rootfs, distro)
                        renderStoreListOnly(rootfs, distro)
                    }
                }
            })
        }
        val customInstallBtn = m3.makePillButton(
            this,
            "Install",
            m3.primaryContainer,
            m3.onPrimaryContainer,
            padH = 16,
            padV = 9,
            textSp = 12f
        ) {
            val raw = searchInput.text.toString().trim()
            if (raw.isNotEmpty()) {
                val pkgs = raw.split(Regex("\\s+")).filter { it.matches(Regex("[A-Za-z0-9.+:_-]+")) }
                if (pkgs.isNotEmpty()) {
                    installRawPackages(pkgs.joinToString(" "), pkgs)
                }
            }
        }
        searchRow.addView(searchInput, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        searchRow.addView(customInstallBtn)
        pageContent.addView(
            searchRow,
            LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                bottomMargin = m3.dp(10)
            }
        )

        // Debian APT repository status / filter bar
        if (distro == DistroKind.DEBIAN) {
            val aptBar = LinearLayout(this).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
            }
            val hasIdx = DebianAptBrowser.hasAptLists(rootfs)
            val aptStatusTv = TextView(this).apply {
                text = if (hasIdx) {
                    "Debian Testing APT · Type any app name to search live"
                } else {
                    "Debian APT index not downloaded yet — tap Update Index"
                }
                textSize = 11.5f
                setTextColor(m3.onSurfaceVariant)
            }
            val filterBtn = m3.makePillButton(
                this,
                if (aptAppsOnlyFilter) "Apps only" else "All pkgs",
                if (aptAppsOnlyFilter) m3.secondaryContainer else m3.surfaceContainerHigh,
                if (aptAppsOnlyFilter) m3.onSecondaryContainer else m3.onSurfaceVariant,
                padH = 12,
                padV = 6,
                textSp = 11f
            ) {
                aptAppsOnlyFilter = !aptAppsOnlyFilter
                aptLastSearchedQuery = ""
                scheduleAptSearch(rootfs, distro, immediate = true)
                renderCurrentTab()
            }
            val updateIdxBtn = m3.makePillButton(
                this,
                if (installingPkgId == "apt-update") "Updating…" else "↻ Update Index",
                if (hasIdx) m3.surfaceContainerHigh else m3.primary,
                if (hasIdx) m3.onSurface else m3.onPrimary,
                padH = 12,
                padV = 6,
                textSp = 11f
            ) {
                if (installingPkgId == null) updateAptIndex(rootfs, distro)
            }
            aptBar.addView(aptStatusTv, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).apply {
                rightMargin = m3.dp(8)
            })
            aptBar.addView(filterBtn, LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                rightMargin = m3.dp(6)
            })
            aptBar.addView(updateIdxBtn)
            pageContent.addView(
                aptBar,
                LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                    bottomMargin = m3.dp(10)
                }
            )
            if (storeSearchQuery.trim().length >= 2 && aptLastSearchedQuery != storeSearchQuery.trim()) {
                scheduleAptSearch(rootfs, distro, immediate = true)
            }
        }

        // Category Filter Chips (Horizontal Scroll)
        val categories = listOf("All") + AppCatalog.entries.map { it.category }.distinct()
        val chipsRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
        }
        for (cat in categories) {
            val selected = cat == storeCategoryFilter
            val chip = m3.makePillButton(
                this,
                cat,
                if (selected) m3.primary else m3.surfaceContainerHigh,
                if (selected) m3.onPrimary else m3.onSurfaceVariant,
                padH = 16,
                padV = 8,
                textSp = 12f
            ) {
                storeCategoryFilter = cat
                renderCurrentTab()
            }
            chipsRow.addView(
                chip,
                LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                    rightMargin = m3.dp(8)
                }
            )
        }
        val chipScroll = HorizontalScrollView(this).apply {
            isHorizontalScrollBarEnabled = false
            addView(chipsRow)
        }
        pageContent.addView(
            chipScroll,
            LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                bottomMargin = m3.dp(14)
            }
        )

        val listHost = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            tag = "store_list_host"
        }
        pageContent.addView(listHost)
        populateStoreList(listHost, rootfs, distro)
    }

    private fun renderStoreListOnly(rootfs: File, distro: DistroKind) {
        val host = pageContent.findViewWithTag<LinearLayout>("store_list_host") ?: return
        host.removeAllViews()
        populateStoreList(host, rootfs, distro)
    }

    private fun populateStoreList(host: LinearLayout, rootfs: File, distro: DistroKind) {
        val q = storeSearchQuery.trim().lowercase()
        val hasAdreno = DeviceProfile.hasAdrenoKgsl()
        val filtered = AppCatalog.entries.filter { entry ->
            val pkgs = AppCatalog.packagesFor(distro, entry)
            pkgs.isNotEmpty() &&
                (!entry.adrenoOnly || hasAdreno) &&
                (storeCategoryFilter == "All" || entry.category == storeCategoryFilter) &&
                (q.isEmpty() ||
                    entry.name.lowercase().contains(q) ||
                    entry.description.lowercase().contains(q) ||
                    entry.category.lowercase().contains(q) ||
                    pkgs.any { it.lowercase().contains(q) })
        }

        if (filtered.isEmpty() && (distro != DistroKind.DEBIAN || q.length < 2)) {
            val hint = TextView(this).apply {
                text = "No catalog match for \"$storeSearchQuery\". Type at least 2 characters to search Debian APT live, or tap Install to install directly via ${distro.pkgManagerName}."
                textSize = 13f
                setTextColor(m3.onSurfaceVariant)
                setPadding(m3.dp(8), m3.dp(12), m3.dp(8), m3.dp(12))
            }
            host.addView(hint)
            return
        }

        if (filtered.isNotEmpty()) {
            if (q.length >= 2 && distro == DistroKind.DEBIAN) {
                host.addView(m3.makeSectionTitle(this, "FEATURED APPS"))
            }
            for (entry in filtered) {
                host.addView(buildStoreCard(entry, rootfs, distro))
            }
        }

        // Live Debian APT repository results
        if (distro == DistroKind.DEBIAN && q.length >= 2) {
            host.addView(m3.makeSectionTitle(this, "DEBIAN APT REPOSITORY"))
            when {
                !DebianAptBrowser.hasAptLists(rootfs) -> {
                    val notice = TextView(this).apply {
                        text = "Local APT package index is empty. Tap '↻ Update Index' above to download Debian's package catalog."
                        textSize = 12.5f
                        setTextColor(m3.onSurfaceVariant)
                        setPadding(m3.dp(8), m3.dp(6), m3.dp(8), m3.dp(12))
                    }
                    host.addView(notice)
                }
                aptSearching -> {
                    val searchingTv = TextView(this).apply {
                        text = "Searching Debian APT for \"$storeSearchQuery\"…"
                        textSize = 12.5f
                        setTextColor(m3.primary)
                        setPadding(m3.dp(8), m3.dp(6), m3.dp(8), m3.dp(12))
                    }
                    host.addView(searchingTv)
                }
                aptSearchResults.isEmpty() -> {
                    val emptyTv = TextView(this).apply {
                        text = if (aptAppsOnlyFilter) {
                            "No app packages matched \"$storeSearchQuery\". Try switching 'Apps only' → 'All pkgs' above to include libraries and dev packages."
                        } else {
                            "No Debian APT packages matched \"$storeSearchQuery\"."
                        }
                        textSize = 12.5f
                        setTextColor(m3.onSurfaceVariant)
                        setPadding(m3.dp(8), m3.dp(6), m3.dp(8), m3.dp(12))
                    }
                    host.addView(emptyTv)
                }
                else -> {
                    val featuredPkgs = filtered.flatMap { it.debianPackages }.toSet()
                    val deduped = aptSearchResults.filter { it.packageName !in featuredPkgs }
                    val showList = if (deduped.isNotEmpty()) deduped else aptSearchResults
                    for (item in showList) {
                        host.addView(buildAptPackageCard(item, rootfs, distro))
                    }
                }
            }
        }
    }

    private fun buildAptPackageCard(item: AptPackageItem, rootfs: File, distro: DistroKind): View {
        val isBusy = installingPkgId == "apt:${item.packageName}" || installingPkgId == "rm:${item.packageName}"
        val anyBusy = installingPkgId != null

        val card = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            background = m3.rippleShape(m3.surfaceContainer, 22f)
            setPadding(m3.dp(16), m3.dp(14), m3.dp(14), m3.dp(14))
            setOnClickListener { showAptPackageDetails(item, rootfs, distro) }
        }

        val badgeIcon = TextView(this).apply {
            text = "apt"
            textSize = 12f
            setTypeface(Typeface.MONOSPACE, Typeface.BOLD)
            gravity = Gravity.CENTER
            setTextColor(if (item.installed) m3.onTertiaryContainer else m3.onSecondaryContainer)
            background = m3.shape(if (item.installed) m3.tertiaryContainer else m3.secondaryContainer, 14f)
        }
        card.addView(badgeIcon, LinearLayout.LayoutParams(m3.dp(42), m3.dp(42)))

        val textCol = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(m3.dp(12), 0, m3.dp(10), 0)
        }
        textCol.addView(TextView(this).apply {
            text = item.packageName
            textSize = 14.5f
            setTypeface(Typeface.SANS_SERIF, Typeface.BOLD)
            setTextColor(m3.onSurface)
        })
        textCol.addView(TextView(this).apply {
            text = item.summary
            textSize = 11.5f
            maxLines = 2
            setTextColor(m3.onSurfaceVariant)
            setPadding(0, m3.dp(2), 0, 0)
        })
        card.addView(textCol, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))

        val actionBtn = when {
            isBusy -> m3.makePillButton(this, "…", m3.surfaceContainerHighest, m3.primary, padH = 14, padV = 9, textSp = 12f) {}
            item.installed -> m3.makePillButton(
                this,
                "Remove",
                if (anyBusy) m3.surfaceContainerHigh else m3.errorContainer,
                if (anyBusy) m3.onSurfaceVariant else m3.onErrorContainer,
                padH = 14,
                padV = 9,
                textSp = 11.5f
            ) {
                if (!anyBusy) confirmRemovePackage(item.packageName, distro)
            }
            else -> m3.makePillButton(
                this,
                "Install",
                if (anyBusy) m3.surfaceContainerHigh else m3.primary,
                if (anyBusy) m3.onSurfaceVariant else m3.onPrimary,
                padH = 16,
                padV = 9,
                textSp = 12f
            ) {
                if (!anyBusy) {
                    installPackagesInternal(
                        pkgId = "apt:${item.packageName}",
                        displayName = item.packageName,
                        packages = listOf(item.packageName),
                        isTurnip = false,
                        isFoot = item.packageName == "foot"
                    )
                }
            }
        }
        card.addView(actionBtn)

        card.layoutParams = LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT,
            ViewGroup.LayoutParams.WRAP_CONTENT
        ).apply { bottomMargin = m3.dp(8) }
        return card
    }

    private fun scheduleAptSearch(rootfs: File, distro: DistroKind, immediate: Boolean = false) {
        pendingAptSearch?.let { uiHandler.removeCallbacks(it) }
        if (distro != DistroKind.DEBIAN) return
        val q = storeSearchQuery.trim()
        if (q.length < 2) {
            aptSearchResults = emptyList()
            aptSearching = false
            aptLastSearchedQuery = ""
            return
        }
        if (!DebianAptBrowser.hasAptLists(rootfs)) return

        val gen = ++aptSearchGeneration
        val appsOnly = aptAppsOnlyFilter
        val mode = selectedMode
        aptSearching = true

        val runnable = Runnable {
            Thread {
                val results = DebianAptBrowser.searchPackages(
                    launcher = launcher,
                    mode = mode,
                    rootfs = rootfs,
                    rawQuery = q,
                    appsOnly = appsOnly,
                    limit = 60
                )
                runOnUiThread {
                    if (gen != aptSearchGeneration) return@runOnUiThread
                    aptSearchResults = results
                    aptSearching = false
                    aptLastSearchedQuery = q
                    if (currentTab == NavTab.STORE) {
                        renderStoreListOnly(rootfs, distro)
                    }
                }
            }.start()
        }
        pendingAptSearch = runnable
        uiHandler.postDelayed(runnable, if (immediate) 0L else 280L)
    }

    private fun showAptPackageDetails(item: AptPackageItem, rootfs: File, distro: DistroKind) {
        val mode = selectedMode
        Thread {
            val info = DebianAptBrowser.getPackageInfo(launcher, mode, rootfs, item.packageName)
            runOnUiThread {
                val b = AlertDialog.Builder(this)
                    .setTitle(item.packageName)
                    .setMessage(info)
                    .setNegativeButton("Close", null)
                if (installingPkgId == null) {
                    if (item.installed) {
                        b.setPositiveButton("Remove") { _, _ -> confirmRemovePackage(item.packageName, distro) }
                    } else {
                        b.setPositiveButton("Install") { _, _ ->
                            installPackagesInternal(
                                pkgId = "apt:${item.packageName}",
                                displayName = item.packageName,
                                packages = listOf(item.packageName),
                                isTurnip = false,
                                isFoot = item.packageName == "foot"
                            )
                        }
                    }
                }
                b.show()
            }
        }.start()
    }

    private fun confirmRemovePackage(pkgName: String, distro: DistroKind) {
        AlertDialog.Builder(this)
            .setTitle("Remove $pkgName?")
            .setMessage("Uninstall $pkgName and unused dependencies from your Linux environment?")
            .setPositiveButton("Remove") { _, _ -> runAptShellAction("rm:$pkgName", "Removing $pkgName…", DebianAptBrowser.buildRemoveCommand(distro, pkgName)) }
            .setNegativeButton("Cancel", null)
            .show()
    }

    private fun updateAptIndex(rootfs: File, distro: DistroKind) {
        runAptShellAction("apt-update", "Updating Debian APT index…", DebianAptBrowser.buildUpdateIndexCommand(distro))
    }

    private fun runAptShellAction(actionId: String, busyLabel: String, shellCmd: String) {
        if (installingPkgId != null) return
        val mode = selectedMode
        val rootfs = rootfsManager.rootfsDirFor(mode)
        if (!rootfsManager.isInstalled(mode)) return
        val distro = AppCatalog.detectDistro(rootfs)

        installingPkgId = actionId
        showBusy(busyLabel, null)
        renderCurrentTab()
        appendLog("=== $busyLabel ===")

        Thread {
            try {
                val proc = launcher.buildProcessBuilder(
                    mode = mode,
                    rootfs = rootfs,
                    guestCommand = listOf("/bin/sh", "-c", shellCmd),
                    enableWayland = false,
                    verbose = false,
                    storageShare = StorageShareMode.OFF
                ).start()
                BufferedReader(InputStreamReader(proc.inputStream)).use { reader ->
                    var line: String?
                    while (reader.readLine().also { line = it } != null) {
                        val l = line ?: continue
                        Log.i(TAG, "[$actionId] $l")
                        appendLog(l)
                    }
                }
                val exitCode = proc.waitFor()
                if (exitCode == 0) {
                    lastInstallError = null
                    appendLog("$busyLabel finished successfully.")
                } else {
                    lastInstallError = "APT operation failed (exit=$exitCode). Check System → Diagnostics Log."
                }
                runOnUiThread {
                    installingPkgId = null
                    hideBusy()
                    aptLastSearchedQuery = ""
                    syncAndroidLauncherInBackground()
                    renderCurrentTab()
                    if (storeSearchQuery.trim().length >= 2) {
                        scheduleAptSearch(rootfs, distro, immediate = true)
                    }
                }
            } catch (t: Throwable) {
                appendLog("APT error: ${t.message}")
                runOnUiThread {
                    installingPkgId = null
                    hideBusy()
                    renderCurrentTab()
                }
            }
        }.start()
    }

    private fun buildStoreCard(app: CatalogApp, rootfs: File, distro: DistroKind): View {
        val installed = AppCatalog.isInstalled(rootfs, app)
        val isBusy = installingPkgId == app.id
        val anyBusy = installingPkgId != null

        val card = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            background = m3.shape(m3.surfaceContainer, 24f)
            setPadding(m3.dp(18), m3.dp(16), m3.dp(16), m3.dp(16))
        }

        val badgeIcon = TextView(this).apply {
            text = when (app.category) {
                "GPU" -> "◈"
                "Browser" -> "◎"
                "Terminal" -> ">_"
                "Audio" -> "♪"
                "Media" -> "▶"
                "Graphics" -> "✦"
                "Office" -> "▤"
                "Files" -> "▣"
                "Dev" -> "{}"
                else -> app.name.take(2).uppercase()
            }
            textSize = 16f
            setTypeface(Typeface.SANS_SERIF, Typeface.BOLD)
            gravity = Gravity.CENTER
            setTextColor(if (installed) m3.onTertiaryContainer else m3.onPrimaryContainer)
            background = m3.shape(if (installed) m3.tertiaryContainer else m3.primaryContainer, 16f)
        }
        card.addView(badgeIcon, LinearLayout.LayoutParams(m3.dp(46), m3.dp(46)))

        val textCol = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(m3.dp(14), 0, m3.dp(12), 0)
        }
        val titleTv = TextView(this).apply {
            text = app.name
            textSize = 15f
            setTypeface(Typeface.SANS_SERIF, Typeface.BOLD)
            setTextColor(m3.onSurface)
        }
        val subTv = TextView(this).apply {
            text = "${app.category} · ${app.description}"
            textSize = 12f
            setTextColor(m3.onSurfaceVariant)
            setPadding(0, m3.dp(2), 0, 0)
        }
        textCol.addView(titleTv)
        textCol.addView(subTv)
        card.addView(textCol, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))

        val actionBtn = when {
            isBusy -> m3.makePillButton(this, "…", m3.surfaceContainerHighest, m3.primary, padH = 16, padV = 10, textSp = 12f) {}
            installed -> {
                val launchCmd = AppCatalog.resolveLaunchCommand(rootfs, app)
                if (launchCmd != null) {
                    m3.makePillButton(this, "Open", m3.tertiaryContainer, m3.onTertiaryContainer, padH = 18, padV = 10, textSp = 12f) {
                        launchDesktopCommand(launchCmd, rootfs, app.name, selectedInputMode)
                    }
                } else {
                    m3.makePillButton(this, "Installed", m3.surfaceContainerHigh, m3.onSurfaceVariant, padH = 14, padV = 10, textSp = 11.5f) {}
                }
            }
            else -> m3.makePillButton(
                this,
                "Install",
                if (anyBusy) m3.surfaceContainerHigh else m3.primary,
                if (anyBusy) m3.onSurfaceVariant else m3.onPrimary,
                padH = 18,
                padV = 10,
                textSp = 12f
            ) {
                if (!anyBusy) installCatalogApp(app)
            }
        }
        card.addView(actionBtn)

        card.layoutParams = LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT,
            ViewGroup.LayoutParams.WRAP_CONTENT
        ).apply { bottomMargin = m3.dp(10) }
        return card
    }

    // -------------------------------------------------------------------------
    // TAB 3: RUNNING (Background Sessions & Resource Manager)
    // -------------------------------------------------------------------------
    private fun renderRunningTab() {
        val active = LinuxSessionService.getActiveSessions()
        val waylandUp = WaylandBridge.isRunning

        // Summary Hero Card
        val hero = m3.makeCard(
            this,
            if (active.isNotEmpty() || waylandUp) m3.surfaceContainer else m3.surfaceContainerLow,
            radiusDp = 28f,
            padH = 22,
            padV = 22
        )
        val heroTitle = TextView(this).apply {
            text = when {
                active.isNotEmpty() -> "${active.size} Active Linux Session(s)"
                waylandUp -> "Servers Idle"
                else -> "Everything Stopped"
            }
            textSize = 20f
            setTypeface(Typeface.SANS_SERIF, Typeface.BOLD)
            setTextColor(m3.onSurface)
        }
        val heroSub = TextView(this).apply {
            text = when {
                active.isNotEmpty() -> "Wayland compositor & AAudio are running. When the last app stops, all background daemons shut down automatically."
                waylandUp -> "No Linux apps active. Tap Stop All to release Wayland & AAudio servers."
                else -> "Zero Linux processes, zero background CPU or RAM overhead."
            }
            textSize = 13f
            setTextColor(m3.onSurfaceVariant)
            setPadding(0, m3.dp(6), 0, m3.dp(16))
        }
        hero.addView(heroTitle)
        hero.addView(heroSub)

        val btnRow = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL }
        val stopAllBtn = m3.makePillButton(
            this,
            "Stop All & Clean Daemons",
            if (active.isNotEmpty() || waylandUp) m3.errorContainer else m3.surfaceContainerHigh,
            if (active.isNotEmpty() || waylandUp) m3.onErrorContainer else m3.onSurfaceVariant,
            padH = 18,
            padV = 12,
            textSp = 12.5f
        ) {
            LinuxSessionService.stopAll(this)
            appendLog("Stopped all sessions, Wayland, AAudio, and background daemons.")
        }
        val sweepBtn = m3.makePillButton(
            this,
            "Sweep Orphans",
            m3.secondaryContainer,
            m3.onSecondaryContainer,
            padH = 16,
            padV = 12,
            textSp = 12.5f
        ) {
            LinuxSessionService.pruneOrphans(this, rootfsManager.rootfsDirFor(selectedMode))
            appendLog("Swept idle orphan processes inside ${rootfsManager.rootfsDirFor(selectedMode).name}.")
        }
        btnRow.addView(stopAllBtn, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.3f).apply {
            rightMargin = m3.dp(8)
        })
        btnRow.addView(sweepBtn, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        hero.addView(btnRow)
        pageContent.addView(
            hero,
            LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                bottomMargin = m3.dp(14)
            }
        )

        if (active.isNotEmpty()) {
            pageContent.addView(m3.makeSectionTitle(this, "ACTIVE SESSIONS"))
            for (session in active) {
                pageContent.addView(buildSessionCard(session))
            }
        }

        // Quick custom command launcher (cleanly tucked here instead of cluttering Apps)
        pageContent.addView(m3.makeSectionTitle(this, "RUN CUSTOM COMMAND"))
        val cmdCard = m3.makeCard(this, m3.surfaceContainer, radiusDp = 24f, padH = 16, padV = 14)
        val cmdRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
        }
        val cmdInput = EditText(this).apply {
            setText(lastCustomCommand)
            hint = "/usr/bin/foot /bin/bash"
            setTextColor(m3.onSurface)
            setHintTextColor(m3.onSurfaceVariant)
            background = null
            textSize = 13f
            typeface = Typeface.MONOSPACE
            isSingleLine = true
        }
        val runBtn = m3.makePillButton(this, "Run", m3.primary, m3.onPrimary, padH = 18, padV = 10, textSp = 12.5f) {
            lastCustomCommand = cmdInput.text.toString().trim()
            val args = lastCustomCommand.split(Regex("\\s+")).filter { it.isNotEmpty() }
            launchDesktopCommand(args, inputModeOverride = selectedInputMode)
        }
        cmdRow.addView(cmdInput, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        cmdRow.addView(runBtn)
        cmdCard.addView(cmdRow)
        pageContent.addView(cmdCard)
    }

    private fun buildSessionCard(session: ActiveSessionInfo): View {
        val card = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            background = m3.shape(m3.surfaceContainer, 22f)
            setPadding(m3.dp(18), m3.dp(14), m3.dp(14), m3.dp(14))
        }
        val col = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        val title = TextView(this).apply {
            text = session.label
            textSize = 15f
            setTypeface(Typeface.SANS_SERIF, Typeface.BOLD)
            setTextColor(m3.onSurface)
        }
        val meta = TextView(this).apply {
            text = "${session.mode.cliValue} · ${session.inputMode.label} · ${session.command}"
            textSize = 11.5f
            setTextColor(m3.onSurfaceVariant)
            setPadding(0, m3.dp(2), 0, 0)
        }
        col.addView(title)
        col.addView(meta)
        card.addView(col, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))

        val cmdParts = session.command.split(" ").filter { it.isNotEmpty() }
        val openWinId = WaylandBridge.findWindowIdForApp(cmdParts, session.label)
        if (openWinId != null) {
            val openBtn = m3.makePillButton(
                this,
                "Open",
                m3.primaryContainer,
                m3.onPrimaryContainer,
                padH = 14,
                padV = 9,
                textSp = 12f
            ) {
                WaylandBridge.bringWindowToFront(this, openWinId)
            }
            card.addView(openBtn, LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                rightMargin = m3.dp(8)
            })
        }

        val killBtn = m3.makePillButton(
            this,
            "Kill",
            m3.errorContainer,
            m3.onErrorContainer,
            padH = 16,
            padV = 9,
            textSp = 12f
        ) {
            LinuxSessionService.stopSession(this, session.id)
            appendLog("Terminated session #${session.id} (${session.label}).")
        }
        card.addView(killBtn)

        card.layoutParams = LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT,
            ViewGroup.LayoutParams.WRAP_CONTENT
        ).apply { bottomMargin = m3.dp(10) }
        return card
    }

    // -------------------------------------------------------------------------
    // TAB 4: SYSTEM (Runtime, GPU Turnip, Android Storage, Distro, Logs)
    // -------------------------------------------------------------------------
    private fun renderSystemTab() {
        val rootfs = rootfsManager.rootfsDirFor(selectedMode)
        val hasAdreno = DeviceProfile.hasAdrenoKgsl()
        val hasTurnip = hasAdreno && DeviceProfile.findTurnipIcd(rootfs) != null
        val hasMesaDri = DeviceProfile.hasMesaDri(rootfs)
        val hasVirgl = launcher.virglServerBin.isFile
        val hasNativeGles = launcher.glesServerBin.isFile && launcher.guestEglSo.isFile
        val gpuBackend = DeviceProfile.resolveActiveGpuBackend(
            rootfs = rootfs,
            enableGpu = turnipEnabled,
            virglServerAvailable = hasVirgl,
            glesServerAvailable = hasNativeGles,
            overrideMode = gpuBackendOverride
        )
        val gpuName = deviceProfile?.gpuRenderer?.ifBlank { deviceProfile?.gpuFamily?.label } ?: "Android GPU"

        // Runtime Mode Card
        pageContent.addView(m3.makeSectionTitle(this, "EXECUTION RUNTIME"))
        val rtCard = m3.makeCard(this, m3.surfaceContainer, radiusDp = 24f, padH = 18, padV = 16)
        if (rootStatus != RootStatus.UNAVAILABLE || selectedMode == ExecutionMode.ROOT) {
            rtCard.addView(
                m3.makeSegmentedToggle(
                    this,
                    listOf(
                        "Rootless (unotify)" to (selectedMode == ExecutionMode.ROOTLESS),
                        "Root (chroot)" to (selectedMode == ExecutionMode.ROOT)
                    )
                ) { idx ->
                    selectedMode = if (idx == 0) ExecutionMode.ROOTLESS else ExecutionMode.ROOT
                    persistLauncherRuntimePrefs()
                    syncAndroidLauncherInBackground()
                    renderCurrentTab()
                }
            )
        } else {
            rtCard.addView(TextView(this).apply {
                text = "Rootless Mode (seccomp_unotify)"
                textSize = 14.5f
                setTypeface(Typeface.SANS_SERIF, Typeface.BOLD)
                setTextColor(m3.onSurface)
            })
        }
        val rtDesc = TextView(this).apply {
            text = when {
                selectedMode == ExecutionMode.ROOT -> "KernelSU / su chroot with full apt/dpkg, hardware GPU, and isolated mounts."
                rootStatus == RootStatus.UNAVAILABLE -> "Zero-root VFS virtualization — automatically active on this stock Android device."
                else -> "Zero-root seccomp_unotify VFS virtualization — works on any stock Android."
            }
            textSize = 12f
            setTextColor(m3.onSurfaceVariant)
            setPadding(m3.dp(4), m3.dp(8), m3.dp(4), 0)
        }
        rtCard.addView(rtDesc)
        pageContent.addView(rtCard)

        // Hardware & Storage Card
        pageContent.addView(m3.makeSectionTitle(this, "HARDWARE & STORAGE"))
        val hwCard = m3.makeCard(this, m3.surfaceContainer, radiusDp = 24f, padH = 18, padV = 16)

        // Universal GPU row (adapts automatically to Adreno Turnip+Zink vs Universal VirGL Hardware GPU)
        val gpuRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
        }
        val gpuTextCol = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        gpuTextCol.addView(TextView(this).apply {
            text = if (hasAdreno) "Hardware GPU (Turnip / VirGL)" else "Hardware GPU Acceleration"
            textSize = 14.5f
            setTypeface(Typeface.SANS_SERIF, Typeface.BOLD)
            setTextColor(m3.onSurface)
        })
        gpuTextCol.addView(TextView(this).apply {
            val hasVenus = DeviceProfile.findVenusIcd(rootfs) != null
            text = when {
                gpuBackend == ActiveGpuBackend.TURNIP_ZINK -> "Active · $gpuName (Turnip Vulkan 1.4 + Zink)"
                gpuBackend == ActiveGpuBackend.VIRGL_GLES && hasNativeGles && hasVenus -> "Active · Native GLES3 + Vulkan Venus ($gpuName)"
                gpuBackend == ActiveGpuBackend.VIRGL_GLES && hasNativeGles -> "Active · Native GLES3 Zero-Copy ($gpuName)"
                gpuBackend == ActiveGpuBackend.VIRGL_GLES && hasVenus -> "Active · VirGL + Vulkan Venus ($gpuName)"
                gpuBackend == ActiveGpuBackend.VIRGL_GLES -> "Active · VirGL Hardware GPU ($gpuName)"
                !turnipEnabled && (hasTurnip || hasNativeGles || (hasVirgl && hasMesaDri)) -> "Paused — using CPU software renderer"
                hasAdreno -> "Install Turnip Vulkan or Mesa GPU drivers in Store"
                else -> "Install Mesa GPU drivers to accelerate $gpuName"
            }
            textSize = 12f
            setTextColor(m3.onSurfaceVariant)
        })
        val canToggleGpu = hasTurnip || hasNativeGles || (hasVirgl && hasMesaDri)
        val gpuBtn = if (canToggleGpu) {
            m3.makePillButton(
                this,
                if (turnipEnabled) "Enabled" else "Off",
                if (turnipEnabled) m3.tertiaryContainer else m3.surfaceContainerHigh,
                if (turnipEnabled) m3.onTertiaryContainer else m3.onSurfaceVariant,
                padH = 16,
                padV = 9,
                textSp = 12f
            ) {
                turnipEnabled = !turnipEnabled
                persistLauncherRuntimePrefs()
                renderCurrentTab()
            }
        } else {
            val targetId = if (hasAdreno) "turnip-kgsl" else "mesa-gpu"
            m3.makePillButton(this, "Install", m3.primary, m3.onPrimary, padH = 16, padV = 9, textSp = 12f) {
                AppCatalog.findById(targetId)?.let { installCatalogApp(it) }
            }
        }
        gpuRow.addView(gpuTextCol, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        gpuRow.addView(gpuBtn)
        hwCard.addView(gpuRow)

        // Diagnostic GPU backend selector (isolates regressions across Adreno/Mali/Xclipse/PowerVR)
        val backendOptions = buildList {
            add(GpuBackendOverride.AUTO)
            if (hasTurnip) add(GpuBackendOverride.TURNIP_ZINK)
            if (hasNativeGles || (hasVirgl && hasMesaDri)) add(GpuBackendOverride.NATIVE_GLES)
            add(GpuBackendOverride.SOFTWARE)
        }
        if (backendOptions.size > 2) {
            val backendToggle = m3.makeSegmentedToggle(
                this,
                backendOptions.map { it.label to (gpuBackendOverride == it) }
            ) { idx ->
                gpuBackendOverride = backendOptions[idx]
                uiPrefs.edit().putString(GpuBackendOverride.PREF_KEY, gpuBackendOverride.prefValue).apply()
                renderCurrentTab()
            }
            backendToggle.layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT
            ).apply { topMargin = m3.dp(10) }
            hwCard.addView(backendToggle)
        }

        hwCard.addView(m3.makeDivider(this))

        // Render Scale / Performance Mode row
        val dmScale = resources.displayMetrics
        val scaledW = WaylandWindowActivity.computeScaledDimension(dmScale.widthPixels, displayScalePct)
        val scaledH = WaylandWindowActivity.computeScaledDimension(dmScale.heightPixels, displayScalePct)
        hwCard.addView(TextView(this).apply {
            text = "Render Scale (${scaledW}×${scaledH})"
            textSize = 14.5f
            setTypeface(Typeface.SANS_SERIF, Typeface.BOLD)
            setTextColor(m3.onSurface)
        })
        hwCard.addView(TextView(this).apply {
            text = "Lower scale cuts GPU fill-rate & readback up to 2.8× for higher 3D/WebGL FPS."
            textSize = 12f
            setTextColor(m3.onSurfaceVariant)
            setPadding(0, m3.dp(2), 0, m3.dp(8))
        })
        hwCard.addView(
            m3.makeSegmentedToggle(
                this,
                listOf(
                    "Native 100%" to (displayScalePct == 100),
                    "Balanced 75%" to (displayScalePct == 75),
                    "Fast 60%" to (displayScalePct == 60)
                )
            ) { idx ->
                displayScalePct = when (idx) {
                    1 -> 75
                    2 -> 60
                    else -> 100
                }
                uiPrefs.edit().putInt(WaylandWindowActivity.PREF_DISPLAY_SCALE_PCT, displayScalePct).apply()
                renderCurrentTab()
            }
        )

        hwCard.addView(m3.makeDivider(this))

        // Android Storage row
        val storTitle = TextView(this).apply {
            text = "Android Shared Storage (/mnt/android)"
            textSize = 14.5f
            setTypeface(Typeface.SANS_SERIF, Typeface.BOLD)
            setTextColor(m3.onSurface)
            setPadding(0, 0, 0, m3.dp(8))
        }
        hwCard.addView(storTitle)
        hwCard.addView(
            m3.makeSegmentedToggle(
                this,
                listOf(
                    "Off" to (selectedStorageMode == StorageShareMode.OFF),
                    "Read-Only" to (selectedStorageMode == StorageShareMode.READ_ONLY),
                    "Read-Write" to (selectedStorageMode == StorageShareMode.READ_WRITE)
                )
            ) { idx ->
                when (idx) {
                    0 -> {
                        selectedStorageMode = StorageShareMode.OFF
                        persistLauncherRuntimePrefs()
                        renderCurrentTab()
                    }
                    1 -> {
                        selectedStorageMode = StorageShareMode.READ_ONLY
                        persistLauncherRuntimePrefs()
                        renderCurrentTab()
                    }
                    2 -> confirmEnableRwStorage()
                }
            }
        )

        hwCard.addView(m3.makeDivider(this))

        // Optional floating keyboard button (iDroid-style: off by default so nothing blocks the window)
        val kbRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
        }
        val kbCol = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        kbCol.addView(TextView(this).apply {
            text = "Floating Keyboard Button (⌨)"
            textSize = 14.5f
            setTypeface(Typeface.SANS_SERIF, Typeface.BOLD)
            setTextColor(m3.onSurface)
        })
        kbCol.addView(TextView(this).apply {
            text = "Show a corner ⌨ button in Linux windows (always available in top pull-down bar)"
            textSize = 12f
            setTextColor(m3.onSurfaceVariant)
        })
        val kbToggle = m3.makePillButton(
            this,
            if (showFloatingKbButton) "On" else "Off",
            if (showFloatingKbButton) m3.tertiaryContainer else m3.surfaceContainerHigh,
            if (showFloatingKbButton) m3.onTertiaryContainer else m3.onSurfaceVariant,
            padH = 16,
            padV = 9,
            textSp = 12f
        ) {
            showFloatingKbButton = !showFloatingKbButton
            uiPrefs.edit().putBoolean(WaylandWindowActivity.PREF_FLOATING_KB_BTN, showFloatingKbButton).apply()
            renderCurrentTab()
        }
        kbRow.addView(kbCol, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        kbRow.addView(kbToggle)
        hwCard.addView(kbRow)

        hwCard.addView(m3.makeDivider(this))

        // Optional Android App Drawer & Shortcuts integration
        val launcherRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
        }
        val launcherCol = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        val installedKnownCount = LauncherShortcutManager.countSupportedInstalled(rootfs)
        launcherCol.addView(TextView(this).apply {
            text = "Show Linux Apps in Android Launcher"
            textSize = 14.5f
            setTypeface(Typeface.SANS_SERIF, Typeface.BOLD)
            setTextColor(m3.onSurface)
        })
        launcherCol.addView(TextView(this).apply {
            text = if (showInAndroidLauncher) {
                "Active · $installedKnownCount app(s) exposed in Android App Drawer & quick shortcuts. Tap ↗ on any app tile to pin custom apps to Home Screen."
            } else {
                "Off · Enable to expose installed Linux apps in Android's App Drawer (you can also pin any app to Home Screen via ↗ in Apps)."
            }
            textSize = 12f
            setTextColor(m3.onSurfaceVariant)
        })
        val launcherToggle = m3.makePillButton(
            this,
            if (showInAndroidLauncher) "On" else "Off",
            if (showInAndroidLauncher) m3.tertiaryContainer else m3.surfaceContainerHigh,
            if (showInAndroidLauncher) m3.onTertiaryContainer else m3.onSurfaceVariant,
            padH = 16,
            padV = 9,
            textSp = 12f
        ) {
            showInAndroidLauncher = !showInAndroidLauncher
            LauncherShortcutManager.setDrawerIntegrationEnabled(this, showInAndroidLauncher)
            persistLauncherRuntimePrefs()
            syncAndroidLauncherInBackground(showToast = true)
            renderCurrentTab()
        }
        launcherRow.addView(launcherCol, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        launcherRow.addView(launcherToggle)
        hwCard.addView(launcherRow)

        pageContent.addView(hwCard)

        // Distro Management Card
        pageContent.addView(m3.makeSectionTitle(this, "LINUX ENVIRONMENT"))
        val distroCard = m3.makeCard(this, m3.surfaceContainer, radiusDp = 24f, padH = 18, padV = 16)
        val installed = rootfsManager.isInstalled(selectedMode)
        val distroLabel = if (installed) AppCatalog.detectDistro(rootfs).label else "None installed"
        distroCard.addView(TextView(this).apply {
            text = "Current (${selectedMode.cliValue}): $distroLabel"
            textSize = 14f
            setTypeface(Typeface.SANS_SERIF, Typeface.BOLD)
            setTextColor(m3.onSurface)
            setPadding(0, 0, 0, m3.dp(12))
        })
        val distroBtns = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL }
        val debReinstall = m3.makePillButton(
            this,
            if (installed) "Reinstall Debian Testing" else "Install Debian Testing",
            m3.primaryContainer,
            m3.onPrimaryContainer,
            padH = 14,
            padV = 11,
            textSp = 12f
        ) { confirmReinstall(DistroPreset.DEBIAN_TESTING) }
        distroBtns.addView(debReinstall, LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT))
        distroCard.addView(distroBtns)
        pageContent.addView(distroCard)

        // App Updates Card (GitHub Releases self-updater)
        pageContent.addView(m3.makeSectionTitle(this, "APP UPDATES"))
        val updCard = m3.makeCard(this, m3.surfaceContainer, radiusDp = 24f, padH = 18, padV = 16)
        val curVer = AppUpdateManager.currentVersionName(this)
        val res = updateCheckResult
        val updTopRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
        }
        val updInfoCol = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        updInfoCol.addView(TextView(this).apply {
            text = "Linux Runner v$curVer"
            textSize = 14.5f
            setTypeface(Typeface.SANS_SERIF, Typeface.BOLD)
            setTextColor(m3.onSurface)
        })
        updInfoCol.addView(TextView(this).apply {
            text = when {
                downloadingUpdate -> "Downloading update APK and verifying SHA-256…"
                checkingUpdates -> "Checking GitHub Releases…"
                res?.error != null -> "Check failed: ${res.error}"
                res?.isUpdateAvailable == true && res.latestRelease != null ->
                    "New version ready: ${res.latestRelease.tagName}"
                res != null -> "Up to date (${res.latestRelease?.tagName ?: "v$curVer"})"
                else -> "Checks GitHub Releases (crisazas/linux-android-runner)"
            }
            textSize = 12f
            setTextColor(if (res?.isUpdateAvailable == true) m3.primary else m3.onSurfaceVariant)
        })
        val updActionBtn = when {
            downloadingUpdate || checkingUpdates -> m3.makePillButton(
                this, "…", m3.surfaceContainerHighest, m3.primary, padH = 16, padV = 9, textSp = 12f
            ) {}
            res?.isUpdateAvailable == true && res.latestRelease != null -> m3.makePillButton(
                this, "Update ${res.latestRelease.tagName}", m3.primary, m3.onPrimary, padH = 16, padV = 9, textSp = 12f
            ) { showUpdateReleaseDialog(res.latestRelease) }
            else -> m3.makePillButton(
                this, "Check Now", m3.primaryContainer, m3.onPrimaryContainer, padH = 16, padV = 9, textSp = 12f
            ) { checkAppUpdatesInBackground(silent = false) }
        }
        updTopRow.addView(updInfoCol, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).apply {
            rightMargin = m3.dp(10)
        })
        updTopRow.addView(updActionBtn)
        updCard.addView(updTopRow)

        updCard.addView(m3.makeDivider(this))

        val preRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
        }
        val preCol = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        preCol.addView(TextView(this).apply {
            text = "Include Pre-Releases (alpha / beta)"
            textSize = 13.5f
            setTypeface(Typeface.SANS_SERIF, Typeface.BOLD)
            setTextColor(m3.onSurface)
        })
        preCol.addView(TextView(this).apply {
            text = "Receive incremental pre-1.0 builds directly from CI"
            textSize = 11.5f
            setTextColor(m3.onSurfaceVariant)
        })
        val preToggle = m3.makePillButton(
            this,
            if (includePrereleases) "On" else "Off",
            if (includePrereleases) m3.tertiaryContainer else m3.surfaceContainerHigh,
            if (includePrereleases) m3.onTertiaryContainer else m3.onSurfaceVariant,
            padH = 16,
            padV = 8,
            textSp = 12f
        ) {
            includePrereleases = !includePrereleases
            AppUpdateManager.setIncludePrereleases(this, includePrereleases)
            checkAppUpdatesInBackground(silent = false)
            renderCurrentTab()
        }
        preRow.addView(preCol, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        preRow.addView(preToggle)
        updCard.addView(preRow)
        pageContent.addView(updCard)

        // Diagnostics & Activity Log Card
        pageContent.addView(m3.makeSectionTitle(this, "DIAGNOSTICS LOG"))
        val logCard = m3.makeCard(this, m3.surfaceContainerLow, radiusDp = 22f, padH = 16, padV = 14)
        val logTv = TextView(this).apply {
            typeface = Typeface.MONOSPACE
            textSize = 10.5f
            setTextColor(m3.onTertiaryContainer)
            text = if (logLines.isEmpty()) "No log messages yet." else logLines.takeLast(40).joinToString("\n")
        }
        logCard.addView(logTv)
        pageContent.addView(logCard)
    }

    private fun confirmEnableRwStorage() {
        AlertDialog.Builder(this)
            .setTitle("Enable Read-Write /mnt/android?")
            .setMessage("Linux apps will be able to modify or delete files in your Android storage (Downloads, DCIM, Documents).")
            .setPositiveButton("Enable Read-Write") { _, _ ->
                selectedStorageMode = StorageShareMode.READ_WRITE
                persistLauncherRuntimePrefs()
                renderCurrentTab()
            }
            .setNegativeButton("Cancel", null)
            .show()
    }

    private fun confirmReinstall(preset: DistroPreset) {
        if (!rootfsManager.isInstalled(selectedMode)) {
            startBootstrap(preset)
            return
        }
        AlertDialog.Builder(this)
            .setTitle("Replace ${selectedMode.cliValue} rootfs?")
            .setMessage("This will replace the current ${selectedMode.cliValue} environment with ${preset.displayName}.")
            .setPositiveButton("Install") { _, _ -> startBootstrap(preset) }
            .setNegativeButton("Cancel", null)
            .show()
    }

    private fun refreshDeviceProfile() {
        Thread {
            val st = launcher.checkRootStatus()
            rootStatus = st
            val profile = DeviceProfile.probe(this, st)
            deviceProfile = profile
            Log.i(TAG, "ROOT_STATUS=$st PROFILE=${profile.summaryBadge()}")
            runOnUiThread {
                updateTopChrome()
            }
        }.start()
    }

    private fun handleIntentExtras(intent: Intent?) {
        val modeStr = intent?.getStringExtra("mode")
        if (modeStr == ExecutionMode.ROOT.cliValue) {
            selectedMode = ExecutionMode.ROOT
        } else if (modeStr == ExecutionMode.ROOTLESS.cliValue) {
            selectedMode = ExecutionMode.ROOTLESS
        }
        intent?.getStringExtra("input")?.let { selectedInputMode = InputMode.fromCli(it) }
        intent?.getStringExtra("storage")?.let { selectedStorageMode = StorageShareMode.fromCli(it) }
        if (intent?.hasExtra("turnip") == true) {
            turnipEnabled = intent.getBooleanExtra("turnip", true)
        }
        intent?.getStringExtra("tab")?.let { tabId ->
            NavTab.values().firstOrNull { it.id == tabId }?.let { currentTab = it }
        }
        rebuildBottomNav()
        renderCurrentTab()

        val action = intent?.getStringExtra("action") ?: return
        val explicitRootfs = intent.getStringExtra("rootfs")?.let { File(it) }
        when (action) {
            "bootstrap" -> {
                val presetName = intent.getStringExtra("preset") ?: DistroPreset.DEBIAN_TESTING.id
                val preset = if (presetName == DistroPreset.ALPINE_FOOT.id) {
                    DistroPreset.ALPINE_FOOT
                } else {
                    DistroPreset.DEBIAN_TESTING
                }
                startBootstrap(preset, autoLaunchFirstApp = intent.getBooleanExtra("autolaunch", false))
            }
            "install_app" -> {
                val appId = intent.getStringExtra("app_id") ?: return
                AppCatalog.findById(appId)?.let { installCatalogApp(it) }
            }
            "selftest" -> {
                val rootfs = explicitRootfs ?: rootfsManager.rootfsDirFor(selectedMode)
                runCliSelfTest(rootfs, intent.getStringExtra("cmd"))
            }
            "gui" -> {
                val rootfs = explicitRootfs ?: rootfsManager.rootfsDirFor(selectedMode)
                val cmdStr = intent.getStringExtra("cmd") ?: "/usr/bin/foot /bin/bash"
                val cmd = cmdStr.trim().split(Regex("\\s+")).filter { it.isNotEmpty() }
                launchDesktopCommand(cmd, rootfsOverride = rootfs)
            }
        }
    }

    private fun showBusy(title: String, percent: Int? = null) {
        runOnUiThread {
            busyBanner.visibility = View.VISIBLE
            busyTitle.text = if (percent != null) "$percent% · $title" else title
            if (percent == null) {
                busyBar.isIndeterminate = true
            } else {
                busyBar.isIndeterminate = false
                busyBar.progress = percent
            }
        }
    }

    private fun hideBusy() {
        runOnUiThread {
            busyBanner.visibility = View.GONE
        }
    }

    private fun startBootstrap(preset: DistroPreset, autoLaunchFirstApp: Boolean = false) {
        if (installing) return
        installing = true
        showBusy("Preparing ${preset.displayName}…", 0)
        appendLog("=== Installing ${preset.displayName} (${selectedMode.cliValue}) ===")

        Thread {
            try {
                val dir = rootfsManager.installPreset(selectedMode, preset) { prog ->
                    Log.i(TAG, "[bootstrap ${prog.percent}%] ${prog.message}")
                    showBusy(prog.message, prog.percent)
                }
                Log.i(TAG, "BOOTSTRAP_OK rootfs=${dir.absolutePath}")
                appendLog("Installed rootfs at ${dir.absolutePath}")
                runOnUiThread {
                    installing = false
                    hideBusy()
                    currentTab = NavTab.APPS
                    syncAndroidLauncherInBackground()
                    rebuildBottomNav()
                    renderCurrentTab()
                    if (autoLaunchFirstApp) {
                        DesktopEntryParser.scanApps(dir).firstOrNull()?.let {
                            launchDesktopCommand(it.execArgs, dir, it.name)
                        }
                    }
                }
            } catch (t: Throwable) {
                Log.e(TAG, "BOOTSTRAP_FAILED", t)
                appendLog("Setup failed: ${t.javaClass.simpleName}: ${t.message}")
                runOnUiThread {
                    installing = false
                    hideBusy()
                    renderCurrentTab()
                }
            }
        }.start()
    }

    private fun installCatalogApp(app: CatalogApp) {
        val rootfs = rootfsManager.rootfsDirFor(selectedMode)
        val distro = AppCatalog.detectDistro(rootfs)

        lastInstallError?.let { errMsg ->
            val errCard = LinearLayout(this).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                background = m3.shape(m3.errorContainer, 20f)
                setPadding(m3.dp(16), m3.dp(12), m3.dp(12), m3.dp(12))
            }
            val errTv = TextView(this).apply {
                text = errMsg
                textSize = 12f
                setTextColor(m3.onErrorContainer)
            }
            val dismissBtn = m3.makePillButton(this, "Dismiss", m3.surfaceContainer, m3.onSurface, padH = 12, padV = 6, textSp = 11f) {
                lastInstallError = null
                renderCurrentTab()
            }
            errCard.addView(errTv, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).apply {
                rightMargin = m3.dp(8)
            })
            errCard.addView(dismissBtn)
            pageContent.addView(
                errCard,
                LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                    bottomMargin = m3.dp(12)
                }
            )
        }
        val packages = AppCatalog.packagesFor(distro, app)
        if (packages.isEmpty()) return
        installPackagesInternal(app.id, app.name, packages, isTurnip = app.id == "turnip-kgsl", isFoot = app.id == "foot")
    }

    private fun installRawPackages(label: String, packages: List<String>) {
        installPackagesInternal("custom:$label", label, packages, isTurnip = false, isFoot = "foot" in packages)
    }

    private fun installPackagesInternal(
        pkgId: String,
        displayName: String,
        packages: List<String>,
        isTurnip: Boolean,
        isFoot: Boolean
    ) {
        if (installingPkgId != null) return
        val mode = selectedMode
        val rootfs = rootfsManager.rootfsDirFor(mode)
        if (!rootfsManager.isInstalled(mode)) return
        val distro = AppCatalog.detectDistro(rootfs)

        lastInstallError?.let { errMsg ->
            val errCard = LinearLayout(this).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                background = m3.shape(m3.errorContainer, 20f)
                setPadding(m3.dp(16), m3.dp(12), m3.dp(12), m3.dp(12))
            }
            val errTv = TextView(this).apply {
                text = errMsg
                textSize = 12f
                setTextColor(m3.onErrorContainer)
            }
            val dismissBtn = m3.makePillButton(this, "Dismiss", m3.surfaceContainer, m3.onSurface, padH = 12, padV = 6, textSp = 11f) {
                lastInstallError = null
                renderCurrentTab()
            }
            errCard.addView(errTv, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).apply {
                rightMargin = m3.dp(8)
            })
            errCard.addView(dismissBtn)
            pageContent.addView(
                errCard,
                LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                    bottomMargin = m3.dp(12)
                }
            )
        }

        installingPkgId = pkgId
        showBusy("Installing $displayName via ${distro.pkgManagerName}…", null)
        renderCurrentTab()
        appendLog("=== Installing $displayName [${packages.joinToString(", ")}] ===")

        Thread {
            try {
                var succeeded = false
                val shellCmd = AppCatalog.buildShellInstallCommand(distro, packages)
                val proc = launcher.buildProcessBuilder(
                    mode = mode,
                    rootfs = rootfs,
                    guestCommand = listOf("/bin/sh", "-c", shellCmd),
                    enableWayland = false,
                    verbose = false,
                    storageShare = StorageShareMode.OFF
                ).start()

                BufferedReader(InputStreamReader(proc.inputStream)).use { reader ->
                    var line: String?
                    while (reader.readLine().also { line = it } != null) {
                        val l = line ?: continue
                        Log.i(TAG, "[pkg:$pkgId] $l")
                        appendLog(l)
                    }
                }
                val exitCode = proc.waitFor()
                if (exitCode == 0) {
                    succeeded = true
                } else if (mode == ExecutionMode.ROOTLESS && distro == DistroKind.ALPINE) {
                    rootfsManager.installAlpinePackages(rootfs, packages) { prog ->
                        showBusy(prog.message, prog.percent)
                    }
                    succeeded = true
                }

                if (succeeded) {
                    if (isTurnip) {
                        rootfsManager.installTurnipKgsl(rootfs, launcher.nativeLibDir) { prog ->
                            Log.i(TAG, "[turnip ${prog.percent}%] ${prog.message}")
                            showBusy(prog.message, prog.percent)
                        }
                    }
                    if (isFoot) {
                        rootfsManager.writeFootDefaults(rootfs, isDebian = distro == DistroKind.DEBIAN)
                    }
                    Log.i(TAG, "PKG_INSTALL_OK app=$pkgId mode=${mode.cliValue} distro=${distro.name}")
                    appendLog("Installed $displayName successfully!")
                    lastInstallError = null
                } else {
                    Log.e(TAG, "PKG_INSTALL_FAILED app=$pkgId exit=$exitCode")
                    appendLog("Install failed (exit=$exitCode).")
                    lastInstallError = "Failed to install $displayName (exit=$exitCode). Check System → Diagnostics Log."
                }

                runOnUiThread {
                    installingPkgId = null
                    hideBusy()
                    aptLastSearchedQuery = ""
                    syncAndroidLauncherInBackground()
                    renderCurrentTab()
                    if (storeSearchQuery.trim().length >= 2) {
                        scheduleAptSearch(rootfs, distro, immediate = true)
                    }
                }
            } catch (t: Throwable) {
                Log.e(TAG, "PKG_INSTALL_ERROR app=$pkgId", t)
                appendLog("Install error: ${t.message}")
                runOnUiThread {
                    installingPkgId = null
                    hideBusy()
                    aptLastSearchedQuery = ""
                    syncAndroidLauncherInBackground()
                    renderCurrentTab()
                    if (storeSearchQuery.trim().length >= 2) {
                        scheduleAptSearch(rootfs, distro, immediate = true)
                    }
                }
            }
        }.start()
    }

    private fun launchDesktopCommand(
        command: List<String>,
        rootfsOverride: File? = null,
        label: String? = null,
        inputModeOverride: InputMode = selectedInputMode
    ) {
        if (command.isEmpty()) return
        // If this app already has a live Wayland window open (e.g. Firefox or mpv after
        // returning to Home), bring that existing window straight to the foreground instead
        // of spawning a conflicting duplicate instance.
        val existingWindowId = WaylandBridge.findWindowIdForApp(command, label)
        if (existingWindowId != null && WaylandBridge.bringWindowToFront(this, existingWindowId)) {
            appendLog("Switched to active window #$existingWindowId (${label ?: command.first()}).")
            return
        }
        val rootfs = rootfsOverride ?: rootfsManager.rootfsDirFor(selectedMode)
        if (!rootfs.isDirectory) {
            appendLog("Rootfs not installed at ${rootfs.absolutePath}")
            return
        }
        val dm = resources.displayMetrics
        val w = WaylandWindowActivity.computeScaledDimension(dm.widthPixels, displayScalePct)
        val h = WaylandWindowActivity.computeScaledDimension(dm.heightPixels, displayScalePct)
        appendLog("Launching [${inputModeOverride.label}]: ${command.joinToString(" ")}")
        LinuxSessionService.launchApp(
            context = this,
            mode = selectedMode,
            inputMode = inputModeOverride,
            rootfs = rootfs,
            command = command,
            screenWidth = w,
            screenHeight = h,
            label = label,
            storageShare = selectedStorageMode,
            enableTurnip = turnipEnabled
        )
    }

    private fun runCliSelfTest(rootfs: File, cmdOverride: String? = null) {
        val shellCmd = cmdOverride ?: "ls /etc && cat /etc/os-release"
        appendLog("=== CLI test (${selectedMode.cliValue}): $shellCmd ===")
        Thread {
            try {
                val res = launcher.runBlocking(
                    mode = selectedMode,
                    rootfs = rootfs,
                    guestCommand = listOf("/bin/sh", "-c", shellCmd),
                    enableWayland = false,
                    verbose = true,
                    storageShare = selectedStorageMode,
                    enableTurnip = turnipEnabled
                )
                Log.i(TAG, "SELFTEST exit=${res.exitCode}\n${res.output}")
                appendLog("exit=${res.exitCode}\n${res.output}")
            } catch (t: Throwable) {
                Log.e(TAG, "SELFTEST exception", t)
                appendLog("ERROR: ${t.message}")
            }
        }.start()
    }

    private fun persistLauncherRuntimePrefs() {
        uiPrefs.edit()
            .putString(LauncherShortcutManager.PREF_EXEC_MODE, selectedMode.cliValue)
            .putString(LauncherShortcutManager.PREF_STORAGE_MODE, selectedStorageMode.cliValue)
            .putBoolean(LauncherShortcutManager.PREF_TURNIP_ENABLED, turnipEnabled)
            .apply()
    }

    private fun syncAndroidLauncherInBackground(showToast: Boolean = false) {
        val mode = selectedMode
        val rootfs = rootfsManager.rootfsDirFor(mode)
        Thread {
            val res = LauncherShortcutManager.syncLauncherIntegration(this, rootfs, mode)
            if (showToast) {
                runOnUiThread {
                    val msg = if (showInAndroidLauncher) {
                        "Android Launcher updated: ${res.enabledAliases} app(s) added to App Drawer"
                    } else {
                        "Linux apps hidden from Android App Drawer"
                    }
                    Toast.makeText(this, msg, Toast.LENGTH_SHORT).show()
                }
            }
        }.start()
    }

    private fun pinAppShortcut(app: LinuxDesktopApp, rootfs: File) {
        persistLauncherRuntimePrefs()
        val ok = LauncherShortcutManager.pinAppToHomeScreen(this, app, rootfs, selectedMode)
        if (!ok) {
            Toast.makeText(this, "Your Android launcher does not support pinned shortcuts.", Toast.LENGTH_SHORT).show()
        }
    }

    private fun showAppTileMenu(app: LinuxDesktopApp, rootfs: File) {
        val options = mutableListOf(
            "Launch in Touch Mode",
            "Launch in Trackpad Mode"
        )
        val canPin = LauncherShortcutManager.isPinShortcutSupported(this)
        if (canPin) {
            options += "Add to Android Home Screen"
        }
        AlertDialog.Builder(this)
            .setTitle(app.name)
            .setItems(options.toTypedArray()) { _, which ->
                when (which) {
                    0 -> launchDesktopCommand(app.execArgs, rootfs, app.name, InputMode.TOUCH)
                    1 -> launchDesktopCommand(app.execArgs, rootfs, app.name, InputMode.TRACKPAD)
                    2 -> if (canPin) pinAppShortcut(app, rootfs)
                }
            }
            .show()
    }

    private fun checkAppUpdatesInBackground(silent: Boolean) {
        if (checkingUpdates || downloadingUpdate) return
        checkingUpdates = true
        if (!silent && currentTab == NavTab.SYSTEM) renderCurrentTab()
        Thread {
            val result = AppUpdateManager.checkForUpdates(this)
            runOnUiThread {
                checkingUpdates = false
                updateCheckResult = result
                if (currentTab == NavTab.SYSTEM || (result.isUpdateAvailable && currentTab == NavTab.APPS)) {
                    renderCurrentTab()
                }
                if (!silent) {
                    val msg = when {
                        result.error != null -> "Update check failed: ${result.error}"
                        result.isUpdateAvailable && result.latestRelease != null ->
                            "Update available: ${result.latestRelease.tagName}"
                        else -> "Linux Runner v${result.currentVersion} is up to date"
                    }
                    Toast.makeText(this, msg, Toast.LENGTH_SHORT).show()
                }
            }
        }.start()
    }

    private fun showUpdateReleaseDialog(release: AppReleaseInfo) {
        val sizeMb = if (release.apkSizeBytes > 0L) {
            String.format("%.1f MB", release.apkSizeBytes / (1024.0 * 1024.0))
        } else {
            "APK"
        }
        val notesPreview = release.notes.ifBlank { "New build available on GitHub Releases." }.take(700)
        AlertDialog.Builder(this)
            .setTitle("Update to ${release.tagName} ($sizeMb)")
            .setMessage(notesPreview)
            .setPositiveButton("Download & Install") { _, _ -> startInAppUpdateDownload(release) }
            .setNegativeButton("Later", null)
            .show()
    }

    private fun startInAppUpdateDownload(release: AppReleaseInfo) {
        if (downloadingUpdate) return
        downloadingUpdate = true
        showBusy("Downloading ${release.tagName}…", 0)
        if (currentTab == NavTab.SYSTEM || currentTab == NavTab.APPS) renderCurrentTab()
        appendLog("=== Downloading app update ${release.tagName} (${release.apkName}) ===")

        Thread {
            try {
                val apkFile = AppUpdateManager.downloadApk(this, release) { pct ->
                    showBusy("Downloading ${release.tagName}…", pct)
                }
                runOnUiThread {
                    downloadingUpdate = false
                    hideBusy()
                    if (currentTab == NavTab.SYSTEM || currentTab == NavTab.APPS) renderCurrentTab()
                    if (AppUpdateManager.canRequestPackageInstalls(this)) {
                        AppUpdateManager.launchApkInstaller(this, apkFile)
                    } else {
                        pendingUpdateApk = apkFile
                        AlertDialog.Builder(this)
                            .setTitle("Allow App Updates")
                            .setMessage("Grant 'Install unknown apps' permission for Linux Runner so Android can install ${release.tagName}.")
                            .setPositiveButton("Open Settings") { _, _ ->
                                AppUpdateManager.openUnknownSourcesSettings(this)
                            }
                            .setNegativeButton("Cancel") { _, _ -> pendingUpdateApk = null }
                            .show()
                    }
                }
            } catch (t: Throwable) {
                Log.e(TAG, "App update download failed", t)
                appendLog("Update failed: ${t.message}")
                runOnUiThread {
                    downloadingUpdate = false
                    hideBusy()
                    if (currentTab == NavTab.SYSTEM || currentTab == NavTab.APPS) renderCurrentTab()
                    Toast.makeText(this, "Update download failed: ${t.message}", Toast.LENGTH_LONG).show()
                }
            }
        }.start()
    }

    private fun appendLog(msg: String) {
        synchronized(logLines) {
            for (line in msg.lines()) {
                if (line.isNotEmpty()) logLines.add(line)
            }
            while (logLines.size > 200) logLines.removeAt(0)
        }
        if (currentTab == NavTab.SYSTEM) {
            runOnUiThread { renderCurrentTab() }
        }
    }
}
