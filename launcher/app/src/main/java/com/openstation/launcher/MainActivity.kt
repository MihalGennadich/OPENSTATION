package com.openstation.launcher

import android.Manifest
import android.os.Build
import android.animation.Animator
import android.animation.AnimatorListenerAdapter
import android.animation.ValueAnimator
import android.app.Activity
import android.app.AlertDialog
import android.content.BroadcastReceiver
import android.content.ComponentName
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.content.pm.ApplicationInfo
import android.content.pm.PackageManager
import com.openstation.launcher.market.MarketInstaller
import com.openstation.launcher.market.MarketPrefs
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.LinearGradient
import android.graphics.Outline
import android.graphics.Paint
import android.graphics.PorterDuff
import android.graphics.RectF
import android.graphics.Shader
import android.graphics.Typeface
import android.graphics.drawable.Drawable
import android.graphics.drawable.GradientDrawable
import android.graphics.drawable.StateListDrawable
import android.net.Uri
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.provider.Settings
import android.text.TextUtils
import android.util.TypedValue
import android.view.FocusFinder
import android.view.GestureDetector
import android.view.Gravity
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.View
import android.view.ViewGroup
import android.view.ViewOutlineProvider
import android.view.animation.PathInterpolator
import android.widget.EditText
import android.widget.FrameLayout
import android.widget.GridLayout
import android.widget.HorizontalScrollView
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.ProgressBar
import android.widget.ScrollView
import android.widget.TextView
import android.widget.Toast
import org.json.JSONArray
import org.json.JSONObject
import java.net.HttpURLConnection
import java.net.URL
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.util.TimeZone
import java.util.concurrent.LinkedBlockingQueue
import java.util.concurrent.ThreadPoolExecutor
import java.util.concurrent.TimeUnit
import kotlin.concurrent.thread
import kotlin.math.abs
import kotlin.math.max

class MainActivity : Activity() {

    companion object {
        private const val PKG_OPENSTATION_APPS = StationAppsPolicy.PKG_OPENSTATION_APPS
        private const val PKG_YANDEX_MUSIC = StationAppsPolicy.PKG_YANDEX_MUSIC
        private const val PKG_RADIO = StationAppsPolicy.PKG_RADIO
        private const val APP_GRID_COLUMNS = 6
        private const val STATION_GRID_COLUMNS = 4
        private const val STATION_APPS_WEIGHT = 0.64f
        private const val SETTINGS_TILE_HEIGHT = 54

        @Volatile
        private var activeInstance: java.lang.ref.WeakReference<MainActivity>? = null

        fun showWeatherOverlay(temp: Int, condition: String, conditionText: String, city: String) {
            val act = activeInstance?.get() ?: return
            act.runOnUiThread {
                act.weatherOverlay.showWeather(temp, condition, conditionText, city)
            }
        }

        fun refreshPanelFromService(theme: String) {
            val act = activeInstance?.get() ?: return
            act.runOnUiThread {
                if (act.isDestroyed || act.isFinishing) return@runOnUiThread
                if (act.homeCustomOpen) act.closeHomeCustomizationMenu(immediate = true)
                act.reorderingPkg = null
                if (theme != LiquidGlassKit.currentThemeId) act.applyWallpaperTheme(theme, persist = false)
                act.applyWidgetsVisibility()
                act.syncHomeWidgetsUi()
                act.handler.removeCallbacks(act.widgetEqTickRunnable)
                act.handler.post(act.widgetEqTickRunnable)
                act.loadAndRenderApps()
            }
        }

        fun refreshAppsFromService() {
            val act = activeInstance?.get() ?: return
            act.runOnUiThread {
                act.loadAndRenderApps()
            }
        }

        fun triggerStartupShow() {
            val act = activeInstance?.get() ?: return
            act.runOnUiThread {
                act.runStartupOrbShow()
            }
        }
    }

    private data class AppEntry(
        val pkg: String,
        val label: String,
        val icon: Drawable,
        val intent: Intent,
        val leanback: Boolean,
        val isVirtual: Boolean = false,
        val subtitle: String? = null
    )

    private lateinit var musicAmbientLayer: FrameLayout

    private data class HwTileViews(
        val root: LinearLayout,
        val icon: ImageView,
        val label: TextView
    )

    private data class IconBtnViews(
        val root: FrameLayout,
        val icon: ImageView
    )

    private data class SysItem(
        val iconRes: Int,
        val isSprite: Boolean,
        val label: String,
        val onClick: () -> Unit
    )

    private val handler = Handler(Looper.getMainLooper())
    private var hdmiRenderAllowed = true
    private val hdmiRenderMonitor by lazy {
        HdmiRenderMonitor(this, handler, ::applyHdmiRendering)
    }

    private fun applyHdmiRendering(allowed: Boolean) {
        hdmiRenderAllowed = allowed
        rootFrame.visibility = if (allowed) View.VISIBLE else View.INVISIBLE
        AnimatedSpriteHelper.syncAll(windowActive = allowed)
        heroOrbView.setAnimationEnabled(allowed && heroOrbView.alpha > 0.01f && !screensaverOverlay.isOpen)
        handler.removeCallbacks(widgetEqTickRunnable)
        if (allowed) {
            screensaverOverlay.onHostResume()
            updateClock(force = true)
            refreshMusicSnapshotFromService()
            renderOrbAssistantUi()
            handler.post(widgetEqTickRunnable)
            scheduleScreensaver()
        } else {
            screensaverOverlay.onHostPause()
            handler.removeCallbacks(saverIdleRunnable)
        }
        android.util.Log.i("HdmiRender", "Main UI rendering=" + allowed)
    }

    private val saverIdleRunnable = Runnable {
        if (::screensaverOverlay.isInitialized && !screensaverOverlay.isOpen) {
            if (appsDrawerOpen || homeCustomOpen || appContextOpen || appInfoOpen ||
                LiveOrbState.assistantState in setOf("connecting", "listening", "thinking", "speaking") ||
                (::weatherOverlay.isInitialized && weatherOverlay.visibility == View.VISIBLE)) scheduleScreensaver()
            else openScreensaver()
        }
    }

    private fun scheduleScreensaver() {
        handler.removeCallbacks(saverIdleRunnable)
        if (!hdmiRenderAllowed) return
        val minutes = getSharedPreferences("openstation_ui", MODE_PRIVATE).getInt("screensaver_idle_minutes", ScreensaverIdlePolicy.DEFAULT_MINUTES)
        ScreensaverIdlePolicy.delayMillis(minutes)?.let { handler.postDelayed(saverIdleRunnable, it) }
    }

    private fun openScreensaver() {
        if (!hdmiRenderAllowed) return
        val now = java.util.Date()
        screensaverOverlay.updateClockAndWeather(timeFmt.format(now), fullDateFmt.format(now), null)
        screensaverOverlay.updateMusic(latestMusicSnap, (ivHomeCover.drawable as? android.graphics.drawable.BitmapDrawable)?.bitmap)
        if (::heroOrbView.isInitialized) heroOrbView.setAnimationEnabled(false)
        screensaverOverlay.open()
        handler.removeCallbacks(saverIdleRunnable)
    }
    private val miscRepairHelper by lazy { MiscRepairDialogHelper(this, handler) }
    private val easeOutCubic = PathInterpolator(0.22f, 1f, 0.36f, 1f)

    // Root stage & multi-screen morph architecture
    private lateinit var rootFrame: FrameLayout
    private lateinit var screensaverOverlay: SpatialScreensaverOverlay
    private lateinit var ivBg: ImageView
    private lateinit var shellCol: LinearLayout
    private lateinit var blurCurtainHost: FrameLayout
    private lateinit var ivBlurCurtain: ImageView
    private lateinit var topBar: FrameLayout
    private lateinit var pagesStage: FrameLayout
    private lateinit var page0View: FrameLayout
    private lateinit var page1Scroll: ScrollView
    private lateinit var page2Scroll: ScrollView

    // Persistent morphing Alice Sphere + Hero Response Card + Bottom Dock Bar
    private lateinit var heroOrbView: AliceOrbView
    private lateinit var btnHeroOrbClick: FrameLayout
    private lateinit var heroReplyCard: LinearLayout
    private lateinit var heroReplyHeader: LinearLayout
    private lateinit var heroStateDotBg: GradientDrawable
    private lateinit var tvHeroState: TextView
    private lateinit var tvHeroUser: TextView
    private lateinit var tvHeroReply: TextView
    private lateinit var tvHeroMicroHint: TextView

    // Screen 0: Modular Liquid Glass Home Widgets (OFF by default)
    private lateinit var wLeftCol: LinearLayout
    private lateinit var wRightCol: LinearLayout
    private lateinit var eqWidgetController: HomeEqWidgetController
    private lateinit var wBtCard: LinearLayout
    private lateinit var tvWidgetBtState: TextView
    private lateinit var vWidgetBtDotBg: GradientDrawable
    private lateinit var wWeatherCard: LinearLayout
    private lateinit var tvWidgetWeatherTemp: TextView
    private lateinit var tvWidgetWeatherCity: TextView
    private lateinit var tvWidgetWeatherDesc: TextView
    private lateinit var wRemoteCard: LinearLayout
    private lateinit var tvWidgetRemoteState: TextView
    private var btEnabledState = false
    private var btDiscoverableState = false
    private var startupShowActive = false
    @Volatile private var bootRevealStarted = false
    @Volatile private var returningFromExternalApp = false

    // Overlays: Apps Drawer (DPAD_DOWN), Home Customization (Long-press OK), Anchored App Menu & Info
    private lateinit var appsDrawerOverlay: FrameLayout
    private lateinit var drawerScrollView: ScrollView
    private lateinit var drawerAppsGrid: GridLayout
    private lateinit var tvDrawerStatusPill: TextView
    private lateinit var homeCustomOverlay: FrameLayout
    private lateinit var appContextOverlay: FrameLayout
    private lateinit var appInfoOverlay: FrameLayout
    private var appsDrawerOpen = false
    private var homeCustomOpen = false
    // Control that opened the overlay modal; focus goes back to it on close.
    private var overlayReturnFocus: View? = null
    private var appContextOpen = false
    private var appInfoOpen = false
    private var activeAppEntries: List<AppEntry> = emptyList()
    private val drawerTileViews = LinkedHashMap<String, View>()
    private val screen1TileViews = LinkedHashMap<String, View>()
    private var reorderingPkg: String? = null
    private var okLongPressFired = false
    private var okLongPressAnchor: View? = null
    private val okLongPressRunnable = Runnable {
        okLongPressFired = true
        handleOkLongPress(okLongPressAnchor)
    }

    private lateinit var bottomDockBar: LinearLayout
    private lateinit var bottomDockBg: LiquidGlassKit.RefractiveGlassDrawable
    private lateinit var dockStateDotBg: GradientDrawable
    private lateinit var tvDockState: TextView
    private lateinit var tvDockMusic: TextView
    private lateinit var tvDockReply: TextView
    private lateinit var btnDockHome: LinearLayout

    private var currentPage = 0
    private var currentPagePos = 1f
    private var pageAnimator: ValueAnimator? = null
    private lateinit var swipeDetector: GestureDetector

    // Top bar status & clock
    private lateinit var tvTopClock: TextView
    private lateinit var tvTopDate: TextView
    private lateinit var tvTopWeather: TextView
    private lateinit var tvStatusLine: TextView
    private val pageTabViews = HashMap<Int, TextView>()
    private lateinit var btnStationSettings: LinearLayout
    private var openStationSettingsPanel: LinearLayout? = null
    private var pluginsList: LinearLayout? = null
    private val pluginItemsById = HashMap<String, PluginItem>()
    private lateinit var weatherOverlay: WeatherOverlayView

    // Screen 2: Duo Clock, QR & BORK Station 3D visual
    private lateinit var stationCardTop: FrameLayout
    private lateinit var qrColCard: LinearLayout
    private lateinit var tvClock: TextView
    private lateinit var tvDate: TextView
    private lateinit var tvIpLine: TextView
    private lateinit var tvStationTelemetry: TextView
    private lateinit var ivQr: ImageView
    private lateinit var btnOtaUpdate: TextView
    @Volatile private var otaLatestJson: JSONObject? = null
    private var otaDialog: AlertDialog? = null
    private var otaDialogStatusTv: TextView? = null
    private var otaDialogChangelogTv: TextView? = null
    private var otaDialogInstallBtn: android.widget.Button? = null
    private var lastOtaBtnKey = ""

    // Hardware quick-control tiles (Screen 2)
    private lateinit var tileRing: HwTileViews
    private lateinit var tileMute: HwTileViews
    private lateinit var tileRoute: HwTileViews
    private lateinit var tileEq: HwTileViews
    private lateinit var tileVis: HwTileViews
    private lateinit var tileCec: HwTileViews

    // Quick service strip & modal state (Screen 2)
    private lateinit var btnServicePersona: LinearLayout
    private lateinit var tvServicePersona: TextView
    private lateinit var btnServiceTimers: LinearLayout
    private lateinit var tvServiceTimers: TextView
    private var assistantNameState = "Алиса"
    private var assistantWakePhraseState = "alisa"
    private var assistantWakeAvailablePhrases: Set<String> = emptySet()
    private var assistantVoiceState = "Aoede"
    /** Active backend ("gemini" / "openai"): selects the voice/key config keys. */
    private var assistantProviderState = AssistantPersonalities.PROVIDER_GEMINI
    /** `assistant.voices[]` of the last status (empty = daemon published no catalogue). */
    private var assistantVoiceOptions: List<VoiceOption> = emptyList()
    private var assistantVoiceGenderState = ""
    private var assistantPromptState = ""
    private var lastTimersJson: JSONArray? = null
    private var lastAlarmsJson: JSONArray? = null
    private var lastRingingAlarmJson: JSONObject? = null
    private var lastTimersFetchedMs: Long = 0L
    private var timersScreenRef: TimersScreen? = null
    private var astEchoGuardState = true
    private var astVoiceBargeInMode = "commands"
    private var remoteShortState = "assistant"
    private var remoteDoubleState = "play_pause"
    private var remoteLongState = "next"
    private var remoteLeftLongState = "prev"
    private var remoteRightLongState = "next"
    private var remoteBackLongState = "stop_alarm"
    private var remotePlayDoubleState = "next"

    // Screen 1: Apps grid & Native Yandex Music Vinyl Hero card
    private lateinit var appsGrid: GridLayout
    private lateinit var ivHomeCover: ImageView
    private lateinit var ivMusicBackdrop: ImageView
    private lateinit var viewHomeCoverBorder: View
    private lateinit var tvHomeSourceBadge: TextView
    private lateinit var tvHomeCodecBadge: TextView
    private lateinit var tvHomeAuthBadge: TextView
    private lateinit var tvHomeTrackTitle: TextView
    private lateinit var tvHomeTrackArtist: TextView
    private lateinit var pbHomeTrack: ProgressBar
    private lateinit var tvHomeTrackTime: TextView
    private lateinit var btnHomeWave: LinearLayout
    private lateinit var btnHomePrev: IconBtnViews
    private lateinit var btnHomePlayPause: IconBtnViews
    private lateinit var btnHomeNext: IconBtnViews
    private lateinit var btnHomeLike: IconBtnViews
    private lateinit var btnHomeShuffle: IconBtnViews
    private lateinit var btnHomeOpen: LinearLayout
    private var lastHomeCoverUrl = ""
    private var homeCoverBitmap: Bitmap? = null
    private var stationHeroBitmap: Bitmap? = null
    private var homeCoverLoading = false
    private var homeCoverGeneration = 0
    private var homeCoverRetryAfterMs = 0L
    private val homeArtworkApi by lazy { YandexMusicApi(applicationContext) }
    private val homeCoverExecutor = ThreadPoolExecutor(1, 1, 0L, TimeUnit.MILLISECONDS, LinkedBlockingQueue<Runnable>()) { work ->
        Thread(work, "music-artwork").apply { isDaemon = true }
    }
    private var latestMusicSnap = YmPlayerSnapshot()

    // Live daemon state
    private var fwVer = BuildConfig.VERSION_NAME
    private var ringMode = "music"
    private var micMuted = false
    private var outputRoute = "auto"
    private var eqPreset = "balanced"
    private var eqBandsSynced = FloatArray(10)
    private var bassBoostSynced = 20
    private var assistantState = "idle"
    private var assistantEnabled = true
    private var volumePct = 50
    @Volatile private var daemonOnline = false
    @Volatile private var cachedAppsJson = ""
    private var lastQrIp: String? = null
    private var setupCompletedState: Boolean? = null
    private var wizardAutoOpenedThisRun = false
    private var stalePostOtaDismissedThisRun = false

    // Cached formatters & diff keys to eliminate redundant main-thread allocations/relayouts
    private val ruLocale = Locale("ru")
    private val timeFmt by lazy { SimpleDateFormat("HH:mm", Locale.getDefault()) }
    private val fullDateFmt by lazy { SimpleDateFormat("EEEE, d MMMM yyyy", ruLocale) }
    private val shortDateFmt by lazy { SimpleDateFormat("EEE, d MMM", ruLocale) }
    private val clockDate = Date()
    private var lastClockStr = ""
    private var lastShortDateStr = ""
    private var lastFullDateStr = ""
    @Volatile private var cachedLocalIp = "127.0.0.1"
    @Volatile private var lastIpDetectMs = 0L
    private var lastIpLineStr = ""
    private var lastStatusLineText = ""
    private var lastTelemetryText = ""
    private var lastOrbUiKey = ""
    private var lastPillsKey = ""
    private var lastRenderedMicMuted: Boolean? = null
    private var lastMusicChipStr = ""
    private var lastDockMusicStr = ""
    private var lastTrackLiked: Boolean? = null
    private var lastTrackShuffle: Boolean? = null
    private var lastPlayPauseIconKey = ""

    private val orbStateListener = LiveOrbState.StateListener {
        renderOrbAssistantUi()
    }

    private val pkgReceiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context?, intent: Intent?) {
            loadAndRenderApps()
        }
    }

    private val musicStateReceiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context?, intent: Intent?) {
            val raw = intent?.getStringExtra(YandexMusicPlayer.EXTRA_SNAPSHOT_JSON) ?: return
            try {
                val snap = YmPlayerSnapshot.fromJson(JSONObject(raw))
                renderMusicSnapshot(snap)
            } catch (_: Throwable) {}
        }
    }

    private val clockRunnable = object : Runnable {
        override fun run() {
            updateClock()
            handler.postDelayed(this, 10_000L)
        }
    }

    private val clockReceiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context?, intent: Intent?) {
            updateClock(force = true)
        }
    }

    private val pollRunnable = object : Runnable {
        override fun run() {
            pollDaemonStatus()
            val active = (assistantState != "idle") || (LiveOrbState.assistantState != "idle") ||
                latestMusicSnap.playing || (currentPage == 2)
            handler.postDelayed(this, if (active) 2000L else 5000L)
        }
    }

    private val widgetEqTickRunnable = object : Runnable {
        override fun run() {
            if (!hdmiRenderAllowed) return
            if (::eqWidgetController.isInitialized && eqWidgetController.rootCard.visibility == View.VISIBLE && currentPage == 0) {
                val live = LiveOrbState.musicPlaying || LiveOrbState.assistantState != "idle"
                eqWidgetController.updateLiveSpectrum(LiveOrbState.rawBands, live)
                val delay = if (live) 45L else 220L
                handler.postDelayed(this, delay)
            }
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        activeInstance = java.lang.ref.WeakReference(this)
        window.setBackgroundDrawable(null)
        LiquidGlassKit.ensureInitialized(this)

        val requiredPermissions = mutableListOf(Manifest.permission.RECORD_AUDIO)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            requiredPermissions.add(Manifest.permission.BLUETOOTH_CONNECT)
            requiredPermissions.add(Manifest.permission.BLUETOOTH_SCAN)
        }
        val missing = requiredPermissions.filter { checkSelfPermission(it) != PackageManager.PERMISSION_GRANTED }
        if (missing.isNotEmpty()) requestPermissions(missing.toTypedArray(), 101)
        StationAudioService.ensureStarted(this)
        AliceOrbFrames.preloadAsync(this)

        swipeDetector = GestureDetector(this, object : GestureDetector.SimpleOnGestureListener() {
            override fun onFling(
                e1: MotionEvent?,
                e2: MotionEvent,
                velocityX: Float,
                velocityY: Float
            ): Boolean {
                if (e1 == null) return false
                val dx = e2.x - e1.x
                val dy = e2.y - e1.y
                if (abs(dx) > dp(72) && abs(dx) > abs(dy) * 1.35f && abs(velocityX) > 250f) {
                    val next = HomePageOrder.adjacent(currentPage, if (dx < 0) 1 else -1)
                    if (next != null) {
                        setPage(next, animate = true)
                        return true
                    }
                }
                return false
            }
        })

        buildUi()
        loadAndRenderApps()
        updateNetworkHeader()
        updateClock()
        refreshMusicSnapshotFromService()
        renderOrbAssistantUi()
        startBootRevealFlow()

        val pf = IntentFilter().apply {
            addAction(Intent.ACTION_PACKAGE_ADDED)
            addAction(Intent.ACTION_PACKAGE_REMOVED)
            addAction(Intent.ACTION_PACKAGE_CHANGED)
            addDataScheme("package")
        }
        registerReceiverCompat(pkgReceiver, pf, exported = true)
        try {
            registerReceiverCompat(musicStateReceiver, IntentFilter(YandexMusicPlayer.ACTION_MUSIC_STATE), exported = false)
        } catch (_: Throwable) {}
        try {
            val tf = IntentFilter().apply {
                addAction(Intent.ACTION_TIME_TICK)
                addAction(Intent.ACTION_TIME_CHANGED)
                addAction(Intent.ACTION_TIMEZONE_CHANGED)
            }
            registerReceiverCompat(clockReceiver, tf, exported = true)
        } catch (_: Throwable) {}
    }

    override fun onNewIntent(intent: Intent?) {
        super.onNewIntent(intent)
        setIntent(intent)
        if (intent == null || intent.getBooleanExtra("go_home", false) || intent.hasCategory(Intent.CATEGORY_HOME)) {
            intent?.removeExtra("go_home")
            closeAllOverlays(immediate = true)
            if (::weatherOverlay.isInitialized && weatherOverlay.visibility == View.VISIBLE) {
                weatherOverlay.visibility = View.GONE
            }
            if (::page0View.isInitialized) {
                setPage(0, animate = true)
                settleFromExternalAppIfNeeded()
                btnHeroOrbClick.post {
                    if (currentPage == 0 && !appsDrawerOpen && !homeCustomOpen && !appContextOpen && !appInfoOpen) {
                        btnHeroOrbClick.requestFocus()
                    }
                }
            }
        }
    }

    override fun onResume() {
        super.onResume()
        scheduleScreensaver()
        AnimatedSpriteHelper.syncAll(windowActive = true)
        if (::screensaverOverlay.isInitialized) screensaverOverlay.onHostResume()
        StationAudioService.setLauncherForegroundState(true)
        StationAudioService.ensureStarted(this)
        LiveOrbState.addListener(orbStateListener)
        val savedWall = LiquidGlassKit.loadSavedThemeId(this)
        if (savedWall != LiquidGlassKit.currentThemeId) {
            applyWallpaperTheme(savedWall, persist = false)
        }
        if (intent?.getBooleanExtra("go_home", false) == true) {
            intent.removeExtra("go_home")
            closeAllOverlays(immediate = true)
            setPage(0, animate = false)
        }
        settleFromExternalAppIfNeeded()
        updateNetworkHeader()
        updateClock()
        refreshMusicSnapshotFromService()
        renderOrbAssistantUi()
        syncHomeWidgetsUi()
        if (::heroOrbView.isInitialized) {
            heroOrbView.setAnimationEnabled(
                heroOrbView.alpha > 0.01f && (!::screensaverOverlay.isInitialized || !screensaverOverlay.isOpen)
            )
        }
        handler.removeCallbacks(clockRunnable)
        handler.removeCallbacks(pollRunnable)
        handler.removeCallbacks(widgetEqTickRunnable)
        handler.post(clockRunnable)
        handler.post(pollRunnable)
        handler.post(widgetEqTickRunnable)
        hdmiRenderMonitor.start()
    }

    override fun onPause() {
        hdmiRenderMonitor.stop()
        handler.removeCallbacks(saverIdleRunnable)
        AnimatedSpriteHelper.syncAll(windowActive = false)
        if (::heroOrbView.isInitialized) heroOrbView.setAnimationEnabled(false)
        if (::screensaverOverlay.isInitialized) screensaverOverlay.onHostPause()
        handler.removeCallbacks(okLongPressRunnable)
        LiveOrbState.removeListener(orbStateListener)
        StationAudioService.setLauncherForegroundState(false)
        handler.removeCallbacks(clockRunnable)
        handler.removeCallbacks(pollRunnable)
        handler.removeCallbacks(widgetEqTickRunnable)
        super.onPause()
    }

    override fun onDestroy() {
        hdmiRenderMonitor.stop()
        if (::screensaverOverlay.isInitialized) screensaverOverlay.release()
        if (activeInstance?.get() === this) activeInstance = null
        handler.removeCallbacksAndMessages(null)
        LiveOrbState.removeListener(orbStateListener)
        pageAnimator?.cancel()
        homeCoverGeneration++
        homeCoverExecutor.shutdownNow()
        homeCoverBitmap = null
        stationHeroBitmap?.recycle()
        stationHeroBitmap = null
        try { otaDialog?.dismiss() } catch (_: Throwable) {}
        otaDialog = null
        miscRepairHelper.dismissIfShowing()
        try { unregisterReceiver(pkgReceiver) } catch (_: Throwable) {}
        try { unregisterReceiver(musicStateReceiver) } catch (_: Throwable) {}
        try { unregisterReceiver(clockReceiver) } catch (_: Throwable) {}
        super.onDestroy()
    }

    override fun onBackPressed() {
        if (handleOverlayBackPressed()) return
        if (currentPage != 0) {
            setPage(0, animate = true)
        }
    }

    override fun dispatchTouchEvent(ev: MotionEvent?): Boolean {
        if (ev?.action == MotionEvent.ACTION_DOWN) scheduleScreensaver()
        if (ev != null && swipeDetector.onTouchEvent(ev)) {
            return true
        }
        return super.dispatchTouchEvent(ev)
    }

    override fun dispatchKeyEvent(event: KeyEvent): Boolean {
        if (event.action == KeyEvent.ACTION_DOWN) scheduleScreensaver()
        if (::screensaverOverlay.isInitialized && screensaverOverlay.isOpen && screensaverOverlay.handleKeyEvent(event)) return true
        if (event.keyCode == KeyEvent.KEYCODE_HOME) {
            if (event.action == KeyEvent.ACTION_DOWN) {
                handler.removeCallbacks(okLongPressRunnable)
                reorderingPkg = null
                closeAllOverlays(immediate = false)
                if (::weatherOverlay.isInitialized && weatherOverlay.visibility == View.VISIBLE) {
                    weatherOverlay.visibility = View.GONE
                }
                setPage(0, animate = true)
                btnHeroOrbClick.post {
                    if (currentPage == 0 && !appsDrawerOpen && !homeCustomOpen && !appContextOpen && !appInfoOpen) {
                        btnHeroOrbClick.requestFocus()
                    }
                }
            }
            return true
        }

        // Long-press OK handler (works identically on Station BLE remote, CEC remote & ADB keyevent)
        if (event.keyCode == KeyEvent.KEYCODE_DPAD_CENTER || event.keyCode == KeyEvent.KEYCODE_ENTER) {
            if (event.action == KeyEvent.ACTION_DOWN) {
                if (reorderingPkg != null) {
                    finishReorderMode()
                    okLongPressFired = true
                    return true
                }
                if (event.repeatCount == 0) {
                    handler.removeCallbacks(okLongPressRunnable)
                    okLongPressFired = false
                    if (shouldArmOkLongPress(currentFocus)) {
                        okLongPressAnchor = currentFocus
                        handler.postDelayed(okLongPressRunnable, 460L)
                    } else {
                        okLongPressAnchor = null
                    }
                } else {
                    if (okLongPressFired) return true
                    if ((event.flags and KeyEvent.FLAG_LONG_PRESS) != 0 && shouldArmOkLongPress(currentFocus)) {
                        handler.removeCallbacks(okLongPressRunnable)
                        okLongPressFired = true
                        handleOkLongPress(currentFocus)
                        return true
                    }
                }
            } else if (event.action == KeyEvent.ACTION_UP) {
                handler.removeCallbacks(okLongPressRunnable)
                if (okLongPressFired) {
                    okLongPressFired = false
                    return true
                }
            }
        } else if (event.action == KeyEvent.ACTION_DOWN) {
            handler.removeCallbacks(okLongPressRunnable)
        }

        if (event.action == KeyEvent.ACTION_DOWN) {
            // 1. Topmost modals & App Reordering interception
            if (appInfoOpen || (::appInfoOverlay.isInitialized && appInfoOverlay.visibility == View.VISIBLE)) {
                if (event.keyCode == KeyEvent.KEYCODE_BACK) {
                    closeAppInfoModal()
                    return true
                }
                return super.dispatchKeyEvent(event)
            }
            if (appContextOpen) {
                if (event.keyCode == KeyEvent.KEYCODE_BACK) {
                    closeAnchoredAppMenu()
                    return true
                }
                return super.dispatchKeyEvent(event)
            }
            if (homeCustomOpen) {
                if (event.keyCode == KeyEvent.KEYCODE_BACK) {
                    closeHomeCustomizationMenu()
                    return true
                }
                return super.dispatchKeyEvent(event)
            }
            if (reorderingPkg != null) {
                when (event.keyCode) {
                    KeyEvent.KEYCODE_DPAD_LEFT -> { moveReorderingApp(-1); return true }
                    KeyEvent.KEYCODE_DPAD_RIGHT -> { moveReorderingApp(+1); return true }
                    KeyEvent.KEYCODE_DPAD_UP -> { moveReorderingApp(-visibleGridColumns()); return true }
                    KeyEvent.KEYCODE_DPAD_DOWN -> { moveReorderingApp(+visibleGridColumns()); return true }
                    KeyEvent.KEYCODE_BACK -> { finishReorderMode(); return true }
                }
            }
            if (appsDrawerOpen) {
                when (event.keyCode) {
                    KeyEvent.KEYCODE_BACK -> {
                        closeAppsDrawer()
                        return true
                    }
                    KeyEvent.KEYCODE_DPAD_UP -> {
                        val cur = currentFocus
                        val idx = activeAppEntries.indexOfFirst { drawerTileViews[it.pkg] === cur }
                        if (idx in 0 until 5 && (!::drawerScrollView.isInitialized || drawerScrollView.scrollY <= dp(8))) {
                            closeAppsDrawer()
                            return true
                        }
                    }
                }
                return super.dispatchKeyEvent(event)
            }

            // 2. Main 3-screen ergonomic navigation
            when (event.keyCode) {
                KeyEvent.KEYCODE_BACK -> {
                    if (currentPage != 0) {
                        setPage(0, animate = true)
                        return true
                    }
                }
                KeyEvent.KEYCODE_CHANNEL_UP, KeyEvent.KEYCODE_PAGE_DOWN -> {
                    HomePageOrder.adjacent(currentPage, 1)?.let { setPage(it, animate = true); return true }
                }
                KeyEvent.KEYCODE_CHANNEL_DOWN, KeyEvent.KEYCODE_PAGE_UP -> {
                    HomePageOrder.adjacent(currentPage, -1)?.let { setPage(it, animate = true); return true }
                }
                else -> {
                    val cur = currentFocus
                    if (currentPage == 0 && ::eqWidgetController.isInitialized && eqWidgetController.handleKeyEvent(event, cur)) {
                        return true
                    }
                    when (event.keyCode) {
                        KeyEvent.KEYCODE_DPAD_DOWN -> {
                            if (currentPage == 0) {
                                val inWidget = cur != null && (
                                    (::eqWidgetController.isInitialized && eqWidgetController.isOwningFocus(cur)) ||
                                    (::wBtCard.isInitialized && cur === wBtCard) ||
                                    (::wWeatherCard.isInitialized && cur === wWeatherCard) ||
                                    (::wRemoteCard.isInitialized && cur === wRemoteCard)
                                )
                                if (inWidget) {
                                    val downWidget = FocusFinder.getInstance().findNextFocus(page0View, cur, View.FOCUS_DOWN)
                                    if (downWidget != null && downWidget !== btnHeroOrbClick) {
                                        downWidget.requestFocus()
                                    } else {
                                        btnHeroOrbClick.requestFocus()
                                    }
                                    return true
                                }
                                openAppsDrawer()
                                return true
                            } else if (currentPage == 1 || currentPage == 2) {
                                val scrollRoot = if (currentPage == 1) page1Scroll else page2Scroll
                                if (cur != null && cur !== bottomDockBar && cur !== btnDockHome) {
                                    val downNext = FocusFinder.getInstance().findNextFocus(scrollRoot, cur, View.FOCUS_DOWN)
                                    if (downNext == null && bottomDockBar.visibility == View.VISIBLE) {
                                        bottomDockBar.requestFocus()
                                        return true
                                    }
                                }
                            }
                        }
                        KeyEvent.KEYCODE_DPAD_UP -> {
                            if (currentPage == 0) {
                                if (cur === btnHeroOrbClick || cur == null) {
                                    openScreensaver()
                                    return true
                                }
                            } else if (currentPage == 1 || currentPage == 2) {
                                val scrollRoot = if (currentPage == 1) page1Scroll else page2Scroll
                                if (cur === bottomDockBar || cur === btnDockHome) {
                                    val target = findLastFocusableIn(scrollRoot)
                                    if (target != null) {
                                        target.requestFocus()
                                    } else {
                                        focusPageControlDirect(currentPage)
                                    }
                                    return true
                                }
                                val atTopHero = (currentPage == 1 && (
                                    cur === btnHomeOpen ||
                                    (::btnHomePrev.isInitialized && cur === btnHomePrev.root) ||
                                    (::btnHomePlayPause.isInitialized && cur === btnHomePlayPause.root) ||
                                    (::btnHomeNext.isInitialized && cur === btnHomeNext.root) ||
                                    (::btnHomeLike.isInitialized && cur === btnHomeLike.root) ||
                                    (::btnHomeShuffle.isInitialized && cur === btnHomeShuffle.root)
                                ))
                                val upNext = if (cur == null || atTopHero || cur === tvStatusLine || cur === tvTopWeather) {
                                    null
                                } else {
                                    FocusFinder.getInstance().findNextFocus(scrollRoot, cur, View.FOCUS_UP)
                                }
                                if (upNext == null) return true
                            }
                        }
                        KeyEvent.KEYCODE_DPAD_RIGHT -> {
                            if (currentPage == 0) {
                                if (::wBtCard.isInitialized && cur === wBtCard) {
                                    btnHeroOrbClick.requestFocus()
                                    return true
                                }
                                if (::eqWidgetController.isInitialized && eqWidgetController.isOwningFocus(cur)) {
                                    btnHeroOrbClick.requestFocus()
                                    return true
                                }
                                if ((cur === btnHeroOrbClick || cur == null) &&
                                    ::wRightCol.isInitialized && wRightCol.visibility == View.VISIBLE
                                ) {
                                    if (::wWeatherCard.isInitialized && wWeatherCard.visibility == View.VISIBLE) {
                                        wWeatherCard.requestFocus()
                                        return true
                                    }
                                    if (::wRemoteCard.isInitialized && wRemoteCard.visibility == View.VISIBLE) {
                                        wRemoteCard.requestFocus()
                                        return true
                                    }
                                }
                                switchToPage(2)
                                return true
                            } else if (currentPage == 1 || currentPage == 2) {
                                if (cur === bottomDockBar) {
                                    if (::btnDockHome.isInitialized) btnDockHome.requestFocus()
                                    return true
                                }
                                if (cur === btnDockHome && currentPage == 1) {
                                    switchToPage(0)
                                    return true
                                }
                            }
                            if (currentPage == 1) {
                                val next = if (cur == null || cur === tvStatusLine || cur === tvTopWeather ||
                                    (::btnHomeOpen.isInitialized && cur === btnHomeOpen)
                                ) {
                                    null
                                } else {
                                    FocusFinder.getInstance().findNextFocus(page1Scroll, cur, View.FOCUS_RIGHT)
                                }
                                if (next == null) {
                                    switchToPage(0)
                                    return true
                                }
                            }
                        }
                        KeyEvent.KEYCODE_DPAD_LEFT -> {
                            if (currentPage == 0) {
                                if ((::wWeatherCard.isInitialized && cur === wWeatherCard) ||
                                    (::wRemoteCard.isInitialized && cur === wRemoteCard)
                                ) {
                                    btnHeroOrbClick.requestFocus()
                                    return true
                                }
                                if (::eqWidgetController.isInitialized && eqWidgetController.isOwningFocus(cur)) {
                                    switchToPage(1)
                                    return true
                                }
                                if ((cur === btnHeroOrbClick || cur == null) &&
                                    ::wLeftCol.isInitialized && wLeftCol.visibility == View.VISIBLE
                                ) {
                                    if (::eqWidgetController.isInitialized && eqWidgetController.rootCard.visibility == View.VISIBLE) {
                                        eqWidgetController.focusDefault()
                                        return true
                                    }
                                    if (::wBtCard.isInitialized && wBtCard.visibility == View.VISIBLE) {
                                        wBtCard.requestFocus()
                                        return true
                                    }
                                }
                                switchToPage(1)
                                return true
                            } else if (currentPage == 1 || currentPage == 2) {
                                if (cur === btnDockHome) {
                                    bottomDockBar.requestFocus()
                                    return true
                                }
                                if (cur === bottomDockBar && currentPage == 2) {
                                    switchToPage(0)
                                    return true
                                }
                            }
                            if (currentPage == 2) {
                                val next = if (cur == null || cur === tvStatusLine || cur === tvTopWeather) {
                                    null
                                } else {
                                    FocusFinder.getInstance().findNextFocus(page2Scroll, cur, View.FOCUS_LEFT)
                                }
                                if (next == null) {
                                    switchToPage(0)
                                    return true
                                }
                            } else if (currentPage == 1) {
                                val next = if (cur == null || cur === tvStatusLine || cur === tvTopWeather ||
                                    (::btnHomeWave.isInitialized && cur === btnHomeWave)
                                ) {
                                    null
                                } else {
                                    FocusFinder.getInstance().findNextFocus(page1Scroll, cur, View.FOCUS_LEFT)
                                }
                                if (next == null) {
                                    return true
                                }
                            }
                        }
                    }
                }
            }
        }
        return super.dispatchKeyEvent(event)
    }

    override fun onKeyDown(keyCode: Int, event: KeyEvent?): Boolean {
        if (keyCode == KeyEvent.KEYCODE_MENU || keyCode == KeyEvent.KEYCODE_INFO) {
            loadAndRenderApps()
            Toast.makeText(this, "Список приложений обновлён", Toast.LENGTH_SHORT).show()
            return true
        }
        return super.onKeyDown(keyCode, event)
    }

    private fun dp(v: Int): Int =
        TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v.toFloat(), resources.displayMetrics).toInt()

    private fun lerp(a: Float, b: Float, t: Float): Float = a + (b - a) * t

    private fun buildUi() {
        rootFrame = FrameLayout(this)

        // 0. Atmospheric Dynamic Wallpaper Backdrop + Obsidian Gradient Scrim
        val bgLayerHost = FrameLayout(this).apply {
            setLayerType(View.LAYER_TYPE_HARDWARE, null)
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT
            )
        }
        ivBg = ImageView(this).apply {
            val wall = LiquidGlassKit.sharpWallpaper
            if (wall != null && !wall.isRecycled) {
                setImageBitmap(wall)
            } else {
                setImageResource(R.drawable.wall_alpine_twilight)
            }
            scaleType = ImageView.ScaleType.CENTER_CROP
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT
            )
        }
        val scrimView = View(this).apply {
            background = GradientDrawable(
                GradientDrawable.Orientation.TOP_BOTTOM,
                intArrayOf(
                    Color.parseColor("#54050811"),
                    Color.parseColor("#18050811"),
                    Color.parseColor("#78050811")
                )
            )
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT
            )
        }
        bgLayerHost.addView(ivBg)
        bgLayerHost.addView(scrimView)
        // Music screen: full-screen wash of the current cover, faded in while that page is shown.
        musicAmbientLayer = FrameLayout(this).apply {
            alpha = 0f
            visibility = View.INVISIBLE
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT
            )
        }
        ivMusicBackdrop = ImageView(this).apply {
            scaleType = ImageView.ScaleType.CENTER_CROP
            alpha = 0f
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT
            )
        }
        musicAmbientLayer.addView(ivMusicBackdrop)
        musicAmbientLayer.addView(View(this).apply {
            background = GradientDrawable(
                GradientDrawable.Orientation.TOP_BOTTOM,
                intArrayOf(0xA6060A14.toInt(), 0x80060A14.toInt(), 0xEB060A14.toInt())
            )
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT
            )
        })
        bgLayerHost.addView(musicAmbientLayer)
        rootFrame.addView(bgLayerHost)

        // Main vertical container: Top Bar + 3-Screen Morphing Stage
        shellCol = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT
            )
        }

        // ===== 1. MINIMAL TOP HEADER & SCREEN TABS =====
        topBar = FrameLayout(this).apply {
            setPadding(dp(26), dp(6), dp(26), dp(2))
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                dp(46)
            )
        }

        // Left: Minimal Clock + Date + Edition
        val topLeft = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
                Gravity.START or Gravity.CENTER_VERTICAL
            )
        }
        tvTopClock = TextView(this).apply {
            text = "--:--"
            setTextColor(Color.parseColor("#F8FAFC"))
            textSize = 19f
            maxLines = 1
            includeFontPadding = false
            typeface = Typeface.create("sans-serif-light", Typeface.BOLD)
            letterSpacing = 0.03f
        }
        tvTopDate = TextView(this).apply {
            text = ""
            setTextColor(Color.parseColor("#8A99AD"))
            textSize = 11.5f
            maxLines = 1
            layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                marginStart = dp(10)
            }
        }
        tvTopWeather = TextView(this).apply {
            text = ""
            setTextColor(Color.parseColor("#CBD5E1"))
            textSize = 11.5f
            maxLines = 1
            SpatialUiKit.disableSystemHighlight(this)
            setPadding(dp(10), dp(3), dp(10), dp(3))
            LiquidGlassKit.applyGlass(
                this,
                radiusDp = 999f,
                baseTint = Color.parseColor("#2A0A101C"),
                focusTint = Color.parseColor("#2A0A101C"),
                normalStroke = Color.parseColor("#14FFFFFF"),
                focusStroke = Color.parseColor("#14FFFFFF"),
                refractStrength = 0.7f
            )
            visibility = View.GONE
            setOnClickListener {
                if (LiveOrbState.weatherValid) {
                    weatherOverlay.showWeather(
                        LiveOrbState.weatherTemp,
                        LiveOrbState.weatherCondition,
                        LiveOrbState.weatherConditionText,
                        LiveOrbState.weatherCity
                    )
                }
            }
            isFocusable = false
            isFocusableInTouchMode = false
            isClickable = true
            layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                marginStart = dp(10)
            }
        }
        topLeft.addView(tvTopClock)
        topLeft.addView(tvTopDate)
        topLeft.addView(tvTopWeather)

        // Right: Compact Status Pill (Optical Spatial Glass)
        tvStatusLine = TextView(this).apply {
            SpriteIcons.setBadge(this, R.drawable.ic_sp_dot_idle, "Подключение...", 10, 5)
            setTextColor(Color.parseColor("#CBD5E1"))
            textSize = 11f
            maxLines = 1
            ellipsize = TextUtils.TruncateAt.END
            setPadding(0, dp(5), 0, dp(5))
            isFocusable = false
            isClickable = false
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
                Gravity.END or Gravity.CENTER_VERTICAL
            )
        }

        // Centre: which of the three screens is shown (order matches left/right navigation)
        val pageTabs = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
                Gravity.CENTER
            )
        }
        val pageNames = mapOf(1 to "Музыка", 0 to "Алиса", 2 to "Станция")
        for (pos in 0 until 3) {
            val page = (0..2).first { HomePageOrder.position(it) == pos }
            val tab = TextView(this).apply {
                text = pageNames[page]
                textSize = 11.5f
                setPadding(dp(12), dp(4), dp(12), dp(4))
                isFocusable = false
                isClickable = true
                setOnClickListener { if (currentPage != page) setPage(page, animate = true) }
            }
            pageTabViews[page] = tab
            pageTabs.addView(tab)
        }
        updatePageTabs(currentPage)

        topBar.addView(topLeft)
        topBar.addView(pageTabs)
        topBar.addView(tvStatusLine)
        shellCol.addView(topBar)

        // ===== 2. MULTI-SCREEN PAGES STAGE =====
        pagesStage = FrameLayout(this).apply {
            clipChildren = false
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                0,
                1f
            )
        }

        page0View = buildScreen0Hero()
        page1Scroll = buildScreen1MediaApps()
        page2Scroll = buildScreen2StationSettings()
        page1Scroll.setOnScrollChangeListener { _, _, _, _, _ -> LiquidGlassKit.refreshGlassTree(page1Scroll) }
        page2Scroll.setOnScrollChangeListener { _, _, _, _, _ -> LiquidGlassKit.refreshGlassTree(page2Scroll) }

        pagesStage.addView(page0View)
        pagesStage.addView(page1Scroll)
        pagesStage.addView(page2Scroll)
        shellCol.addView(pagesStage)
        rootFrame.addView(shellCol)

        // ===== 3. MORPHING BOTTOM DOCK BAR (Screens 1 & 2) =====
        bottomDockBar = buildBottomDockBar()
        rootFrame.addView(bottomDockBar)

        // ===== 4. PERSISTENT MORPHING ALICE SPHERE OVERLAY =====
        heroOrbView = AliceOrbView(this).apply {
            isClickable = false
            isFocusable = false
            elevation = dp(18).toFloat()
            outlineProvider = null
            layoutParams = FrameLayout.LayoutParams(dp(320), dp(320))
        }
        rootFrame.addView(heroOrbView)

        rootFrame.addOnLayoutChangeListener { _, _, _, _, _, _, _, _, _ ->
            applyPageVisuals(currentPagePos)
        }

        // ===== 5. BLURRED TRANSITION CURTAIN + FLAGSHIP OVERLAYS =====
        blurCurtainHost = FrameLayout(this).apply {
            visibility = View.GONE
            alpha = 0f
            elevation = dp(24).toFloat()
            isClickable = false
            isFocusable = false
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT
            )
        }
        ivBlurCurtain = ImageView(this).apply {
            LiquidGlassKit.blurredWallpaper?.let { setImageBitmap(it) }
            scaleType = ImageView.ScaleType.CENTER_CROP
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT
            )
        }
        val blurScrim = View(this).apply {
            setBackgroundColor(Color.parseColor("#66040812"))
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT
            )
        }
        blurCurtainHost.addView(ivBlurCurtain)
        blurCurtainHost.addView(blurScrim)
        rootFrame.addView(blurCurtainHost)

        appsDrawerOverlay = buildAppsDrawerOverlay().apply {
            visibility = View.GONE
            alpha = 0f
            elevation = dp(26).toFloat()
        }
        rootFrame.addView(appsDrawerOverlay)

        homeCustomOverlay = FrameLayout(this).apply {
            visibility = View.GONE
            alpha = 0f
            elevation = dp(28).toFloat()
            isClickable = true
            isFocusable = false
            setOnClickListener { closeHomeCustomizationMenu() }
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT
            )
        }
        rootFrame.addView(homeCustomOverlay)

        appContextOverlay = FrameLayout(this).apply {
            visibility = View.GONE
            alpha = 0f
            elevation = dp(30).toFloat()
            isClickable = true
            isFocusable = false
            setOnClickListener { closeAnchoredAppMenu() }
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT
            )
        }
        rootFrame.addView(appContextOverlay)

        appInfoOverlay = FrameLayout(this).apply {
            visibility = View.GONE
            alpha = 0f
            elevation = dp(31).toFloat()
            isClickable = true
            isFocusable = false
            setOnClickListener { closeAppInfoModal() }
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT
            )
        }
        rootFrame.addView(appInfoOverlay)

        weatherOverlay = WeatherOverlayView(this).apply {
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT
            )
            elevation = dp(34).toFloat()
        }
        rootFrame.addView(weatherOverlay)

        screensaverOverlay = SpatialScreensaverOverlay(this) {
            screensaverOverlay.close()
            heroOrbView.setAnimationEnabled(hdmiRenderAllowed && heroOrbView.alpha > 0.01f)
        }
        rootFrame.addView(screensaverOverlay.rootOverlay)

        setContentView(rootFrame)

        syncLayerFocusability()
        setPage(0, animate = false)
        btnHeroOrbClick.post {
            if (currentPage == 0 && !appsDrawerOpen && !homeCustomOpen && !appContextOpen && !appInfoOpen) {
                btnHeroOrbClick.requestFocus()
            }
        }
    }

    // -----------------------------------------------------------------------------------------
    // SCREEN 0: Ultra-Clean Hero Sphere + Assistant Response Text + Subtle Navigation Strip
    // -----------------------------------------------------------------------------------------
    private fun buildScreen0Hero(): FrameLayout {
        val page = FrameLayout(this).apply {
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT
            )
        }

        // Borderless feathered radial focus glow behind AliceOrbView (zero circular edge line)
        val orbFocusSel = StateListDrawable().apply {
            addState(intArrayOf(android.R.attr.state_focused), GradientDrawable().apply {
                shape = GradientDrawable.OVAL
                gradientType = GradientDrawable.RADIAL_GRADIENT
                gradientRadius = dp(156).toFloat()
                colors = intArrayOf(
                    Color.parseColor("#18FFFFFF"),
                    Color.parseColor("#06FFFFFF"),
                    Color.TRANSPARENT
                )
            })
            addState(intArrayOf(android.R.attr.state_pressed), GradientDrawable().apply {
                shape = GradientDrawable.OVAL
                gradientType = GradientDrawable.RADIAL_GRADIENT
                gradientRadius = dp(156).toFloat()
                colors = intArrayOf(
                    Color.parseColor("#24FFFFFF"),
                    Color.parseColor("#0AFFFFFF"),
                    Color.TRANSPARENT
                )
            })
            addState(intArrayOf(), GradientDrawable().apply {
                shape = GradientDrawable.OVAL
                setColor(Color.TRANSPARENT)
            })
        }
        btnHeroOrbClick = FrameLayout(this).apply {
            background = orbFocusSel
            isFocusable = true
            isClickable = true
            setOnFocusChangeListener { _, hasFocus ->
                if (::heroOrbView.isInitialized && currentPage == 0) {
                    heroOrbView.animate()
                        .scaleX(if (hasFocus) 1.035f else 1f)
                        .scaleY(if (hasFocus) 1.035f else 1f)
                        .setDuration(140L)
                        .start()
                }
            }
            setOnClickListener { triggerAlice() }
            setOnLongClickListener {
                if (!okLongPressFired && !homeCustomOpen) showHomeCustomizationMenu()
                true
            }
            layoutParams = FrameLayout.LayoutParams(
                dp(320),
                dp(320),
                Gravity.CENTER_HORIZONTAL or Gravity.TOP
            )
        }
        page.addView(btnHeroOrbClick)

        // Spatial Glass Assistant Pill / Response Card cleanly below the 320dp Orb
        heroReplyCard = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            LiquidGlassKit.applyGlass(
                this,
                radiusDp = 20f,
                baseTint = Color.parseColor("#44080D18"),
                focusTint = Color.parseColor("#66111B2E"),
                normalStroke = Color.parseColor("#18FFFFFF"),
                focusStroke = Color.parseColor("#8C7DB8D6"),
                refractStrength = 0.95f
            )
            setPadding(dp(20), dp(9), dp(20), dp(10))
            isFocusable = false
            isClickable = false
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
                Gravity.CENTER_HORIZONTAL or Gravity.TOP
            ).apply {
                topMargin = dp(328)
            }
        }

        heroReplyHeader = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            visibility = View.GONE
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT
            ).apply {
                bottomMargin = dp(5)
            }
        }

        heroStateDotBg = GradientDrawable().apply {
            shape = GradientDrawable.OVAL
            setColor(Color.parseColor("#38BDF8"))
        }
        val heroDot = View(this).apply {
            background = heroStateDotBg
            layoutParams = LinearLayout.LayoutParams(dp(7), dp(7)).apply {
                marginEnd = dp(8)
            }
        }
        tvHeroState = TextView(this).apply {
            text = "${LiveOrbState.effectiveName().uppercase()} · ${LiveOrbState.readyWord(caps = true)}"
            setTextColor(Color.parseColor("#CBD5E1"))
            textSize = 11f
            letterSpacing = 0.08f
            typeface = Typeface.DEFAULT_BOLD
            maxLines = 1
        }
        tvHeroUser = TextView(this).apply {
            text = ""
            setTextColor(Color.parseColor("#94A3B8"))
            textSize = 12f
            maxLines = 1
            ellipsize = TextUtils.TruncateAt.END
            gravity = Gravity.END
            visibility = View.GONE
            layoutParams = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).apply {
                marginStart = dp(12)
            }
        }
        heroReplyHeader.addView(heroDot)
        heroReplyHeader.addView(tvHeroState)
        heroReplyHeader.addView(tvHeroUser)

        tvHeroReply = TextView(this).apply {
            text = "Скажите «${LiveOrbState.effectiveName()}» или нажмите OK"
            setTextColor(Color.parseColor("#CBD5E1"))
            textSize = 13.5f
            typeface = Typeface.create("sans-serif-medium", Typeface.NORMAL)
            maxLines = 3
            minLines = 1
            gravity = Gravity.CENTER_HORIZONTAL
            ellipsize = TextUtils.TruncateAt.END
            setLineSpacing(dp(2).toFloat(), 1.08f)
        }
        heroReplyCard.addView(heroReplyHeader)
        heroReplyCard.addView(tvHeroReply)
        page.addView(heroReplyCard)

        // Modular Liquid Glass Home Widgets Flanking the Alice Sphere (ALL OFF by default)
        wLeftCol = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            layoutParams = FrameLayout.LayoutParams(
                dp(284),
                ViewGroup.LayoutParams.WRAP_CONTENT,
                Gravity.START or Gravity.TOP
            ).apply {
                marginStart = dp(20)
                topMargin = dp(22)
            }
        }

        // Widget 1: Interactive Home Equalizer Console (Preset + Bass + 5 Frequency Bands)
        eqWidgetController = HomeEqWidgetController(
            context = this,
            onCyclePreset = { cycleEqPreset() },
            onBandsCommitted = { presetName, bands10, bass ->
                eqPreset = presetName
                eqBandsSynced = bands10.copyOf()
                bassBoostSynced = bass
                syncPills()
                val body = JSONObject()
                    .put("preset", presetName)
                    .put("bassBoost", bass)
                    .put("bands", JSONArray().apply { bands10.forEach { put(it.toDouble()) } })
                    .toString()
                postAsync("http://127.0.0.1:8080/api/audio/eq", body)
            },
            onNavigateOutUpOrDown = { dir ->
                if (dir > 0) {
                    if (::wBtCard.isInitialized && wBtCard.visibility == View.VISIBLE) {
                        wBtCard.requestFocus()
                    } else {
                        btnHeroOrbClick.requestFocus()
                    }
                    true
                } else {
                    btnHeroOrbClick.requestFocus()
                    true
                }
            }
        )
        val eqCard = eqWidgetController.buildView().apply {
            layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                bottomMargin = dp(10)
            }
        }
        wLeftCol.addView(eqCard)

        // Widget 2: Bluetooth Speaker Quick Card
        wBtCard = makeGlassWidgetCard("#A855F7") { toggleBtFromWidget() }
        val btHeader = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
        }
        vWidgetBtDotBg = GradientDrawable().apply {
            shape = GradientDrawable.OVAL
            setColor(Color.parseColor("#64748B"))
        }
        val btDot = View(this).apply {
            background = vWidgetBtDotBg
            layoutParams = LinearLayout.LayoutParams(dp(8), dp(8)).apply { marginEnd = dp(8) }
        }
        val tvBtHead = TextView(this).apply {
            text = "BLUETOOTH КОЛОНКА"
            setTextColor(Color.parseColor("#C084FC"))
            textSize = 10f
            letterSpacing = 0.08f
            typeface = Typeface.DEFAULT_BOLD
            maxLines = 1
        }
        btHeader.addView(btDot)
        btHeader.addView(tvBtHead)
        tvWidgetBtState = TextView(this).apply {
            text = "Выключен · Нажмите для пары"
            setTextColor(Color.parseColor("#E2E8F0"))
            textSize = 11.5f
            maxLines = 1
            ellipsize = TextUtils.TruncateAt.END
            setPadding(0, dp(4), 0, 0)
        }
        wBtCard.addView(btHeader)
        wBtCard.addView(tvWidgetBtState)
        wLeftCol.addView(wBtCard)
        page.addView(wLeftCol)

        wRightCol = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            layoutParams = FrameLayout.LayoutParams(
                dp(248),
                ViewGroup.LayoutParams.WRAP_CONTENT,
                Gravity.END or Gravity.TOP
            ).apply {
                marginEnd = dp(20)
                topMargin = dp(22)
            }
        }

        // Widget 3: Weather Glass Card
        wWeatherCard = makeGlassWidgetCard("#94A3B8") {
            if (LiveOrbState.weatherValid) {
                weatherOverlay.showWeather(
                    LiveOrbState.weatherTemp,
                    LiveOrbState.weatherCondition,
                    LiveOrbState.weatherConditionText,
                    LiveOrbState.weatherCity
                )
            } else {
                Toast.makeText(this, "Спросите «${LiveOrbState.effectiveName()}»: «Какая погода?»", Toast.LENGTH_SHORT).show()
            }
        }.apply {
            layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                bottomMargin = dp(10)
            }
        }
        tvWidgetWeatherCity = TextView(this).apply {
            text = "ПОГОДА СТАНЦИИ"
            setTextColor(Color.parseColor("#CBD5E1"))
            textSize = 10f
            letterSpacing = 0.08f
            typeface = Typeface.DEFAULT_BOLD
            maxLines = 1
        }
        tvWidgetWeatherTemp = TextView(this).apply {
            text = "--°"
            setTextColor(Color.WHITE)
            textSize = 26f
            typeface = Typeface.create("sans-serif-light", Typeface.BOLD)
            setPadding(0, dp(2), 0, 0)
        }
        tvWidgetWeatherDesc = TextView(this).apply {
            text = "Синхронизация..."
            setTextColor(Color.parseColor("#94A3B8"))
            textSize = 11f
            maxLines = 1
            ellipsize = TextUtils.TruncateAt.END
        }
        wWeatherCard.addView(tvWidgetWeatherCity)
        wWeatherCard.addView(tvWidgetWeatherTemp)
        wWeatherCard.addView(tvWidgetWeatherDesc)
        wRightCol.addView(wWeatherCard)

        // Widget 4: BLE Remote Finder Card
        wRemoteCard = makeGlassWidgetCard("#10D281") {
            postAsync("http://127.0.0.1:8080/api/remote/find", "{}")
            Toast.makeText(this, "Отправлен BLE-сигнал поиска пульта", Toast.LENGTH_SHORT).show()
        }
        val tvRemHead = TextView(this).apply {
            text = "ПУЛЬТ YNDX · ПОИСК"
            setTextColor(Color.parseColor("#34D399"))
            textSize = 10f
            letterSpacing = 0.08f
            typeface = Typeface.DEFAULT_BOLD
            maxLines = 1
        }
        tvWidgetRemoteState = TextView(this).apply {
            text = "Нажмите — пульт запищит"
            setTextColor(Color.parseColor("#E2E8F0"))
            textSize = 11.5f
            maxLines = 1
            setPadding(0, dp(4), 0, 0)
        }
        wRemoteCard.addView(tvRemHead)
        wRemoteCard.addView(tvWidgetRemoteState)
        wRightCol.addView(wRemoteCard)
        page.addView(wRightCol)

        applyWidgetsVisibility()

        // Uncluttered Subtle Bottom Navigation Cue (non-focusable, quiet Spatial OLED aesthetic)
        tvHeroMicroHint = TextView(this).apply {
            text = SpriteIcons.makeInlineText(
                this@MainActivity,
                listOf(
                    R.drawable.ic_sp_arrow_left to " ",
                    R.drawable.ic_sp_arrow_right to "  экраны    ·    ",
                    R.drawable.ic_sp_arrow_down to "  приложения и маркет    ·    удерж. ОК  настройка"
                ),
                12
            )
            setTextColor(Color.parseColor("#94A3B8"))
            textSize = 10.5f
            letterSpacing = 0.04f
            alpha = 0.46f
            gravity = Gravity.CENTER
            isFocusable = false
            isClickable = true
            setOnClickListener { openAppsDrawer() }
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
                Gravity.BOTTOM or Gravity.CENTER_HORIZONTAL
            ).apply {
                bottomMargin = dp(14)
            }
        }
        page.addView(tvHeroMicroHint)

        return page
    }

    // -----------------------------------------------------------------------------------------
    // SCREEN 1: BORK Vinyl × Yandex Music + All TV Apps Grid (above Morphing Bottom Dock)
    // -----------------------------------------------------------------------------------------
    private fun buildScreen1MediaApps(): ScrollView {
        val scroll = ScrollView(this).apply {
            isFillViewport = true
            isVerticalScrollBarEnabled = false
            clipToPadding = false
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT
            )
        }
        // The cover-art wash lives in the global background (musicAmbientLayer) so it also runs
        // under the header instead of ending in a hard seam below it.
        val stage = FrameLayout(this).apply {
            clipChildren = false
            clipToPadding = false
        }

        val col = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            gravity = Gravity.CENTER_VERTICAL
            clipChildren = false
            clipToPadding = false
            setPadding(dp(40), dp(6), dp(40), dp(18))
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT
            )
        }
        stage.addView(col)

        // ===== Now playing: cover on the left, track + transport on the right =====
        val nowRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            clipChildren = false
            clipToPadding = false
        }
        val coverFrame = FrameLayout(this).apply {
            elevation = 0f
            outlineProvider = object : ViewOutlineProvider() {
                override fun getOutline(view: View, outline: Outline) {
                    outline.setRoundRect(0, 0, view.width, view.height, dp(22).toFloat())
                }
            }
            layoutParams = LinearLayout.LayoutParams(dp(236), dp(236)).apply { marginEnd = dp(34) }
        }
        ivHomeCover = ImageView(this).apply {
            setImageResource(R.drawable.cover_placeholder)
            scaleType = ImageView.ScaleType.FIT_XY
            SpatialUiKit.clipRounded(this, 22)
            layoutParams = FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT)
        }
        viewHomeCoverBorder = View(this).apply {
            visibility = View.GONE
            background = GradientDrawable().apply {
                setColor(Color.TRANSPARENT)
                setStroke(dp(1), Color.parseColor("#33FFFFFF"))
                cornerRadius = dp(22).toFloat()
            }
            layoutParams = FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT)
        }
        coverFrame.addView(ivHomeCover)
        coverFrame.addView(viewHomeCoverBorder)
        nowRow.addView(coverFrame)

        val metaCol = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            clipChildren = false
            clipToPadding = false
            layoutParams = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f)
        }
        val badgeRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
        }
        tvHomeSourceBadge = TextView(this).apply {
            text = "ЯНДЕКС МУЗЫКА"
            setTextColor(UiTokens.TEXT_PRIMARY)
            textSize = 10.5f
            typeface = Typeface.DEFAULT_BOLD
            letterSpacing = 0.1f
            setPadding(dp(10), dp(3), dp(10), dp(3))
            background = GradientDrawable().apply {
                setColor(Color.parseColor("#26FFFFFF"))
                cornerRadius = dp(999).toFloat()
            }
        }
        tvHomeCodecBadge = TextView(this).apply {
            text = ""
            setTextColor(UiTokens.ACCENT)
            textSize = 10f
            typeface = Typeface.DEFAULT_BOLD
            visibility = View.GONE
            setPadding(dp(8), dp(3), dp(8), dp(3))
            background = GradientDrawable().apply {
                setColor(Color.parseColor("#2238BDF8"))
                cornerRadius = dp(999).toFloat()
            }
            layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                marginStart = dp(6)
            }
        }
        tvHomeAuthBadge = TextView(this).apply {
            text = "Проверка входа..."
            setTextColor(UiTokens.TEXT_MUTED)
            textSize = 11f
            maxLines = 1
            ellipsize = TextUtils.TruncateAt.END
            layoutParams = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).apply {
                marginStart = dp(10)
            }
        }
        badgeRow.addView(tvHomeSourceBadge)
        badgeRow.addView(tvHomeCodecBadge)
        badgeRow.addView(tvHomeAuthBadge)
        metaCol.addView(badgeRow)

        tvHomeTrackTitle = TextView(this).apply {
            text = "Моя волна — поток музыки"
            setTextColor(Color.WHITE)
            textSize = 30f
            typeface = Typeface.create("sans-serif-medium", Typeface.BOLD)
            maxLines = 2
            ellipsize = TextUtils.TruncateAt.END
            setPadding(0, dp(14), 0, 0)
        }
        tvHomeTrackArtist = TextView(this).apply {
            text = "Скажите «${LiveOrbState.effectiveName()}, включи музыку» или выберите подборку ниже"
            setTextColor(UiTokens.TEXT_SECONDARY)
            textSize = 14f
            maxLines = 1
            ellipsize = TextUtils.TruncateAt.END
            setPadding(0, dp(6), 0, dp(16))
        }
        pbHomeTrack = ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal).apply {
            max = 1000
            progress = 0
            progressDrawable = getDrawable(R.drawable.bg_progress_gold)
            layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(5))
        }
        tvHomeTrackTime = TextView(this).apply {
            text = "00:00 / 00:00"
            setTextColor(UiTokens.TEXT_MUTED)
            textSize = 11f
            setPadding(0, dp(5), 0, 0)
        }
        metaCol.addView(tvHomeTrackTitle)
        metaCol.addView(tvHomeTrackArtist)
        metaCol.addView(pbHomeTrack)
        metaCol.addView(tvHomeTrackTime)

        val ctrlRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            clipChildren = false
            clipToPadding = false
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT
            ).apply { topMargin = dp(16) }
        }
        btnHomePrev = makeIconBtn(R.drawable.ic_prev, Color.WHITE) { sendMusicAction("PREV") }
        btnHomePlayPause = makeIconBtn(R.drawable.ic_play, Color.WHITE) { sendMusicAction("PLAY_PAUSE") }
        btnHomeNext = makeIconBtn(R.drawable.ic_next, Color.WHITE) { sendMusicAction("NEXT") }
        btnHomeLike = makeIconBtn(R.drawable.ic_heart_outline, null) { sendMusicAction("LIKE") }
        btnHomeShuffle = makeIconBtn(R.drawable.ic_shuffle, Color.parseColor("#CBD5E1")) { sendMusicAction("SHUFFLE") }
        val transport = listOf(btnHomePrev to 52, btnHomePlayPause to 64, btnHomeNext to 52, btnHomeLike to 52, btnHomeShuffle to 52)
        for ((b, size) in transport) {
            b.root.layoutParams = LinearLayout.LayoutParams(dp(size), dp(size)).apply { marginEnd = dp(12) }
            (b.icon.layoutParams as? FrameLayout.LayoutParams)?.let {
                it.width = dp(if (size > 60) 26 else 20)
                it.height = it.width
            }
            applyFocusScale(b.root, 1.1f)
            ctrlRow.addView(b.root)
        }
        ctrlRow.addView(View(this).apply { layoutParams = LinearLayout.LayoutParams(0, 1, 1f) })
        btnHomeOpen = makeTextIconPill(R.drawable.ic_open_external, "Полный плеер", gold = false) {
            if (latestMusicSnap.sourceType == "radio") launchRadio() else launchYandexMusic()
        }.apply {
            layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, dp(40))
        }
        applyFocusScale(btnHomeOpen)
        ctrlRow.addView(btnHomeOpen)
        metaCol.addView(ctrlRow)
        nowRow.addView(metaCol)
        col.addView(nowRow)

        // ===== Quick start: one-press mixes =====
        col.addView(makeSectionTitle("Быстрый старт", R.drawable.ic_wave).apply {
            setPadding(dp(2), dp(30), 0, dp(10))
        })
        val quickRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            clipChildren = false
            clipToPadding = false
            layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(76))
        }
        val player = { StationAudioService.instance?.musicPlayer }
        val quick = listOf(
            QuickMix("Моя волна", "Под вас", R.drawable.ic_wave, "#F59E0B", "#B45309") { playWave("any") },
            QuickMix("Мне нравится", "Ваши лайки", R.drawable.ic_heart_filled, "#EC4899", "#9D174D") {
                player()?.playLikedTracks() ?: launchYandexMusic()
            },
            QuickMix("Чарт", "Топ сейчас", R.drawable.ic_chart, "#22C55E", "#15803D") {
                player()?.playChartTracks() ?: launchYandexMusic()
            },
            QuickMix("Радио", "Онлайн-станции", R.drawable.ic_sp_antenna, "#64748B", "#334155") { launchRadio() }
        )
        quick.forEachIndexed { idx, q ->
            val tile = makeQuickMixTile(q)
            tile.layoutParams = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.MATCH_PARENT, 1f).apply {
                if (idx < quick.lastIndex) marginEnd = dp(10)
            }
            if (idx == 0) btnHomeWave = tile
            quickRow.addView(tile)
        }
        col.addView(quickRow)

        scroll.addView(stage)
        return scroll
    }

    private data class QuickMix(
        val title: String,
        val subtitle: String,
        val iconRes: Int,
        val fromHex: String,
        val toHex: String,
        val onClick: () -> Unit
    )

    private fun playWave(mood: String) {
        val p = StationAudioService.instance?.musicPlayer
        if (p != null) {
            p.playMyWave(mood, "", openUiOnAuthNeeded = true)
        } else {
            sendMusicServiceCmd("play_my_wave")
        }
    }

    /** Coloured gradient tile for one-press mixes on the Music screen. */
    private fun makeQuickMixTile(q: QuickMix): LinearLayout {
        val normal = GradientDrawable(
            GradientDrawable.Orientation.TL_BR,
            intArrayOf(Color.parseColor(q.fromHex), Color.parseColor(q.toHex))
        ).apply { cornerRadius = dp(18).toFloat() }
        val focused = GradientDrawable(
            GradientDrawable.Orientation.TL_BR,
            intArrayOf(Color.parseColor(q.fromHex), Color.parseColor(q.toHex))
        ).apply {
            cornerRadius = dp(18).toFloat()
            setStroke(dp(2), Color.WHITE)
        }
        val tile = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(dp(14), dp(8), dp(10), dp(8))
            background = android.graphics.drawable.StateListDrawable().apply {
                addState(intArrayOf(android.R.attr.state_focused), focused)
                addState(intArrayOf(), normal)
            }
            alpha = 0.92f
            elevation = dp(4).toFloat()
            isFocusable = true
            isClickable = true
            SpatialUiKit.disableSystemHighlight(this)
            setOnClickListener { q.onClick() }
        }
        tile.addView(ImageView(this).apply {
            val d = getDrawable(q.iconRes)?.mutate()
            d?.setTint(Color.WHITE)
            setImageDrawable(d)
            scaleType = ImageView.ScaleType.FIT_CENTER
            layoutParams = LinearLayout.LayoutParams(dp(18), dp(18))
        })
        tile.addView(TextView(this).apply {
            text = q.title
            setTextColor(Color.WHITE)
            textSize = 13f
            typeface = Typeface.create("sans-serif-medium", Typeface.BOLD)
            maxLines = 1
            ellipsize = TextUtils.TruncateAt.END
            setPadding(0, dp(6), 0, 0)
        })
        tile.addView(TextView(this).apply {
            text = q.subtitle
            setTextColor(Color.parseColor("#E6FFFFFF"))
            textSize = 10.5f
            maxLines = 1
            ellipsize = TextUtils.TruncateAt.END
        })
        val prevFocus = tile.onFocusChangeListener
        tile.setOnFocusChangeListener { v, has ->
            prevFocus?.onFocusChange(v, has)
            v.alpha = if (has) 1f else 0.92f
        }
        applyFocusScale(tile, 1.08f)
        return tile
    }

    // -----------------------------------------------------------------------------------------
    // SCREEN 2: BORK × Duo Max Hardware Showcase + QR + Hardware Tiles + Android TV Settings
    // -----------------------------------------------------------------------------------------
    private fun buildScreen2StationSettings(): ScrollView {
        val scroll = object : ScrollView(this) {
            override fun computeScrollDeltaToGetChildRectOnScreen(rect: android.graphics.Rect): Int {
                val heroBottom = if (::stationCardTop.isInitialized) stationCardTop.bottom else dp(184)
                val firstRowFitsFromTop = rect.bottom + dp(8) <= height
                if (rect.top <= heroBottom + dp(68) && (rect.top <= heroBottom || firstRowFitsFromTop)) {
                    return -scrollY
                }
                return super.computeScrollDeltaToGetChildRectOnScreen(rect)
            }
        }.apply {
            isFillViewport = true
            isVerticalScrollBarEnabled = false
            clipToPadding = false
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT
            )
        }
        val col = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            clipChildren = false
            clipToPadding = false
            setPadding(dp(26), dp(4), dp(26), dp(22))
        }

        stationCardTop = buildStationCard()
        col.addView(stationCardTop)

        // Below the card: applications on the left, plugins on the right
        val split = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            clipChildren = false
            clipToPadding = false
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT
            )
        }
        val appsCol = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            clipChildren = false
            clipToPadding = false
            layoutParams = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, STATION_APPS_WEIGHT).apply {
                marginEnd = dp(UiTokens.GAP)
            }
        }
        appsCol.addView(makeSectionTitle("Приложения", R.drawable.ic_yaos_apps).apply {
            setPadding(dp(2), dp(18), 0, dp(6))
        })
        appsGrid = GridLayout(this).apply {
            clipChildren = false
            clipToPadding = false
            columnCount = STATION_GRID_COLUMNS
            useDefaultMargins = false
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT
            )
        }
        appsCol.addView(appsGrid)
        split.addView(appsCol)

        val pluginsCol = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            clipChildren = false
            clipToPadding = false
            layoutParams = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f - STATION_APPS_WEIGHT)
        }
        pluginsCol.addView(makeSectionTitle("Плагины", R.drawable.ic_sp_bolt).apply {
            setPadding(dp(2), dp(18), 0, dp(6))
        })
        pluginsList = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            clipChildren = false
            clipToPadding = false
        }
        pluginsCol.addView(pluginsList)
        split.addView(pluginsCol)
        col.addView(split)
        renderPluginsList(emptyList(), loading = true)
        refreshPluginsAsync()

        // Settings live in their own window; build the controls once so live state keeps updating.
        openStationSettingsPanel = buildOpenStationSettingsPanel()

        scroll.addView(col)
        return scroll
    }

    /** Station identity card: device render, live status, web-remote QR and the main actions. */
    private fun buildStationCard(): FrameLayout {
        val card = FrameLayout(this).apply {
            LiquidGlassKit.applyGlass(
                this,
                radiusDp = UiTokens.CARD_RADIUS,
                baseTint = UiTokens.CARD_TINT,
                focusTint = UiTokens.CARD_FOCUS_TINT,
                normalStroke = UiTokens.CARD_STROKE,
                focusStroke = UiTokens.FOCUS_STROKE,
                refractStrength = 1.0f
            )
            elevation = dp(6).toFloat()
            clipChildren = false
            layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(184))
        }
        card.outlineProvider = object : ViewOutlineProvider() {
            override fun getOutline(view: View, outline: Outline) {
                outline.setRoundRect(0, 0, view.width, view.height, dp(UiTokens.CARD_RADIUS.toInt()).toFloat())
            }
        }
        // Soft brand glow on the left, behind the device render
        card.addView(View(this).apply {
            background = GradientDrawable(
                GradientDrawable.Orientation.LEFT_RIGHT,
                intArrayOf(0x553B5BDB, 0x223B5BDB, 0x00000000)
            ).apply { cornerRadius = dp(UiTokens.CARD_RADIUS.toInt()).toFloat() }
        }, FrameLayout.LayoutParams(dp(360), ViewGroup.LayoutParams.MATCH_PARENT))

        val row = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            clipChildren = false
            setPadding(dp(14), dp(10), dp(20), dp(10))
        }
        card.addView(row, FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT))

        val deviceIv = ImageView(this).apply {
            scaleType = ImageView.ScaleType.FIT_CENTER
            layoutParams = LinearLayout.LayoutParams(dp(136), ViewGroup.LayoutParams.MATCH_PARENT).apply {
                marginEnd = dp(14)
            }
        }
        row.addView(deviceIv)
        thread(isDaemon = true) {
            val bmp = try {
                BitmapFactory.decodeResource(
                    resources,
                    R.drawable.sprite_station_hero,
                    BitmapFactory.Options().apply { inSampleSize = 2 }
                )
            } catch (_: Throwable) { null }
            if (bmp != null) {
                handler.post {
                    if (isFinishing || isDestroyed) {
                        bmp.recycle()
                        return@post
                    }
                    stationHeroBitmap?.recycle()
                    stationHeroBitmap = bmp
                    deviceIv.setImageBitmap(bmp)
                }
            }
        }

        val info = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            gravity = Gravity.CENTER_VERTICAL
            clipChildren = false
            layoutParams = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.MATCH_PARENT, 1f)
        }
        // Kept detached: the clock ticker still writes to them, the header shows time and date.
        tvClock = TextView(this)
        tvDate = TextView(this)

        info.addView(TextView(this).apply {
            text = "Яндекс Станция Макс"
            setTextColor(UiTokens.TEXT_PRIMARY)
            textSize = 21f
            typeface = Typeface.create("sans-serif-medium", Typeface.BOLD)
            maxLines = 1
            ellipsize = TextUtils.TruncateAt.END
        })
        tvStationTelemetry = TextView(this).apply {
            text = "Ожидание системы..."
            setTextColor(UiTokens.TEXT_SECONDARY)
            textSize = 12f
            maxLines = 1
            ellipsize = TextUtils.TruncateAt.END
            setPadding(0, dp(5), 0, 0)
        }
        info.addView(tvStationTelemetry)

        val actions = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            clipChildren = false
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT,
                ViewGroup.LayoutParams.WRAP_CONTENT
            ).apply { topMargin = dp(18) }
        }
        btnStationSettings = makeTextIconPill(R.drawable.ic_settings, "Настройки OpenStation", gold = true) {
            showOpenStationSettings()
        }.apply {
            id = View.generateViewId()
            layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, dp(38)).apply {
                marginEnd = dp(10)
            }
        }
        applyFocusScale(btnStationSettings)
        actions.addView(btnStationSettings)
        btnOtaUpdate = TextView(this).apply {
            id = View.generateViewId()
            text = "OTA"
            setTextColor(Color.parseColor("#E2E8F0"))
            textSize = 12f
            typeface = Typeface.DEFAULT_BOLD
            gravity = Gravity.CENTER
            setPadding(dp(14), 0, dp(14), 0)
            setBackgroundResource(R.drawable.bg_pill)
            isFocusable = true
            isClickable = true
            layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, dp(38))
            setOnClickListener { openOtaDialog() }
        }
        applyFocusScale(btnOtaUpdate)
        actions.addView(btnOtaUpdate)
        info.addView(actions)
        row.addView(info)

        // Web remote: big scannable QR with the address under it (clickable for a zoomed QR dialog)
        val qrCol = LinearLayout(this).apply {
            id = View.generateViewId()
            orientation = LinearLayout.VERTICAL
            gravity = Gravity.CENTER_HORIZONTAL
            setPadding(dp(8), dp(6), dp(8), dp(6))
            LiquidGlassKit.applyGlass(
                this,
                radiusDp = 16f,
                baseTint = Color.argb(0, 12, 20, 36),
                focusTint = Color.argb(120, 22, 42, 74),
                normalStroke = Color.argb(0, 255, 255, 255),
                focusStroke = UiTokens.FOCUS_STROKE,
                refractStrength = 0.7f
            )
            isFocusable = true
            isClickable = true
            layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT)
            setOnClickListener { showWebRemoteQrModal() }
        }
        qrColCard = qrCol
        applyFocusScale(qrCol)
        val qrFrame = FrameLayout(this).apply {
            setPadding(dp(6), dp(6), dp(6), dp(6))
            background = GradientDrawable().apply {
                setColor(Color.parseColor("#F8FAFC"))
                cornerRadius = dp(14).toFloat()
            }
        }
        ivQr = ImageView(this).apply {
            layoutParams = FrameLayout.LayoutParams(dp(92), dp(92))
            scaleType = ImageView.ScaleType.FIT_CENTER
        }
        qrFrame.addView(ivQr)
        qrCol.addView(qrFrame)
        qrCol.addView(TextView(this).apply {
            text = "Веб-пульт"
            setTextColor(UiTokens.TEXT_PRIMARY)
            textSize = 11.5f
            typeface = Typeface.DEFAULT_BOLD
            gravity = Gravity.CENTER
            setPadding(0, dp(5), 0, 0)
        })
        tvIpLine = TextView(this).apply {
            text = "127.0.0.1:8080"
            setTextColor(UiTokens.ACCENT)
            textSize = 10.5f
            gravity = Gravity.CENTER
            maxLines = 1
        }
        qrCol.addView(tvIpLine)
        row.addView(qrCol)

        btnStationSettings.nextFocusUpId = btnStationSettings.id
        btnStationSettings.nextFocusRightId = btnOtaUpdate.id
        btnOtaUpdate.nextFocusUpId = btnOtaUpdate.id
        btnOtaUpdate.nextFocusLeftId = btnStationSettings.id
        btnOtaUpdate.nextFocusRightId = qrCol.id
        qrCol.nextFocusUpId = qrCol.id
        qrCol.nextFocusLeftId = btnOtaUpdate.id

        for (heroBtn in arrayOf<View>(btnStationSettings, btnOtaUpdate, qrCol)) {
            val prevFocusListener = heroBtn.onFocusChangeListener
            heroBtn.onFocusChangeListener = View.OnFocusChangeListener { v, hasFocus ->
                prevFocusListener?.onFocusChange(v, hasFocus)
                if (hasFocus && ::page2Scroll.isInitialized) {
                    page2Scroll.post { page2Scroll.smoothScrollTo(0, 0) }
                }
            }
        }
        return card
    }

    private fun showWebRemoteQrModal() {
        val ip = cachedLocalIp ?: detectLocalIp(force = true)
        val url = SetupAddress.webUrl(ip)
        val panel = makeModalGlassPanel(440).apply {
            gravity = Gravity.CENTER_HORIZONTAL
        }
        panel.addView(TextView(this).apply {
            text = "Веб-пульт OpenStation"
            setTextColor(UiTokens.TEXT_PRIMARY)
            textSize = 20f
            typeface = Typeface.create("sans-serif-medium", Typeface.BOLD)
            gravity = Gravity.CENTER
        })
        panel.addView(TextView(this).apply {
            text = if (url != null) "Отсканируйте QR-код камерой телефона" else "Подключите станцию к Wi-Fi или Ethernet"
            setTextColor(UiTokens.TEXT_MUTED)
            textSize = 13f
            gravity = Gravity.CENTER
            setPadding(0, dp(4), 0, dp(16))
        })
        if (url != null) {
            val bigFrame = FrameLayout(this).apply {
                setPadding(dp(12), dp(12), dp(12), dp(12))
                background = GradientDrawable().apply {
                    setColor(Color.parseColor("#F8FAFC"))
                    cornerRadius = dp(18).toFloat()
                }
                layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                    bottomMargin = dp(14)
                }
            }
            bigFrame.addView(ImageView(this).apply {
                layoutParams = FrameLayout.LayoutParams(dp(230), dp(230))
                scaleType = ImageView.ScaleType.FIT_CENTER
                setImageBitmap(QrGenerator.generateBitmap(url, 360))
            })
            panel.addView(bigFrame)
            panel.addView(TextView(this).apply {
                text = url
                setTextColor(UiTokens.ACCENT)
                textSize = 15.5f
                typeface = Typeface.DEFAULT_BOLD
                gravity = Gravity.CENTER
            })
            panel.addView(TextView(this).apply {
                text = "или http://station-max.local:8080"
                setTextColor(UiTokens.TEXT_SECONDARY)
                textSize = 12f
                gravity = Gravity.CENTER
                setPadding(0, dp(3), 0, dp(16))
            })
        }
        val btnClose = makeTextIconPill(0, "Закрыть", gold = true) {
            closeHomeCustomizationMenu()
        }.apply {
            setPadding(dp(22), dp(8), dp(22), dp(8))
        }
        applyFocusScale(btnClose)
        panel.addView(btnClose)
        presentOverlayModal(panel, btnClose)
    }

    /**
     * "Настройки OpenStation": every station setting in one window; Android's own settings are a
     * single entry at the end.
     */
    private fun buildOpenStationSettingsPanel(): LinearLayout {
        val panel = makeModalGlassPanel(860)
        panel.addView(TextView(this).apply {
            text = "Настройки OpenStation"
            setTextColor(UiTokens.TEXT_PRIMARY)
            textSize = 20f
            typeface = Typeface.create("sans-serif-medium", Typeface.BOLD)
        })
        panel.addView(TextView(this).apply {
            text = "То же самое доступно в веб-пульте на телефоне"
            setTextColor(UiTokens.TEXT_MUTED)
            textSize = 11.5f
            setPadding(0, dp(2), 0, dp(4))
        })

        fun section(label: String, iconRes: Int) = makeSectionTitle(label, iconRes).apply {
            setPadding(dp(2), dp(14), 0, dp(8))
        }
        // One tile style for the whole window: icon badge, fixed title, live value underneath.
        fun rowOf(views: List<View>): LinearLayout = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            clipChildren = false
            clipToPadding = false
            layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(SETTINGS_TILE_HEIGHT))
            views.forEachIndexed { idx, v ->
                v.layoutParams = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.MATCH_PARENT, 1f).apply {
                    if (idx < views.lastIndex) marginEnd = dp(8)
                }
                addView(v)
            }
        }

        panel.addView(section("Звук и свет", R.drawable.ic_hw_speaker))
        tileRoute = makeSettingTile(R.drawable.ic_hw_speaker, "Выход звука", "Авто") { cycleOutputRoute() }
        tileEq = makeSettingTile(R.drawable.ic_hw_eq, "Эквалайзер", "Баланс") { cycleEqPreset() }
        tileMute = makeSettingTile(R.drawable.ic_hw_mic_on, "Микрофон", "Включён") { toggleMute() }
        tileRing = makeSettingTile(R.drawable.ic_hw_ring, "Кольцо", "Спектр") { cycleRingMode() }
        tileVis = makeSettingTile(R.drawable.ic_wave, "Экранчик", visualizerLabel(LiveOrbState.visualizerStyle)) {
            cycleVisualizerStyle()
        }
        panel.addView(rowOf(listOf(tileRoute.root, tileEq.root, tileMute.root, tileRing.root, tileVis.root)))

        panel.addView(section("Алиса и управление", R.drawable.ic_sp_sparkle))
        val persona = makeSettingTile(R.drawable.ic_sp_sparkle, "Ассистент", LiveOrbState.effectiveName()) {
            showAssistantPersonaModal()
        }
        btnServicePersona = persona.root
        tvServicePersona = persona.label
        val timers = makeSettingTile(R.drawable.ic_sp_timer, "Таймеры", "Нет активных") { showTimersModal() }
        btnServiceTimers = timers.root
        tvServiceTimers = timers.label
        val gestures = makeSettingTile(R.drawable.ic_sp_dpad, "Жесты и кнопки", "Без экрана") { showBlindControlsModal() }
        val remote = makeSettingTile(R.drawable.ic_sp_gamepad, "Пульт", "BLE-подключение") {
            closeHomeCustomizationMenu(immediate = true)
            startActivity(Intent(this, RemoteSetupActivity::class.java))
        }
        val keyboard = makeSettingTile(R.drawable.ic_hw_keyboard, "Клавиатура", "Ввод текста") { showKeyboardModal() }
        panel.addView(rowOf(listOf(persona.root, timers.root, gestures.root, remote.root, keyboard.root)))

        panel.addView(section("Система", R.drawable.ic_settings))
        tileCec = makeSettingTile(R.drawable.ic_hw_tv, "Телевизор", "Вкл/выкл по HDMI") { toggleCec() }
        val updates = makeSettingTile(R.drawable.ic_sp_download, "Обновления", "Версия ${BuildConfig.VERSION_NAME}") {
            closeHomeCustomizationMenu(immediate = true)
            openOtaDialog()
        }
        val wizard = makeSettingTile(R.drawable.ic_sp_sparkle, "Мастер", "Первая настройка") {
            closeHomeCustomizationMenu(immediate = true)
            openSetupWizard(manual = true)
        }
        val diag = makeSettingTile(R.drawable.ic_hw_chip, "Диагностика", "Wi-Fi и Bluetooth") {
            closeHomeCustomizationMenu(immediate = true)
            miscRepairHelper.showManual()
        }
        val androidSettings = makeSettingTile(R.drawable.ic_settings, "Android", "Настройки ТВ") {
            closeHomeCustomizationMenu(immediate = true)
            launchPackageName("com.android.tv.settings")
        }
        panel.addView(rowOf(listOf(tileCec.root, updates.root, wizard.root, diag.root, androidSettings.root)))
        return panel
    }

    private fun showOpenStationSettings() {
        val panel = openStationSettingsPanel ?: return
        (panel.parent as? ViewGroup)?.removeView(panel)
        presentOverlayModal(panel, tileRoute.root)
    }

    // -----------------------------------------------------------------------------------------
    // PLUGINS PANEL (Station screen, right column) — talks to openstationd /api/plugins
    // -----------------------------------------------------------------------------------------
    private data class PluginItem(
        val id: String,
        val name: String,
        val category: String,
        val description: String,
        val enabled: Boolean,
        val lastError: String,
        val actions: List<Pair<String, String>>
    )

    private fun refreshPluginsAsync() {
        thread(name = "PluginsFetch", isDaemon = true) {
            val items = try {
                val conn = (URL("http://127.0.0.1:8080/api/plugins").openConnection() as HttpURLConnection).apply {
                    connectTimeout = 1500
                    readTimeout = 4000
                }
                val body = conn.inputStream.bufferedReader(Charsets.UTF_8).use { it.readText() }
                conn.disconnect()
                val arr = JSONObject(body).optJSONArray("plugins") ?: JSONArray()
                (0 until arr.length()).mapNotNull { i ->
                    val o = arr.optJSONObject(i) ?: return@mapNotNull null
                    val acts = o.optJSONArray("actions") ?: JSONArray()
                    PluginItem(
                        id = o.optString("id"),
                        name = o.optString("name", o.optString("id")),
                        category = o.optString("category"),
                        description = o.optString("description"),
                        enabled = o.optBoolean("enabled", false),
                        lastError = o.optString("lastError"),
                        actions = (0 until acts.length()).mapNotNull { j ->
                            val a = acts.optJSONObject(j) ?: return@mapNotNull null
                            a.optString("id") to a.optString("label", a.optString("id"))
                        }
                    )
                }.filter { it.id.isNotBlank() }
            } catch (_: Throwable) {
                null
            }
            handler.post {
                if (isFinishing || isDestroyed) return@post
                if (items == null) renderPluginsList(emptyList(), loading = false, offline = true)
                else renderPluginsList(items, loading = false)
            }
        }
    }

    private fun renderPluginsList(items: List<PluginItem>, loading: Boolean, offline: Boolean = false) {
        val list = pluginsList ?: return
        pluginItemsById.clear()
        items.forEach { pluginItemsById[it.id] = it }
        val focusedId = (currentFocus?.tag as? String)?.removePrefix("plugin:")
        list.removeAllViews()
        if (items.isEmpty()) {
            list.addView(TextView(this).apply {
                text = when {
                    loading -> "Загрузка плагинов..."
                    offline -> "Служба openstationd недоступна"
                    else -> "Плагины не установлены.\nКаталог — в веб-пульте, раздел «Плагины»."
                }
                setTextColor(UiTokens.TEXT_MUTED)
                textSize = 11.5f
                setPadding(dp(16), dp(14), dp(16), dp(14))
                LiquidGlassKit.applyGlass(
                    this,
                    radiusDp = UiTokens.TILE_RADIUS,
                    baseTint = UiTokens.TILE_TINT,
                    normalStroke = UiTokens.TILE_STROKE,
                    refractStrength = 0.85f
                )
            })
            return
        }
        for ((idx, p) in items.withIndex()) {
            val row = makePluginRow(p)
            row.layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(62)).apply {
                bottomMargin = dp(8)
            }
            if (idx == 0) {
                row.nextFocusUpId = when {
                    ::qrColCard.isInitialized -> qrColCard.id
                    ::btnOtaUpdate.isInitialized -> btnOtaUpdate.id
                    else -> View.NO_ID
                }
            }
            list.addView(row)
            if (p.id == focusedId) row.requestFocus()
        }
        val enabled = items.count { it.enabled }
        list.addView(TextView(this).apply {
            text = "Включено $enabled из ${items.size}\n" +
                "OK — вкл/выкл · удерживайте OK — действия\n" +
                "Каталог плагинов — веб-пульт, раздел «Плагины»"
            setTextColor(UiTokens.TEXT_MUTED)
            textSize = 10.5f
            setLineSpacing(dp(2).toFloat(), 1f)
            setPadding(dp(4), dp(4), 0, 0)
        })
    }

    private fun makePluginRow(p: PluginItem): LinearLayout {
        val row = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(dp(10), dp(6), dp(12), dp(6))
            tag = "plugin:${p.id}"
            LiquidGlassKit.applyGlass(
                this,
                radiusDp = UiTokens.TILE_RADIUS,
                baseTint = UiTokens.TILE_TINT,
                focusTint = UiTokens.TILE_FOCUS_TINT,
                normalStroke = UiTokens.TILE_STROKE,
                focusStroke = UiTokens.FOCUS_STROKE,
                refractStrength = 0.85f
            )
            isFocusable = true
            isClickable = true
            setOnClickListener { togglePlugin(p) }
        }
        applyFocusScale(row)
        // Same icon badge as the settings tiles; lit up while the plugin runs.
        row.addView(FrameLayout(this).apply {
            background = GradientDrawable().apply {
                setColor(if (p.enabled) Color.parseColor("#3334D399") else Color.parseColor("#1F7DD3FC"))
                cornerRadius = dp(10).toFloat()
            }
            layoutParams = LinearLayout.LayoutParams(dp(32), dp(32)).apply { marginEnd = dp(10) }
            addView(ImageView(this@MainActivity).apply {
                setImageResource(R.drawable.ic_sp_bolt)
                setColorFilter(if (p.enabled) Color.parseColor("#34D399") else UiTokens.ACCENT, PorterDuff.Mode.SRC_IN)
                scaleType = ImageView.ScaleType.FIT_CENTER
                layoutParams = FrameLayout.LayoutParams(dp(16), dp(16), Gravity.CENTER)
            })
        })
        val textCol = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            layoutParams = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f)
        }
        textCol.addView(TextView(this).apply {
            text = p.name
            setTextColor(UiTokens.TEXT_PRIMARY)
            textSize = 12.5f
            typeface = Typeface.create("sans-serif-medium", Typeface.BOLD)
            maxLines = 1
            ellipsize = TextUtils.TruncateAt.END
        })
        textCol.addView(TextView(this).apply {
            text = when {
                p.lastError.isNotBlank() -> "Ошибка: ${p.lastError}"
                p.category.isNotBlank() -> p.category
                else -> "Плагин"
            }
            setTextColor(if (p.lastError.isNotBlank()) Color.parseColor("#FCA5A5") else UiTokens.TEXT_MUTED)
            textSize = 10.5f
            maxLines = 1
            ellipsize = TextUtils.TruncateAt.END
            setPadding(0, dp(2), 0, 0)
        })
        row.addView(textCol)
        row.addView(TextView(this).apply {
            text = if (p.enabled) "Вкл" else "Выкл"
            setTextColor(if (p.enabled) Color.parseColor("#0B0F17") else UiTokens.TEXT_SECONDARY)
            textSize = 11f
            typeface = Typeface.DEFAULT_BOLD
            gravity = Gravity.CENTER
            setPadding(dp(12), dp(4), dp(12), dp(4))
            background = GradientDrawable().apply {
                setColor(if (p.enabled) Color.parseColor("#34D399") else Color.parseColor("#1FFFFFFF"))
                cornerRadius = dp(999).toFloat()
            }
            layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                marginStart = dp(8)
            }
        })
        return row
    }

    private fun postPluginApi(path: String, body: JSONObject): JSONObject? {
        return try {
            val conn = (URL("http://127.0.0.1:8080$path").openConnection() as HttpURLConnection).apply {
                requestMethod = "POST"
                doOutput = true
                connectTimeout = 1500
                readTimeout = 30000
                setRequestProperty("Content-Type", "application/json")
            }
            conn.outputStream.use { it.write(body.toString().toByteArray(Charsets.UTF_8)) }
            val stream = if (conn.responseCode in 200..299) conn.inputStream else conn.errorStream
            val text = stream?.bufferedReader(Charsets.UTF_8)?.use { it.readText() }.orEmpty()
            conn.disconnect()
            JSONObject(text)
        } catch (_: Throwable) {
            null
        }
    }

    private fun togglePlugin(p: PluginItem) {
        thread(name = "PluginToggle", isDaemon = true) {
            val res = postPluginApi("/api/plugins/toggle", JSONObject().put("id", p.id).put("enabled", !p.enabled))
            handler.post {
                if (res == null || !res.optBoolean("ok", false)) {
                    Toast.makeText(this, "Не удалось переключить «${p.name}»: ${res?.optString("error") ?: "нет связи"}", Toast.LENGTH_SHORT).show()
                } else {
                    Toast.makeText(this, "«${p.name}» ${if (!p.enabled) "включён" else "выключен"}", Toast.LENGTH_SHORT).show()
                }
                refreshPluginsAsync()
            }
        }
    }

    private fun showPluginDetails(p: PluginItem) {
        val panel = makeModalGlassPanel(640)
        panel.addView(TextView(this).apply {
            text = p.name
            setTextColor(UiTokens.TEXT_PRIMARY)
            textSize = 19f
            typeface = Typeface.create("sans-serif-medium", Typeface.BOLD)
        })
        if (p.description.isNotBlank()) {
            panel.addView(TextView(this).apply {
                text = p.description
                setTextColor(UiTokens.TEXT_MUTED)
                textSize = 11.5f
                setPadding(0, dp(4), 0, dp(10))
            })
        }
        var first: View? = null
        val toggle = makeModalChoicePill(if (p.enabled) "Выключить плагин" else "Включить плагин", !p.enabled) {
            closeHomeCustomizationMenu()
            togglePlugin(p)
        }
        panel.addView(toggle)
        first = toggle
        if (p.actions.isNotEmpty()) {
            panel.addView(makeModalSubHeading("Действия"))
            for ((aid, label) in p.actions) {
                panel.addView(makeModalChoicePill(label, false) {
                    closeHomeCustomizationMenu()
                    thread(name = "PluginAction", isDaemon = true) {
                        val res = postPluginApi("/api/plugins/action", JSONObject().put("id", p.id).put("actionId", aid))
                        handler.post {
                            val ok = res?.optBoolean("ok", false) == true
                            val msg = res?.optString("message").takeUnless { it.isNullOrBlank() }
                                ?: res?.optString("error").takeUnless { it.isNullOrBlank() }
                                ?: if (ok) "Готово" else "Нет связи с openstationd"
                            Toast.makeText(this, "$label: $msg", Toast.LENGTH_LONG).show()
                            refreshPluginsAsync()
                        }
                    }
                })
            }
        }
        presentOverlayModal(panel, first)
    }

    // -----------------------------------------------------------------------------------------
    // MORPHING BOTTOM DOCK BAR (Receives shrunken AliceOrbView + shows Assistant Text)
    // -----------------------------------------------------------------------------------------
    private fun buildBottomDockBar(): LinearLayout {
        val bar = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            bottomDockBg = LiquidGlassKit.applyGlass(
                this,
                radiusDp = 22f,
                baseTint = Color.parseColor("#78080D18"),
                focusTint = Color.parseColor("#92121D32"),
                normalStroke = Color.parseColor("#24FFFFFF"),
                focusStroke = Color.parseColor("#667DB8D6"),
                refractStrength = 1.0f
            )
            elevation = dp(10).toFloat()
            setPadding(dp(12), dp(8), dp(14), dp(8))
            isFocusable = true
            isClickable = true

            setOnClickListener { triggerAlice() }
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                dp(68),
                Gravity.BOTTOM
            ).apply {
                leftMargin = dp(26)
                rightMargin = dp(26)
                bottomMargin = dp(10)
            }
        }

        // Empty left socket (62dp wide) directly beneath where heroOrbView scales down to 56dp
        val orbSlotSpacer = View(this).apply {
            layoutParams = LinearLayout.LayoutParams(dp(62), dp(52)).apply {
                marginEnd = dp(12)
            }
        }
        bar.addView(orbSlotSpacer)

        val textCol = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            layoutParams = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f)
        }

        val metaRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
        }
        dockStateDotBg = GradientDrawable().apply {
            shape = GradientDrawable.OVAL
            setColor(Color.parseColor("#38BDF8"))
        }
        val dockDot = View(this).apply {
            background = dockStateDotBg
            layoutParams = LinearLayout.LayoutParams(dp(7), dp(7)).apply {
                marginEnd = dp(7)
            }
        }
        tvDockState = TextView(this).apply {
            text = "${LiveOrbState.effectiveName().uppercase()} · ${LiveOrbState.readyWord(caps = true)}"
            setTextColor(Color.parseColor("#E8C686"))
            textSize = 11f
            letterSpacing = 0.08f
            typeface = Typeface.DEFAULT_BOLD
            maxLines = 1
        }
        tvDockMusic = TextView(this).apply {
            text = ""
            setTextColor(Color.parseColor("#94A3B8"))
            textSize = 11f
            maxLines = 1
            ellipsize = TextUtils.TruncateAt.END
            gravity = Gravity.END
            layoutParams = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).apply {
                marginStart = dp(12)
                marginEnd = dp(12)
            }
        }
        metaRow.addView(dockDot)
        metaRow.addView(tvDockState)
        metaRow.addView(tvDockMusic)

        tvDockReply = TextView(this).apply {
            text = "Скажите «${LiveOrbState.effectiveName()}» или нажмите сюда для вопроса"
            setTextColor(Color.parseColor("#F8FAFC"))
            textSize = 13.5f
            typeface = Typeface.create("sans-serif-medium", Typeface.NORMAL)
            maxLines = 2
            ellipsize = TextUtils.TruncateAt.END
            setPadding(0, dp(2), dp(8), 0)
        }
        textCol.addView(metaRow)
        textCol.addView(tvDockReply)
        bar.addView(textCol)

        btnDockHome = makeTextIconPill(R.drawable.ic_wave, "Сфера", gold = false) {
            setPage(0, animate = true)
        }.apply {
            layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, dp(34))
        }
        bar.addView(btnDockHome)

        return bar
    }

    // -----------------------------------------------------------------------------------------
    // SMOOTH PAGE TRANSITION & CONTINUOUS SPHERE MORPHING MATH
    // -----------------------------------------------------------------------------------------
    private fun switchToPage(targetPage: Int) {
        setPage(targetPage, animate = true)
    }

    private fun updatePageTabs(active: Int) {
        for ((page, tv) in pageTabViews) {
            val on = page == active
            tv.setTextColor(if (on) UiTokens.TEXT_PRIMARY else UiTokens.TEXT_MUTED)
            tv.typeface = if (on) Typeface.create("sans-serif-medium", Typeface.BOLD) else Typeface.DEFAULT
            tv.background = if (on) {
                GradientDrawable().apply {
                    setColor(Color.parseColor("#26FFFFFF"))
                    setStroke(dp(1), Color.parseColor("#22FFFFFF"))
                    cornerRadius = dp(999).toFloat()
                }
            } else null
        }
    }

    private fun setPage(targetIdx: Int, animate: Boolean) {
        val clamped = targetIdx.coerceIn(0, 2)
        val prevPage = currentPage
        currentPage = clamped
        updatePageTabs(clamped)

        // Drop the old end-listener first: cancel() would fire it and snap to the new page mid-slide
        pageAnimator?.removeAllListeners()
        pageAnimator?.cancel()

        if (clamped == 1) {
            renderMusicSnapshot(latestMusicSnap, forceViews = true)
        } else if (clamped == 2) {
            if (::page2Scroll.isInitialized) page2Scroll.scrollTo(0, 0)
            refreshPluginsAsync()
            updateClock(force = true)
            updateNetworkHeader(cachedLocalIp, force = true)
            syncPills(forceViews = true)
        }

        // Make involved pages visible during slide transition
        page0View.visibility = View.VISIBLE
        page1Scroll.visibility = View.VISIBLE
        page2Scroll.visibility = View.VISIBLE
        page0View.descendantFocusability = ViewGroup.FOCUS_AFTER_DESCENDANTS
        page1Scroll.descendantFocusability = ViewGroup.FOCUS_AFTER_DESCENDANTS
        page2Scroll.descendantFocusability = ViewGroup.FOCUS_AFTER_DESCENDANTS

        // Move focus before hiding the outgoing page.
        if (clamped != prevPage) {
            focusInitialControlOnPage(clamped, immediate = true)
        }

        val targetPos = HomePageOrder.position(clamped).toFloat()
        if (!animate || abs(targetPos - currentPagePos) < 0.005f) {
            currentPagePos = targetPos
            applyPageVisuals(currentPagePos)
            focusInitialControlOnPage(clamped, immediate = true)
            finalizePageVisibility()
            return
        }

        pageAnimator = ValueAnimator.ofFloat(currentPagePos, targetPos).apply {
            duration = if (abs(HomePageOrder.position(clamped) - HomePageOrder.position(prevPage)) > 1) 480L else 420L
            interpolator = easeOutCubic
            addUpdateListener { anim ->
                currentPagePos = anim.animatedValue as Float
                applyPageVisuals(currentPagePos)
            }
            addListener(object : AnimatorListenerAdapter() {
                override fun onAnimationEnd(animation: Animator) {
                    currentPagePos = HomePageOrder.position(currentPage).toFloat()
                    applyPageVisuals(currentPagePos)
                    focusInitialControlOnPage(currentPage, immediate = true)
                    finalizePageVisibility()
                }
            })
            start()
        }
    }

    private fun finalizePageVisibility() {
        val pages = arrayOf<ViewGroup>(page0View, page1Scroll, page2Scroll)
        pages.forEachIndexed { idx, v ->
            val active = (idx == currentPage)
            v.visibility = if (active) View.VISIBLE else View.INVISIBLE
            v.descendantFocusability = if (active) ViewGroup.FOCUS_AFTER_DESCENDANTS else ViewGroup.FOCUS_BLOCK_DESCENDANTS
        }
        val showDock = (currentPage != 0) && (LiveOrbState.assistantState != "idle")
        bottomDockBar.visibility = if (showDock) View.VISIBLE else View.GONE
        syncLayerFocusability()
    }

    private fun focusPageControlDirect(idx: Int) {
        if (appsDrawerOpen || homeCustomOpen || appContextOpen || appInfoOpen) return
        when (idx) {
            0 -> if (::btnHeroOrbClick.isInitialized) btnHeroOrbClick.requestFocus()
            1 -> if (::btnHomePlayPause.isInitialized) btnHomePlayPause.root.requestFocus()
            2 -> {
                val firstApp = if (::appsGrid.isInitialized && appsGrid.childCount > 0) appsGrid.getChildAt(0) else null
                when {
                    firstApp != null -> firstApp.requestFocus()
                    ::btnStationSettings.isInitialized -> btnStationSettings.requestFocus()
                }
            }
        }
    }

    private fun focusInitialControlOnPage(idx: Int, immediate: Boolean = false) {
        if (immediate) {
            focusPageControlDirect(idx)
        } else {
            handler.post {
                focusPageControlDirect(idx)
            }
        }
    }

    private fun applyPageVisuals(pagePos: Float) {
        val w = (if (rootFrame.width > 0) rootFrame.width else resources.displayMetrics.widthPixels).toFloat()
        val h = (if (rootFrame.height > 0) rootFrame.height else resources.displayMetrics.heightPixels).toFloat()
        val topBarBottom = max(dp(46).toFloat(), topBar.bottom.toFloat())

        // 1. Horizontal slide + depth alpha across the 3 screens
        page0View.translationX = (1f - pagePos) * w
        page1Scroll.translationX = (0f - pagePos) * w
        page2Scroll.translationX = (2f - pagePos) * w

        page0View.alpha = (1f - abs(pagePos - 1f) * 1.15f).coerceIn(0f, 1f)
        if (::musicAmbientLayer.isInitialized) {
            val ambient = (1f - pagePos).coerceIn(0f, 1f)
            musicAmbientLayer.alpha = ambient
            musicAmbientLayer.visibility = if (ambient > 0.005f) View.VISIBLE else View.INVISIBLE
        }
        page1Scroll.alpha = (1f - abs(pagePos) * 0.45f).coerceIn(0f, 1f)
        page2Scroll.alpha = (1f - abs(pagePos - 2f) * 0.45f).coerceIn(0f, 1f)

        // 2. Bottom Dock Bar fade + rise into view ONLY when Alice is actively engaged on Screens 1 & 2
        val dockActive = (LiveOrbState.assistantState != "idle")
        val distanceFromHome = abs(pagePos - 1f)
        val dockAlpha = if (dockActive) ((distanceFromHome - 0.14f) / 0.86f).coerceIn(0f, 1f) else 0f
        bottomDockBar.alpha = dockAlpha
        bottomDockBar.translationY = (1f - dockAlpha) * dp(44).toFloat()
        if (dockAlpha > 0.01f) {
            if (bottomDockBar.visibility != View.VISIBLE) bottomDockBar.visibility = View.VISIBLE
        } else if (bottomDockBar.visibility != View.GONE && currentPage != 0) {
            bottomDockBar.visibility = View.GONE
        }

        // 3. Persistent Alice Sphere Morph: shrinks into dock when busy, smoothly dissolves on idle page slide
        val dockT = distanceFromHome.coerceIn(0f, 1f)
        val heroSize = dp(320).toFloat()
        val dockSize = dp(56).toFloat()

        val cx0 = w * 0.5f
        val cy0 = topBarBottom + heroSize * 0.5f
        val cx1 = dp(26 + 12 + 31).toFloat()
        val cy1 = h - dp(10 + 34).toFloat()

        val cx = lerp(cx0, cx1, dockT)
        val cy = lerp(cy0, cy1, dockT)
        val sc = lerp(1.0f, dockSize / heroSize, dockT)

        heroOrbView.compactGlowBoost = dockT
        heroOrbView.alpha = if (dockActive) 1f else (1f - dockT * 1.65f).coerceIn(0f, 1f)
        heroOrbView.setAnimationEnabled(
            hdmiRenderAllowed && heroOrbView.alpha > 0.01f && (!::screensaverOverlay.isInitialized || !screensaverOverlay.isOpen)
        )
        heroOrbView.pivotX = heroSize * 0.5f
        heroOrbView.pivotY = heroSize * 0.5f
        heroOrbView.scaleX = sc
        heroOrbView.scaleY = sc
        heroOrbView.translationX = cx - heroSize * 0.5f
        heroOrbView.translationY = cy - heroSize * 0.5f
    }

    // -----------------------------------------------------------------------------------------
    // LIVE ASSISTANT / ORB UI TEXT SYNC (Screen 0 Hero Card + Bottom Dock Bar)
    // -----------------------------------------------------------------------------------------
    private fun renderOrbAssistantUi() {
        val st = LiveOrbState.assistantState
        val effName = LiveOrbState.effectiveName()
        val effMale = LiveOrbState.isGrammaticallyMale()
        val userTxt = if (st == "idle") "" else LiveOrbState.liveUserText.trim()
        val display = LiveOrbState.bestDisplayText()
        val uiKey = "$st|$assistantEnabled|$effName|$effMale|$userTxt|$display"
        if (uiKey == lastOrbUiKey) return
        lastOrbUiKey = uiKey

        val effCaps = effName.uppercase()
        val accent: Int
        val borderColor: Int
        val stateLabel: String
        val heroFallback: String
        val dockFallback: String

        when (st) {
            "connecting" -> {
                accent = Color.parseColor("#38BDF8")
                borderColor = Color.parseColor("#8838BDF8")
                stateLabel = "$effCaps · ПОДКЛЮЧЕНИЕ"
                heroFallback = "Подключаю голосовой поток..."
                dockFallback = "Подключаю голосовой поток..."
            }
            "listening" -> {
                accent = Color.parseColor("#2DD4BF")
                borderColor = Color.parseColor("#992DD4BF")
                stateLabel = "$effCaps · СЛУШАЮ"
                heroFallback = "Говорите, я внимательно слушаю..."
                dockFallback = "Говорите, я внимательно слушаю..."
            }
            "thinking" -> {
                accent = Color.parseColor("#E8C686")
                borderColor = Color.parseColor("#AAE8C686")
                stateLabel = "$effCaps · ДУМАЮ"
                heroFallback = if (userTxt.isNotEmpty()) "Обрабатываю: «$userTxt»" else "Формирую ответ..."
                dockFallback = if (userTxt.isNotEmpty()) "Обрабатываю: «$userTxt»" else "Формирую ответ..."
            }
            "speaking" -> {
                accent = Color.parseColor("#C084FC")
                borderColor = Color.parseColor("#AAC084FC")
                stateLabel = "$effCaps · ОТВЕЧАЮ"
                heroFallback = "Отвечаю голосом..."
                dockFallback = "Отвечаю голосом..."
            }
            "error" -> {
                accent = Color.parseColor("#F87171")
                borderColor = Color.parseColor("#AAF87171")
                stateLabel = "$effCaps · ОШИБКА"
                heroFallback = "Не удалось выполнить запрос"
                dockFallback = "Ошибка ассистента"
            }
            else -> {
                accent = if (assistantEnabled) Color.parseColor("#E2E8F0") else Color.parseColor("#64748B")
                borderColor = Color.parseColor("#18FFFFFF")
                val offUpper = if (effMale) "ВЫКЛЮЧЕН" else "ВЫКЛЮЧЕНА"
                stateLabel = if (assistantEnabled) "$effCaps · ${LiveOrbState.readyWord(caps = true)}" else "$effCaps · $offUpper"
                heroFallback = if (assistantEnabled) "$effName ${LiveOrbState.readyWord()} · Нажмите OK" else "Микрофон выключен · Нажмите OK"
                dockFallback = "Скажите «$effName» или нажмите, чтобы задать вопрос"
            }
        }

        val compactIdle = (st == "idle" && display.isEmpty() && userTxt.isEmpty())
        heroStateDotBg.setColor(accent)
        dockStateDotBg.setColor(accent)
        (heroReplyCard.background as? LiquidGlassKit.RefractiveGlassDrawable)?.setStrokeColors(
            borderColor,
            Color.parseColor("#B0FFFFFF")
        )
        bottomDockBg.setStrokeColors(borderColor, Color.parseColor("#B0FFFFFF"))

        tvHeroState.text = stateLabel
        tvHeroState.setTextColor(accent)
        tvDockState.text = stateLabel
        tvDockState.setTextColor(accent)

        if (compactIdle) {
            heroReplyHeader.visibility = View.GONE
            (heroReplyCard.layoutParams as? FrameLayout.LayoutParams)?.let { lp ->
                if (lp.width != ViewGroup.LayoutParams.WRAP_CONTENT) {
                    lp.width = ViewGroup.LayoutParams.WRAP_CONTENT
                    heroReplyCard.layoutParams = lp
                }
            }
            heroReplyCard.setPadding(dp(20), dp(8), dp(20), dp(9))
            tvHeroReply.gravity = Gravity.CENTER_HORIZONTAL
            tvHeroReply.textSize = 13.5f
            tvHeroReply.text = heroFallback
            tvHeroReply.setTextColor(Color.parseColor("#CBD5E1"))
        } else {
            heroReplyHeader.visibility = View.VISIBLE
            (heroReplyCard.layoutParams as? FrameLayout.LayoutParams)?.let { lp ->
                val targetW = dp(620)
                if (lp.width != targetW) {
                    lp.width = targetW
                    heroReplyCard.layoutParams = lp
                }
            }
            heroReplyCard.setPadding(dp(22), dp(10), dp(22), dp(12))
            tvHeroReply.gravity = Gravity.START
            tvHeroReply.textSize = 15f

            if (userTxt.isNotEmpty() && display != "«$userTxt»") {
                tvHeroUser.text = "Вы: «$userTxt»"
                tvHeroUser.visibility = View.VISIBLE
            } else {
                tvHeroUser.text = ""
                tvHeroUser.visibility = View.GONE
            }

            val heroBody = display.ifEmpty { heroFallback }
            tvHeroReply.text = heroBody
            tvHeroReply.setTextColor(
                if (display.isNotEmpty()) Color.parseColor("#F8FAFC") else Color.parseColor("#CBD5E1")
            )
        }

        val dockBody = display.ifEmpty { dockFallback }
        tvDockReply.text = dockBody
        tvDockReply.setTextColor(
            if (display.isNotEmpty()) Color.parseColor("#F8FAFC") else Color.parseColor("#CBD5E1")
        )

        if (currentPage != 0) {
            val dockActive = (st != "idle")
            if (!dockActive && bottomDockBar.visibility == View.VISIBLE) {
                bottomDockBar.visibility = View.GONE
            } else if (dockActive && bottomDockBar.visibility != View.VISIBLE) {
                bottomDockBar.visibility = View.VISIBLE
            }
            applyPageVisuals(currentPagePos)
        }
    }

    // -----------------------------------------------------------------------------------------
    // REUSABLE UI FACTORIES
    // -----------------------------------------------------------------------------------------
    private fun makeSectionTitle(label: String, iconRes: Int): LinearLayout = LinearLayout(this).apply {
        orientation = LinearLayout.HORIZONTAL
        gravity = Gravity.CENTER_VERTICAL
        setPadding(dp(2), 0, 0, dp(8))
        val iv = ImageView(this@MainActivity).apply {
            val d = getDrawable(iconRes)?.mutate()
            d?.setTint(UiTokens.TEXT_SECTION)
            setImageDrawable(d)
            scaleType = ImageView.ScaleType.FIT_CENTER
            layoutParams = LinearLayout.LayoutParams(dp(14), dp(14)).apply {
                marginEnd = dp(8)
            }
        }
        val tv = TextView(this@MainActivity).apply {
            text = label.uppercase(Locale.getDefault())
            setTextColor(UiTokens.TEXT_SECTION)
            textSize = 11f
            letterSpacing = 0.1f
            typeface = Typeface.DEFAULT_BOLD
        }
        addView(iv)
        addView(tv)
    }

    /** Settings tile: icon badge on the left, fixed title and the live value (returned as label). */
    private fun makeSettingTile(iconRes: Int, title: String, value: String, onClick: () -> Unit): HwTileViews {
        val root = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(dp(10), 0, dp(10), 0)
            LiquidGlassKit.applyGlass(
                this,
                radiusDp = UiTokens.TILE_RADIUS,
                baseTint = UiTokens.TILE_TINT,
                focusTint = UiTokens.TILE_FOCUS_TINT,
                normalStroke = UiTokens.TILE_STROKE,
                focusStroke = UiTokens.FOCUS_STROKE,
                refractStrength = 0.6f
            )
            isFocusable = true
            isClickable = true
            setOnClickListener { onClick() }
            applyFocusScale(this)
        }
        val badge = FrameLayout(this).apply {
            background = GradientDrawable().apply {
                setColor(Color.parseColor("#1F7DD3FC"))
                cornerRadius = dp(10).toFloat()
            }
            layoutParams = LinearLayout.LayoutParams(dp(32), dp(32)).apply { marginEnd = dp(10) }
        }
        val iv = ImageView(this).apply {
            setImageResource(iconRes)
            setColorFilter(UiTokens.ACCENT, PorterDuff.Mode.SRC_IN)
            scaleType = ImageView.ScaleType.FIT_CENTER
            layoutParams = FrameLayout.LayoutParams(dp(16), dp(16), Gravity.CENTER)
        }
        badge.addView(iv)
        val textCol = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            layoutParams = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f)
        }
        textCol.addView(TextView(this).apply {
            text = title
            setTextColor(UiTokens.TEXT_PRIMARY)
            textSize = 12f
            typeface = Typeface.create("sans-serif-medium", Typeface.BOLD)
            maxLines = 1
            ellipsize = TextUtils.TruncateAt.END
        })
        val tvValue = TextView(this).apply {
            text = value
            setTextColor(UiTokens.TEXT_MUTED)
            textSize = 10.5f
            maxLines = 1
            ellipsize = TextUtils.TruncateAt.END
            setPadding(0, dp(1), 0, 0)
        }
        textCol.addView(tvValue)
        root.addView(badge)
        root.addView(textCol)
        return HwTileViews(root, iv, tvValue)
    }

    private fun visibleGridColumns(): Int = if (appsDrawerOpen) APP_GRID_COLUMNS else STATION_GRID_COLUMNS

    private fun appsWord(n: Int): String {
        val m100 = n % 100
        val m10 = n % 10
        return when {
            m100 in 11..14 -> "приложений"
            m10 == 1 -> "приложение"
            m10 in 2..4 -> "приложения"
            else -> "приложений"
        }
    }

    /** Grows a focused tile a little so the remote's position reads from across the room. */
    private fun applyFocusScale(v: View, scale: Float = UiTokens.FOCUS_SCALE) {
        val prev = v.onFocusChangeListener
        v.setOnFocusChangeListener { view, hasFocus ->
            prev?.onFocusChange(view, hasFocus)
            view.animate()
                .scaleX(if (hasFocus) scale else 1f)
                .scaleY(if (hasFocus) scale else 1f)
                .setDuration(120)
                .start()
        }
    }

    private fun makeIconBtn(iconRes: Int, tintColor: Int?, onClick: () -> Unit): IconBtnViews {
        val box = FrameLayout(this).apply {
            setBackgroundResource(R.drawable.bg_pill)
            SpatialUiKit.disableSystemHighlight(this)
            isFocusable = true
            isClickable = true

            setOnClickListener { onClick() }
        }
        val iv = ImageView(this).apply {
            val d = getDrawable(iconRes)?.mutate()
            if (d != null && tintColor != null) d.setTint(tintColor)
            setImageDrawable(d)
            scaleType = ImageView.ScaleType.FIT_CENTER
            layoutParams = FrameLayout.LayoutParams(dp(18), dp(18), Gravity.CENTER)
        }
        box.addView(iv)
        return IconBtnViews(box, iv)
    }

    private fun makeTextIconPill(iconRes: Int, label: String, gold: Boolean, onClick: () -> Unit): LinearLayout =
        LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER
            setPadding(dp(12), dp(4), dp(14), dp(4))
            setBackgroundResource(if (gold) R.drawable.bg_pill_gold else R.drawable.bg_pill)
            SpatialUiKit.disableSystemHighlight(this)
            isFocusable = true
            isClickable = true

            setOnClickListener { onClick() }

            if (iconRes != 0) {
                val iv = ImageView(this@MainActivity).apply {
                    val d = getDrawable(iconRes)?.mutate()
                    if (d != null && gold) d.setTint(Color.parseColor("#0B0F17"))
                    setImageDrawable(d)
                    scaleType = ImageView.ScaleType.FIT_CENTER
                    layoutParams = LinearLayout.LayoutParams(dp(14), dp(14)).apply {
                        marginEnd = dp(6)
                    }
                }
                addView(iv)
            }
            val tv = TextView(this@MainActivity).apply {
                text = label
                setTextColor(Color.parseColor(if (gold) "#0B0F17" else "#F1F5F9"))
                textSize = 11.5f
                typeface = if (gold) Typeface.DEFAULT_BOLD else Typeface.create("sans-serif-medium", Typeface.NORMAL)
                maxLines = 1
            }
            addView(tv)
        }

    // -----------------------------------------------------------------------------------------
    // APPS ORDER / HIDING PREFERENCES & SHARED GRID RENDERER
    // -----------------------------------------------------------------------------------------
    private fun getHiddenAppPackages(): MutableSet<String> {
        val prefs = getSharedPreferences("openstation_apps_prefs", MODE_PRIVATE)
        val raw = prefs.getStringSet("hidden_apps", emptySet()) ?: emptySet()
        return StationAppsPolicy.sanitizeHiddenPackages(raw)
    }

    private fun saveHiddenAppPackages(set: Set<String>) {
        val clean = StationAppsPolicy.sanitizeHiddenPackages(set)
        getSharedPreferences("openstation_apps_prefs", MODE_PRIVATE)
            .edit()
            .putStringSet("hidden_apps", clean)
            .apply()
    }

    private fun getSavedAppOrder(): MutableList<String> {
        val prefs = getSharedPreferences("openstation_apps_prefs", MODE_PRIVATE)
        val raw = prefs.getString("app_order", null) ?: return ArrayList()
        return try {
            val arr = JSONArray(raw)
            val list = ArrayList<String>(arr.length())
            for (i in 0 until arr.length()) {
                val p = arr.optString(i, "")
                if (p.isNotBlank()) list.add(p)
            }
            StationAppsPolicy.sanitizeSavedOrder(list)
        } catch (_: Throwable) {
            ArrayList()
        }
    }

    private fun saveAppOrder(order: List<String>) {
        val arr = JSONArray()
        StationAppsPolicy.sanitizeSavedOrder(order).forEach { arr.put(it) }
        getSharedPreferences("openstation_apps_prefs", MODE_PRIVATE)
            .edit()
            .putString("app_order", arr.toString())
            .apply()
    }

    private fun loadAndRenderApps() {
        val pm = packageManager
        val found = LinkedHashMap<String, AppEntry>()

        fun collect(category: String, isLeanback: Boolean) {
            try {
                val qi = Intent(Intent.ACTION_MAIN).addCategory(category)
                val list = pm.queryIntentActivities(qi, 0)
                for (ri in list) {
                    try {
                        val pkg = ri.activityInfo?.packageName ?: continue
                        if (StationAppsPolicy.shouldSkipDiscoveredPackage(pkg, packageName)) continue
                        val existing = found[pkg]
                        if (existing != null && existing.leanback) continue

                        val launch = if (isLeanback) {
                            pm.getLeanbackLaunchIntentForPackage(pkg)
                        } else {
                            pm.getLaunchIntentForPackage(pkg)
                        } ?: Intent(Intent.ACTION_MAIN).setComponent(ComponentName(pkg, ri.activityInfo.name))
                            .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)

                        val lbl = try { ri.loadLabel(pm).toString() } catch (_: Throwable) { pkg }
                        val ico = try { ri.loadIcon(pm) } catch (_: Throwable) { applicationInfo.loadIcon(pm) }
                        found[pkg] = AppEntry(pkg, lbl, ico, launch, isLeanback)
                    } catch (_: Throwable) {
                    }
                }
            } catch (_: Throwable) {
            }
        }

        collect(Intent.CATEGORY_LEANBACK_LAUNCHER, true)
        collect(Intent.CATEGORY_LAUNCHER, false)

        val baseEntries = found.values.sortedWith(
            compareByDescending<AppEntry> { it.leanback }
                .thenBy { it.label.lowercase(Locale.getDefault()) }
        )

        val appsEntry = AppEntry(
            pkg = PKG_OPENSTATION_APPS,
            label = StationAppsPolicy.MARKET_LABEL,
            icon = getDrawable(R.drawable.ic_market_app) ?: getDrawable(R.drawable.ic_launcher_open) ?: applicationInfo.loadIcon(pm),
            intent = Intent(this, MarketActivity::class.java),
            leanback = true,
            isVirtual = true,
            subtitle = StationAppsPolicy.MARKET_SUBTITLE
        )
        val ymEntry = AppEntry(
            pkg = PKG_YANDEX_MUSIC,
            label = "Музыка",
            icon = getDrawable(R.drawable.ic_music_app) ?: applicationInfo.loadIcon(pm),
            intent = Intent(this, YandexMusicActivity::class.java),
            leanback = true,
            isVirtual = true,
            subtitle = "Яндекс Музыка · Spotify"
        )
        val radioEntry = AppEntry(
            pkg = PKG_RADIO,
            label = "Радио",
            icon = getDrawable(R.drawable.ic_radio_app) ?: applicationInfo.loadIcon(pm),
            intent = Intent(this, RadioActivity::class.java),
            leanback = true,
            isVirtual = true,
            subtitle = "Онлайн-радиостанции"
        )

        val savedOrder = getSavedAppOrder()
        val hiddenSet = getHiddenAppPackages()
        val visible = StationAppsPolicy.buildVisibleEntries(
            marketEntry = appsEntry,
            extraPinnedAfterMarket = listOf(ymEntry, radioEntry),
            installedEntries = baseEntries,
            savedOrder = savedOrder,
            hiddenPackages = hiddenSet,
            pkgOf = { it.pkg }
        )
        activeAppEntries = visible

        drawerTileViews.clear()
        screen1TileViews.clear()
        appsGrid.removeAllViews()
        if (::drawerAppsGrid.isInitialized) {
            drawerAppsGrid.removeAllViews()
        }

        val tileMargin = dp(5)
        val screenW = resources.displayMetrics.widthPixels - dp(52)
        val colW = maxOf(dp(124), (screenW / APP_GRID_COLUMNS) - tileMargin * 2)

        val stationGridW = ((screenW - dp(UiTokens.GAP)) * STATION_APPS_WEIGHT).toInt()
        val stationColW = maxOf(dp(110), (stationGridW / STATION_GRID_COLUMNS) - tileMargin * 2)
        for ((idx, app) in visible.withIndex()) {
            addAppTileToGrid(appsGrid, app, stationColW, tileMargin, screen1TileViews)
            if (idx < STATION_GRID_COLUMNS && idx < appsGrid.childCount) {
                val upId = if (idx < 2 && ::btnStationSettings.isInitialized) {
                    btnStationSettings.id
                } else if (::btnOtaUpdate.isInitialized) {
                    btnOtaUpdate.id
                } else {
                    View.NO_ID
                }
                if (upId != View.NO_ID) {
                    appsGrid.getChildAt(idx).nextFocusUpId = upId
                }
            }
            if (::drawerAppsGrid.isInitialized) {
                addAppTileToGrid(drawerAppsGrid, app, colW, tileMargin, drawerTileViews)
            }
        }

        if (::tvDrawerStatusPill.isInitialized) {
            tvDrawerStatusPill.text = when {
                reorderingPkg != null -> SpriteIcons.makeInlineText(
                    this,
                    listOf(
                        0 to "ПЕРЕМЕЩЕНИЕ · ",
                        R.drawable.ic_sp_arrow_left to "",
                        R.drawable.ic_sp_arrow_right to "",
                        R.drawable.ic_sp_arrow_up to "",
                        R.drawable.ic_sp_arrow_down to " сдвиг · OK готово"
                    ),
                    12
                )
                hiddenSet.isNotEmpty() -> "${visible.size} ${appsWord(visible.size)} · ${hiddenSet.size} скрыто"
                else -> "${visible.size} ${appsWord(visible.size)}"
            }
        }

        val arr = JSONArray()
        for (a in baseEntries) {
            arr.put(
                JSONObject()
                    .put("package", a.pkg)
                    .put("label", a.label)
                    .put("leanback", a.leanback)
            )
        }
        val appsJson = arr.toString()
        cachedAppsJson = appsJson
        postAsync("http://127.0.0.1:8080/api/apps/cache", appsJson)
    }


    private fun addAppTileToGrid(
        grid: GridLayout,
        app: AppEntry,
        colW: Int,
        tileMargin: Int,
        viewMap: MutableMap<String, View>
    ) {
        val isMoving = (reorderingPkg == app.pkg)

        // One calm glass style for every app (per-icon colour tints made the grid look patchy).
        val card = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            gravity = Gravity.CENTER
            setPadding(dp(10), dp(12), dp(10), dp(10))
            tag = app.pkg
            LiquidGlassKit.applyGlass(
                this,
                radiusDp = 18f,
                baseTint = if (isMoving) Color.argb(148, 30, 58, 96) else UiTokens.TILE_TINT,
                focusTint = UiTokens.TILE_FOCUS_TINT,
                normalStroke = if (isMoving) Color.parseColor("#93C5FD") else UiTokens.TILE_STROKE,
                focusStroke = UiTokens.FOCUS_STROKE,
                refractStrength = 0.9f
            )
            elevation = dp(if (isMoving) 8 else 4).toFloat()
            isFocusable = true
            isClickable = true
            layoutParams = GridLayout.LayoutParams().apply {
                width = colW
                height = dp(100)
                setMargins(tileMargin, tileMargin, tileMargin, tileMargin)
            }
        }
        val iv = ImageView(this).apply {
            setImageDrawable(app.icon)
            scaleType = ImageView.ScaleType.FIT_CENTER
            outlineProvider = object : ViewOutlineProvider() {
                override fun getOutline(view: View, outline: Outline) {
                    outline.setRoundRect(0, 0, view.width, view.height, dp(11).toFloat())
                }
            }
            clipToOutline = true
            layoutParams = LinearLayout.LayoutParams(dp(48), dp(48))
        }
        val tvName = TextView(this).apply {
            text = app.label
            setTextColor(UiTokens.TEXT_PRIMARY)
            textSize = 12f
            gravity = Gravity.CENTER
            typeface = Typeface.create("sans-serif-medium", Typeface.NORMAL)
            maxLines = 1
            ellipsize = TextUtils.TruncateAt.END
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT
            ).apply {
                topMargin = dp(8)
            }
        }
        card.addView(iv)
        card.addView(tvName)

        // Subtitles were clipped on 100dp tiles; keep only the reorder hint.
        if (isMoving) {
            val tvSub = TextView(this).apply {
                text = when {
                    isMoving -> SpriteIcons.makeInlineText(
                        this@MainActivity,
                        listOf(
                            R.drawable.ic_sp_arrow_left to "",
                            R.drawable.ic_sp_arrow_right to "",
                            R.drawable.ic_sp_arrow_up to "",
                            R.drawable.ic_sp_arrow_down to " сдвиг"
                        ),
                        11
                    )
                    else -> app.subtitle ?: ""
                }
                setTextColor(Color.parseColor(if (isMoving) "#93C5FD" else "#7DD3FC"))
                textSize = 9.5f
                gravity = Gravity.CENTER
                maxLines = 1
                ellipsize = TextUtils.TruncateAt.END
            }
            card.addView(tvSub)
        }

        card.setOnFocusChangeListener { v, hasFocus ->
            v.animate()
                .scaleX(if (hasFocus) 1.07f else 1f)
                .scaleY(if (hasFocus) 1.07f else 1f)
                .setDuration(120)
                .start()
        }
        card.setOnClickListener { launchApp(app, card) }
        card.setOnLongClickListener {
            if (!okLongPressFired && !appContextOpen && reorderingPkg == null) {
                showAnchoredAppMenu(app, card)
            }
            true
        }
        viewMap[app.pkg] = card
        grid.addView(card)
    }

    private fun launchApp(app: AppEntry, sourceView: View? = null) {
        if (app.pkg == PKG_OPENSTATION_APPS) {
            launchMarket(sourceView)
            return
        }
        if (app.pkg == PKG_YANDEX_MUSIC) {
            launchYandexMusic(sourceView)
            return
        }
        if (app.pkg == PKG_RADIO) {
            launchRadio(sourceView)
            return
        }
        launchWithGlassTransition(sourceView) {
            try {
                app.intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
                startActivity(app.intent)
                overridePendingTransition(android.R.anim.fade_in, android.R.anim.fade_out)
            } catch (t: Throwable) {
                Toast.makeText(this, "Не удалось запустить ${app.label}: ${t.message}", Toast.LENGTH_SHORT).show()
            }
        }
    }

    private fun launchPackageName(pkg: String) {
        if (pkg == PKG_OPENSTATION_APPS) {
            launchMarket()
            return
        }
        if (pkg == PKG_YANDEX_MUSIC) {
            launchYandexMusic()
            return
        }
        if (pkg == PKG_RADIO) {
            launchRadio()
            return
        }
        launchWithGlassTransition(null) {
            try {
                val i = packageManager.appLaunchIntent(pkg)
                if (i != null) {
                    i.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
                    startActivity(i)
                    overridePendingTransition(android.R.anim.fade_in, android.R.anim.fade_out)
                    return@launchWithGlassTransition
                }
            } catch (_: Throwable) {}
            Toast.makeText(this, "Пакет $pkg недоступен", Toast.LENGTH_SHORT).show()
        }
    }

    private fun openTvSoundSettings() {
        val intents = listOf(
            Intent(Settings.ACTION_SOUND_SETTINGS).setPackage("com.android.tv.settings"),
            Intent(Settings.ACTION_SOUND_SETTINGS),
            Intent(Settings.ACTION_SETTINGS).setPackage("com.android.tv.settings")
        )
        for (intent in intents) {
            try {
                startActivity(intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK))
                return
            } catch (_: android.content.ActivityNotFoundException) {
            } catch (_: SecurityException) {
            }
        }
        Toast.makeText(this, "Настройки звука недоступны", Toast.LENGTH_SHORT).show()
    }

    private fun openSettingsIntent(action: String, fallbackPkg: String) {
        try {
            startActivity(Intent(action).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK))
        } catch (_: Throwable) {
            launchPackageName(fallbackPkg)
        }
    }

    private fun openTvAccessories() {
        val intents = listOf(
            Intent("com.google.android.intent.action.CONNECT_INPUT"),
            Intent().setComponent(ComponentName("com.android.tv.settings", "com.android.tv.settings.accessories.AddAccessoryActivity")),
            Intent("android.bluetooth.devicepicker.action.LAUNCH"),
            Intent(Settings.ACTION_BLUETOOTH_SETTINGS),
            Intent().setComponent(ComponentName("com.android.tv.settings", "com.android.tv.settings.MainSettings"))
        )
        for (intent in intents) {
            try {
                intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
                startActivity(intent)
                return
            } catch (_: Throwable) {}
        }
        launchPackageName("com.android.tv.settings")
    }

    // -----------------------------------------------------------------------------------------
    // CLOCK, NETWORK & DAEMON TELEMETRY
    // -----------------------------------------------------------------------------------------
    private fun updateClock(force: Boolean = false) {
        val tz = TimeZone.getDefault()
        timeFmt.timeZone = tz
        shortDateFmt.timeZone = tz
        fullDateFmt.timeZone = tz
        clockDate.time = System.currentTimeMillis()
        if (::screensaverOverlay.isInitialized && screensaverOverlay.isOpen) {
            screensaverOverlay.updateClockAndWeather(timeFmt.format(clockDate), fullDateFmt.format(clockDate), null)
        }

        val style = LiveOrbState.clockStyle
        val timeStr = when (style) {
            "seconds" -> {
                val secFmt = SimpleDateFormat("HH:mm:ss", ruLocale).apply { timeZone = tz }
                secFmt.format(clockDate)
            }
            "binary" -> {
                val cal = java.util.Calendar.getInstance(tz)
                val h = cal.get(java.util.Calendar.HOUR_OF_DAY)
                val m = cal.get(java.util.Calendar.MINUTE)
                Integer.toBinaryString(h).padStart(5, '0') + " : " + Integer.toBinaryString(m).padStart(6, '0')
            }
            else -> timeFmt.format(clockDate)
        }

        val shortDate = shortDateFmt.format(clockDate).replaceFirstChar { it.uppercase() }
        val fullDate = fullDateFmt.format(clockDate).replaceFirstChar { it.uppercase() }

        if (force || timeStr != lastClockStr) {
            lastClockStr = timeStr
            tvTopClock.text = timeStr
            tvClock.text = timeStr

            when (style) {
                "minimal" -> {
                    tvClock.typeface = Typeface.create("sans-serif-thin", Typeface.NORMAL)
                    tvClock.setShadowLayer(0f, 0f, 0f, Color.TRANSPARENT)
                    tvClock.setTextColor(Color.parseColor("#E2E8F0"))
                }
                "bold" -> {
                    tvClock.typeface = Typeface.create("sans-serif-black", Typeface.BOLD)
                    tvClock.setShadowLayer(8f, 0f, 3f, Color.parseColor("#40000000"))
                    tvClock.setTextColor(Color.WHITE)
                }
                "neon" -> {
                    tvClock.typeface = Typeface.create("sans-serif-medium", Typeface.BOLD)
                    tvClock.setTextColor(Color.parseColor("#E0F2FE"))
                    tvClock.setShadowLayer(18f, 0f, 0f, Color.parseColor("#00D4FF"))
                }
                "retro" -> {
                    tvClock.typeface = Typeface.MONOSPACE
                    tvClock.setTextColor(Color.parseColor("#E2E8F0"))
                    tvClock.setShadowLayer(8f, 0f, 0f, Color.parseColor("#28FFFFFF"))
                }
                else -> {
                    tvClock.typeface = Typeface.create("sans-serif-light", Typeface.NORMAL)
                    tvClock.setTextColor(Color.WHITE)
                    tvClock.setShadowLayer(6f, 0f, 2f, Color.parseColor("#33000000"))
                }
            }
        }
        if (force || shortDate != lastShortDateStr) {
            lastShortDateStr = shortDate
            tvTopDate.text = shortDate
        }
        if (force || fullDate != lastFullDateStr) {
            lastFullDateStr = fullDate
            tvDate.text = fullDate
        }

        if (LiveOrbState.weatherValid) {
            val sign = if (LiveOrbState.weatherTemp > 0) "+" else ""
            val wRes = SpriteIcons.weatherDrawableRes(LiveOrbState.weatherCondition)
            SpriteIcons.setBadge(tvTopWeather, wRes, "$sign${LiveOrbState.weatherTemp}°", 16, 5)
            tvTopWeather.visibility = View.VISIBLE
        } else {
            tvTopWeather.visibility = View.GONE
        }
    }

    private fun detectLocalIp(force: Boolean = false): String {
        val nowMs = SystemClock.elapsedRealtime()
        if (!force && cachedLocalIp != "127.0.0.1" && (nowMs - lastIpDetectMs) < 5_000L) {
            return cachedLocalIp
        }
        val result = LocalNetworkAddress.find(this).ifEmpty { "127.0.0.1" }
        cachedLocalIp = result
        lastIpDetectMs = nowMs
        return result
    }

    private fun updateNetworkHeader(ipOverride: String? = null, force: Boolean = false) {
        val ip = ipOverride ?: detectLocalIp(force)
        val url = SetupAddress.webUrl(ip)
        val ipLine = if (url != null) {
            "$ip:8080"
        } else {
            "Подключите станцию к сети"
        }
        if (force || ipLine != lastIpLineStr) {
            lastIpLineStr = ipLine
            tvIpLine.text = ipLine
        }
        if (ip != lastQrIp) {
            lastQrIp = ip
            (ivQr.parent as? View)?.visibility = if (url == null) View.GONE else View.VISIBLE
            ivQr.setImageBitmap(if (url == null) null else QrGenerator.generateBitmap(url, 180))
        }
    }

    private fun pollDaemonStatus() {
        thread(isDaemon = true) {
            var conn: HttpURLConnection? = null
            try {
                conn = (URL("http://127.0.0.1:8080/api/status").openConnection() as HttpURLConnection).apply {
                    connectTimeout = 800
                    readTimeout = 800
                }
                val code = conn.responseCode
                if (code == 200) {
                    val txt = conn.inputStream.bufferedReader().use { it.readText() }
                    val root = JSONObject(txt)
                    StationCapabilities.syncFromDaemonOnce()
                    val cfg = root.optJSONObject("config")
                    val audio = root.optJSONObject("audio")
                    val ringCfg = cfg?.optJSONObject("ledRing")
                    val audioCfg = cfg?.optJSONObject("audio")
                    val ast = root.optJSONObject("assistant")
                    val astCfg = cfg?.optJSONObject("assistant")

                    fwVer = root.optString("firmwareVersion", fwVer).ifBlank { fwVer }
                    val postOtaPendingRaw = root.optBoolean("postOtaWizardPending", false)
                    val postOtaVer = root.optString("postOtaWizardVersion", "").trim()
                    val postOtaPending = OtaUiGuard.shouldLaunchUpdateComplete(postOtaPendingRaw, postOtaVer, fwVer)
                    if (postOtaPendingRaw && !postOtaPending && !stalePostOtaDismissedThisRun) {
                        stalePostOtaDismissedThisRun = true
                        postAsync("http://127.0.0.1:8080/api/setup/dismiss_ota_wizard", "{}")
                    }
                    val postOtaNotes = root.optString("postOtaChangelog", "").trim()
                    ringMode = ringCfg?.optString("mode", ringMode) ?: ringMode
                    micMuted = audioCfg?.optBoolean("micMuted", micMuted) ?: micMuted
                    outputRoute = audioCfg?.optString("outputRoute", outputRoute) ?: outputRoute
                    eqPreset = audioCfg?.optString("eqPreset", eqPreset) ?: eqPreset
                    val eqBandsJson = audioCfg?.optJSONArray("eqBands") ?: audio?.optJSONArray("eqBands")
                    val eqBassBoost: Int? = when {
                        audioCfg?.has("bassBoost") == true -> audioCfg.optInt("bassBoost")
                        audio?.has("bassBoost") == true -> audio.optInt("bassBoost")
                        else -> null
                    }
                    volumePct = audio?.optInt("volumePercent", volumePct) ?: volumePct
                    assistantState = ast?.optString("state", "idle") ?: "idle"
                    assistantEnabled = astCfg?.optBoolean("enabled", true) ?: true
                    val pName = (astCfg?.optString("name", "") ?: "").trim().ifEmpty { "Алиса" }
                    val pProvider = AssistantPersonalities.providerOf(astCfg)
                    val pVoiceKey = AssistantPersonalities.voiceKey(pProvider)
                    val pVoice = (astCfg?.optString(pVoiceKey, "") ?: "").trim().ifEmpty {
                        if (AssistantPersonalities.isOpenAi(pProvider)) "marin" else "Aoede"
                    }
                    val pPrompt = astCfg?.optString("systemPrompt", "") ?: ""
                    val pVoiceOptions = AssistantPersonalities.voicesFromStatus(ast)
                    val pVoiceGender = ast?.optString("voiceGender", "") ?: ""
                    assistantProviderState = pProvider
                    assistantNameState = pName
                    assistantVoiceOptions = pVoiceOptions
                    assistantWakePhraseState = astCfg?.optString("wakePhrase", "alisa") ?: "alisa"
                    val availArr = ast?.optJSONObject("wakeWord")?.optJSONArray("availablePhrases")
                    val availSet = LinkedHashSet<String>()
                    if (availArr != null) {
                        for (i in 0 until availArr.length()) {
                            val ph = availArr.optString(i, "").trim().lowercase()
                            if (ph.isNotEmpty()) availSet.add(ph)
                        }
                    }
                    assistantWakeAvailablePhrases = availSet
                    assistantVoiceState = pVoice
                    assistantVoiceGenderState = pVoiceOptions.firstOrNull { it.id == pVoice }?.gender ?: pVoiceGender
                    assistantPromptState = pPrompt
                    astEchoGuardState = astCfg?.optBoolean("echoGuard", true) ?: true
                    astVoiceBargeInMode = astCfg?.optString("voiceBargeInMode", "")
                        ?.takeIf { it in listOf("commands", "full", "off") }
                        ?: if (astCfg?.optBoolean("voiceBargeIn", true) == false) "off" else "commands"
                    val inpCfg = cfg?.optJSONObject("input")
                    if (inpCfg != null) {
                        remoteShortState = inpCfg.optString("remoteShort", "assistant").ifBlank { "assistant" }
                        remoteDoubleState = inpCfg.optString("remoteDouble", "play_pause").ifBlank { "play_pause" }
                        remoteLongState = inpCfg.optString("remoteLong", "next").ifBlank { "next" }
                        remoteLeftLongState = inpCfg.optString("remoteLeftLong", "prev").ifBlank { "prev" }
                        remoteRightLongState = inpCfg.optString("remoteRightLong", "next").ifBlank { "next" }
                        remoteBackLongState = inpCfg.optString("remoteBackLong", "stop_alarm").ifBlank { "stop_alarm" }
                        remotePlayDoubleState = inpCfg.optString("remotePlayDouble", "next").ifBlank { "next" }
                    }
                    LiveOrbState.updateAssistantProvider(pProvider)
                    LiveOrbState.updateAssistantPersona(pName, pVoice, assistantVoiceGenderState)

                    val timersArr = root.optJSONArray("timers")
                    val alarmsArr = root.optJSONArray("alarms")
                    val ringingObj = root.optJSONObject("ringingAlarm")
                    val fetchedNowMs = SystemClock.elapsedRealtime()
                    lastTimersJson = timersArr
                    lastAlarmsJson = alarmsArr
                    lastRingingAlarmJson = ringingObj
                    lastTimersFetchedMs = fetchedNowMs

                    val setupDone = cfg?.optBoolean("setupCompleted", false) ?: false
                    val wasOffline = !daemonOnline
                    daemonOnline = true
                    if (wasOffline && cachedAppsJson.isNotEmpty()) {
                        httpPostJson("http://127.0.0.1:8080/api/apps/cache", cachedAppsJson)
                    }
                    val daemonMusic = root.optJSONObject("music")
                    val daemonOta = root.optJSONObject("ota")
                    val miscRepairObj = root.optJSONObject("miscRepair")
                    val screenVisStyle = cfg?.optJSONObject("ledScreen")?.optString("visualizerStyle", "") ?: ""
                    if (screenVisStyle.isNotEmpty() && visualizerStyles.any { it.first == screenVisStyle }) {
                        LiveOrbState.updateStyles(null, screenVisStyle, null)
                    }
                    val btObj = root.optJSONObject("bluetooth")
                    if (btObj != null) {
                        btEnabledState = btObj.optBoolean("enabled", false)
                        btDiscoverableState = btObj.optBoolean("discoverable", false)
                    }
                    val lw = root.optJSONObject("lastWeather")
                    if (lw != null && !LiveOrbState.weatherValid) {
                        val lwTemp = lw.optInt("tempC", Int.MIN_VALUE)
                        if (lwTemp != Int.MIN_VALUE) {
                            LiveOrbState.updateWeather(
                                true,
                                lwTemp,
                                lw.optString("condition", "clear"),
                                lw.optString("conditionText", ""),
                                lw.optString("city", "")
                            )
                        }
                    }

                    // Fallback reconciliation if UDP packet missed or first open after boot
                    if (ast != null) {
                        val nowElapsed = SystemClock.elapsedRealtime()
                        val staleOrb = (LiveOrbState.lastActiveAtMs == 0L && LiveOrbState.lastReplyAtMs == 0L) ||
                            (assistantState == "idle" && LiveOrbState.assistantState != "idle" &&
                                (nowElapsed - LiveOrbState.lastActiveAtMs) > 3000L)
                        if (staleOrb) {
                            LiveOrbState.updateAssistantEvent(
                                state = assistantState,
                                liveUser = ast.optString("liveUserText", ""),
                                liveModel = ast.optString("liveModelText", ""),
                                lastModel = ast.optString("lastModelText", ""),
                                error = ast.optString("lastError", "")
                            )
                        }
                    }

                    val ip = detectLocalIp()
                    val statusStr = if (micMuted) {
                        "Громкость $volumePct% · Мик выкл"
                    } else {
                        "Громкость $volumePct%"
                    }
                    val astTxt = if (assistantState != "idle") {
                        "${LiveOrbState.effectiveName()} ${LiveOrbState.activeWord()}"
                    } else {
                        "${LiveOrbState.effectiveName()} ${LiveOrbState.readyWord()}"
                    }
                    val telStr = "$astTxt · v$fwVer"
                    val statusKey = "1:$statusStr"
                    val telKey = "1:$telStr"

                    handler.post {
                        updateNetworkHeader(ip)
                        renderOrbAssistantUi()
                        syncServiceChips()
                        timersScreenRef?.update(lastTimersJson, lastTimersFetchedMs, lastAlarmsJson, lastRingingAlarmJson)
                        if (statusKey != lastStatusLineText) {
                            lastStatusLineText = statusKey
                            SpriteIcons.setBadge(tvStatusLine, R.drawable.ic_sp_dot_ok, statusStr, 10, 5)
                        }
                        if (telKey != lastTelemetryText) {
                            lastTelemetryText = telKey
                            SpriteIcons.setBadge(tvStationTelemetry, R.drawable.ic_sp_dot_ok, telStr, 10, 5)
                        }
                        val svcSnap = StationAudioService.instance?.activeMusicSnapshot()
                        if (svcSnap != null) {
                            if (svcSnap.seq != latestMusicSnap.seq ||
                                svcSnap.playing != latestMusicSnap.playing ||
                                svcSnap.sourceType != latestMusicSnap.sourceType ||
                                svcSnap.currentTrack?.id != latestMusicSnap.currentTrack?.id
                            ) {
                                renderMusicSnapshot(svcSnap)
                            }
                        } else if (daemonMusic != null && daemonMusic.optLong("seq", 0L) > 0L) {
                            renderMusicSnapshot(YmPlayerSnapshot.fromJson(daemonMusic))
                        }
                        applyOtaUi(daemonOta)
                        miscRepairHelper.handleDaemonState(miscRepairObj)
                        syncPills()
                        if (::eqWidgetController.isInitialized) {
                            eqWidgetController.syncFromDaemon(eqPreset, eqBandsJson, eqBassBoost)
                        }
                        syncHomeWidgetsUi()

                        val prevSetupDone = setupCompletedState
                        if (prevSetupDone == true && !setupDone) {
                            getSharedPreferences(SetupWizardActivity.PREFS_NAME, MODE_PRIVATE)
                                .edit()
                                .remove(SetupWizardActivity.KEY_WIZARD_DISMISSED_VER)
                                .apply()
                            wizardAutoOpenedThisRun = false
                        }
                        setupCompletedState = setupDone
                        if (!wizardAutoOpenedThisRun) {
                            if (postOtaPending) {
                                wizardAutoOpenedThisRun = true
                                startActivity(Intent(this, UpdateCompleteActivity::class.java).apply {
                                    putExtra("version", postOtaVer)
                                    putExtra("changelog", postOtaNotes)
                                    putExtra("announce", assistantEnabled && assistantState == "idle" &&
                                        astCfg?.optBoolean(AssistantPersonalities.keySetField(pProvider), false) == true &&
                                        daemonMusic?.optBoolean("playing", false) != true)
                                })
                            } else if (!setupDone) {
                                val prefs = getSharedPreferences(SetupWizardActivity.PREFS_NAME, MODE_PRIVATE)
                                val dismissedVer = prefs.getInt(SetupWizardActivity.KEY_WIZARD_DISMISSED_VER, 0)
                                if (dismissedVer < SetupWizardActivity.CURRENT_WIZARD_VER) {
                                    wizardAutoOpenedThisRun = true
                                    openSetupWizard(manual = false)
                                }
                            }
                        }
                    }
                } else {
                    markDaemonOffline()
                }
            } catch (_: Throwable) {
                markDaemonOffline()
            } finally {
                try { conn?.disconnect() } catch (_: Throwable) {}
            }
        }
    }

    private fun markDaemonOffline() {
        daemonOnline = false
        handler.post {
            val s = "Подключение..."
            val sKey = "0:$s"
            if (sKey != lastStatusLineText) {
                lastStatusLineText = sKey
                SpriteIcons.setBadge(tvStatusLine, R.drawable.ic_sp_dot_idle, s, 10, 5)
            }
            val t = "Ожидание системы..."
            val tKey = "0:$t"
            if (tKey != lastTelemetryText) {
                lastTelemetryText = tKey
                SpriteIcons.setBadge(tvStationTelemetry, R.drawable.ic_sp_dot_idle, t, 10, 5)
            }
            syncPills()
        }
    }

    private fun syncPills(forceViews: Boolean = false) {
        if (currentPage == 2 || forceViews) {
            val curVis = LiveOrbState.visualizerStyle
            val pillsKey = "$ringMode|$micMuted|$outputRoute|$eqPreset|$curVis"
            if (forceViews || pillsKey != lastPillsKey) {
                lastPillsKey = pillsKey
                val ringLabel = when (ringMode) {
                    "rainbow" -> "Радуга"
                    "solid" -> "Свет"
                    "breathe" -> "Дыхание"
                    "spinner" -> "Круг"
                    "spectrum", "music" -> "Спектр"
                    "off" -> "Выкл"
                    else -> ringMode
                }
                tileRing.label.text = ringLabel
                tileMute.label.text = if (micMuted) "Выключен" else "Включён"
                if (lastRenderedMicMuted != micMuted) {
                    lastRenderedMicMuted = micMuted
                    tileMute.icon.setImageResource(if (micMuted) R.drawable.ic_hw_mic_off else R.drawable.ic_hw_mic_on)
                }
                tileMute.root.isSelected = micMuted

                tileRoute.label.text = when (outputRoute) {
                    "speakers" -> "Колонка"
                    "headphones" -> "Наушники"
                    "hdmi" -> "HDMI"
                    "both" -> "Вместе"
                    else -> "Авто"
                }
                tileEq.label.text = when (eqPreset) {
                    "bass_boost" -> "Бас+"
                    "vocal" -> "Вокал"
                    "night" -> "Ночь"
                    "rock" -> "Рок"
                    "electronic" -> "Клуб"
                    "flat" -> "Обычный"
                    "custom" -> "Кастом"
                    else -> "Баланс"
                }
                tileVis.label.text = visualizerLabel(LiveOrbState.visualizerStyle)
            }

        }
        renderOrbAssistantUi()
    }

    // -----------------------------------------------------------------------------------------
    // MUSIC SNAPSHOT SYNC
    // -----------------------------------------------------------------------------------------
    private fun refreshMusicSnapshotFromService() {
        val svc = StationAudioService.instance
        if (svc != null) {
            renderMusicSnapshot(svc.activeMusicSnapshot())
        } else {
            handler.postDelayed({
                StationAudioService.instance?.let { renderMusicSnapshot(it.activeMusicSnapshot()) }
            }, 350L)
        }
    }

    private fun setHomeCoverArt(bmp: android.graphics.Bitmap?) {
        homeCoverBitmap = bmp
        // Ambient page wash: a 16px copy of the cover stretched with filtering reads as a soft blur.
        val wash = try {
            bmp?.let { android.graphics.Bitmap.createScaledBitmap(it, 16, 16, true) }
        } catch (_: Throwable) { null }
        ivMusicBackdrop.setImageBitmap(wash)
        ivMusicBackdrop.animate().alpha(if (wash != null) ambientWashAlpha(wash) else 0f).setDuration(450).start()
        // Real covers float with a shadow; the transparent placeholder emblem must not cast a square one.
        (ivHomeCover.parent as? View)?.elevation = if (bmp != null) dp(18).toFloat() else 0f
        if (bmp != null) {
            ivHomeCover.scaleType = ImageView.ScaleType.CENTER_CROP
            ivHomeCover.background = GradientDrawable().apply {
                setColor(Color.parseColor("#111927"))
                cornerRadius = dp(22).toFloat()
            }
            ivHomeCover.setImageBitmap(bmp)
            viewHomeCoverBorder.visibility = View.VISIBLE
        } else {
            val radio = latestMusicSnap.sourceType == "radio"
            ivHomeCover.scaleType = if (radio) ImageView.ScaleType.FIT_CENTER else ImageView.ScaleType.FIT_XY
            ivHomeCover.background = null
            ivHomeCover.setImageResource(if (radio) R.drawable.ic_radio_app else R.drawable.cover_placeholder)
            viewHomeCoverBorder.visibility = View.GONE
        }
        if (::screensaverOverlay.isInitialized && screensaverOverlay.isOpen) {
            screensaverOverlay.updateMusic(latestMusicSnap, bmp)
        }
    }

    /**
     * Bright covers washed the page out (white title on near-white); keep the effective
     * brightness of the wash roughly constant whatever the artwork.
     */
    private fun ambientWashAlpha(wash: android.graphics.Bitmap): Float {
        var sum = 0.0
        var n = 0
        for (y in 0 until wash.height) for (x in 0 until wash.width) {
            val c = wash.getPixel(x, y)
            sum += (0.2126 * Color.red(c) + 0.7152 * Color.green(c) + 0.0722 * Color.blue(c)) / 255.0
            n++
        }
        val luma = if (n > 0) (sum / n).toFloat() else 0.5f
        return (0.24f / luma.coerceAtLeast(0.05f)).coerceIn(0.3f, 0.9f)
    }

    private fun updateMusicArtwork(track: YmTrack?) {
        if (isFinishing || isDestroyed) return
        val url = track?.coverUrl(400).orEmpty()
        if (url != lastHomeCoverUrl) {
            lastHomeCoverUrl = url
            homeCoverGeneration++
            homeCoverExecutor.queue.clear()
            homeCoverLoading = false
            homeCoverRetryAfterMs = 0L
            setHomeCoverArt(null)
        }
        if (url.isEmpty() || homeCoverBitmap != null || homeCoverLoading ||
            SystemClock.elapsedRealtime() < homeCoverRetryAfterMs) return
        val api = StationAudioService.instance?.musicPlayer?.api ?: homeArtworkApi
        val generation = homeCoverGeneration
        homeCoverLoading = true
        homeCoverExecutor.execute {
            val bmp = api.loadCoverBitmap(url, 400)
            handler.post {
                if (isFinishing || isDestroyed || generation != homeCoverGeneration) return@post
                homeCoverLoading = false
                if (bmp != null) setHomeCoverArt(bmp)
                else {
                    homeCoverRetryAfterMs = SystemClock.elapsedRealtime() + 15_000L
                    handler.postDelayed({
                        if (!isFinishing && !isDestroyed && generation == homeCoverGeneration)
                            updateMusicArtwork(latestMusicSnap.currentTrack)
                    }, 15_100L)
                }
            }
        }
    }

    private fun renderMusicSnapshot(snap: YmPlayerSnapshot, forceViews: Boolean = false) {
        latestMusicSnap = snap
        updateMusicArtwork(snap.currentTrack)
        if (::screensaverOverlay.isInitialized && screensaverOverlay.isOpen) {
            screensaverOverlay.updateMusic(snap, (ivHomeCover.drawable as? android.graphics.drawable.BitmapDrawable)?.bitmap)
        }
        LiveOrbState.musicPlaying = snap.playing

        val tr = snap.currentTrack
        val chipText = if (tr != null) "${tr.artists} — ${tr.title}" else ""
        val dockKey = if (tr != null) "${if (snap.playing) 1 else 0}:$chipText" else ""
        if (dockKey != lastDockMusicStr) {
            lastDockMusicStr = dockKey
            if (tr != null) {
                SpriteIcons.setBadge(tvDockMusic, if (snap.playing) R.drawable.ic_sp_note else R.drawable.ic_pause, chipText, 13, 6)
                tvDockMusic.visibility = View.VISIBLE
            } else {
                tvDockMusic.text = ""
                tvDockMusic.visibility = View.GONE
            }
        }

        if (currentPage == 1 || forceViews) {
            if (homeCoverBitmap == null) {
                val radio = snap.sourceType == "radio"
                ivHomeCover.scaleType = if (radio) ImageView.ScaleType.FIT_CENTER else ImageView.ScaleType.FIT_XY
                ivHomeCover.setImageResource(if (radio) R.drawable.ic_radio_app else R.drawable.cover_placeholder)
            }
            tvHomeSourceBadge.text = snap.sourceLabel.uppercase(Locale.getDefault())

            tvHomeCodecBadge.visibility = View.GONE

            val err = snap.lastError
            val errClean = err.removePrefix("AUTH_REQUIRED:").trim()
            when {
                err.isNotBlank() -> {
                    SpriteIcons.setBadge(tvHomeAuthBadge, R.drawable.ic_sp_warn, errClean, 13, 5)
                    tvHomeAuthBadge.setTextColor(Color.parseColor("#FCA5A5"))
                }
                snap.buffering -> {
                    SpriteIcons.setBadge(tvHomeAuthBadge, 0, "Загрузка потока...")
                    tvHomeAuthBadge.setTextColor(Color.parseColor("#CBD5E1"))
                }
                snap.sourceType == "radio" -> {
                    val liveLbl = if (snap.playing) "РАДИО · В ЭФИРЕ" else "РАДИО · ПАУЗА"
                    SpriteIcons.setBadge(tvHomeAuthBadge, R.drawable.ic_sp_dot_ok, liveLbl, 10, 5)
                    tvHomeAuthBadge.setTextColor(Color.parseColor("#7DD3FC"))
                }
                snap.account.loggedIn -> {
                    val nm = snap.account.login.ifBlank { snap.account.fullName.ifBlank { "OK" } }
                    val plus = if (snap.account.hasPlus) " · Плюс" else ""
                    SpriteIcons.setBadge(tvHomeAuthBadge, R.drawable.ic_sp_dot_ok, "$nm$plus", 10, 5)
                    tvHomeAuthBadge.setTextColor(Color.parseColor("#86EFAC"))
                }
                else -> {
                    SpriteIcons.setBadge(tvHomeAuthBadge, 0, "Нужен вход · нажмите «Плеер»")
                    tvHomeAuthBadge.setTextColor(Color.parseColor("#94A3B8"))
                }
            }

            // Progress and timer only make sense with a track; keep their space so the card doesn't jump.
            val progressVis = if (tr != null) View.VISIBLE else View.INVISIBLE
            pbHomeTrack.visibility = progressVis
            tvHomeTrackTime.visibility = progressVis

            if (tr != null) {
                tvHomeTrackTitle.text = tr.title
                tvHomeTrackArtist.text = if (tr.album.isNotBlank()) "${tr.artists}  ·  ${tr.album}" else tr.artists
                if (snap.sourceType == "radio") {
                    pbHomeTrack.progress = if (snap.playing) 1000 else 0
                    tvHomeTrackTime.text = if (snap.codecLabel.isNotBlank()) {
                        "ПРЯМОЙ ЭФИР · ${snap.codecLabel}"
                    } else {
                        "ПРЯМОЙ ЭФИР"
                    }
                } else {
                    val dur = maxOf(snap.durationMs, tr.durationMs)
                    val pos = snap.positionMs.coerceAtLeast(0L)
                    pbHomeTrack.progress = if (dur > 0L) ((pos * 1000L) / dur).toInt().coerceIn(0, 1000) else 0
                    tvHomeTrackTime.text = "${formatTimeMs(pos)} / ${formatTimeMs(dur)}"
                }

                if (forceViews || lastTrackLiked != tr.liked) {
                    lastTrackLiked = tr.liked
                    btnHomeLike.icon.setImageDrawable(
                        getDrawable(if (tr.liked) R.drawable.ic_heart_filled else R.drawable.ic_heart_outline)
                    )
                }

            } else {
                tvHomeTrackTitle.text = "Моя волна — поток музыки"
                tvHomeTrackArtist.text = "Скажите «${LiveOrbState.effectiveName()}, включи музыку» или жмите «Моя волна»"
                pbHomeTrack.progress = 0
                tvHomeTrackTime.text = "00:00 / 00:00"
                if (forceViews || lastTrackLiked != false) {
                    lastTrackLiked = false
                    btnHomeLike.icon.setImageDrawable(getDrawable(R.drawable.ic_heart_outline))
                }
            }

            val ppKey = "${snap.buffering}|${snap.playing}"
            if (forceViews || ppKey != lastPlayPauseIconKey) {
                lastPlayPauseIconKey = ppKey
                val ppIcon = getDrawable(
                    when {
                        snap.buffering -> R.drawable.ic_refresh
                        snap.playing -> R.drawable.ic_pause
                        else -> R.drawable.ic_play
                    }
                )?.mutate()?.apply {
                    setTint(Color.WHITE)
                }
                btnHomePlayPause.icon.setImageDrawable(ppIcon)
            }
            btnHomeShuffle.root.visibility = if (snap.sourceType == "radio") View.GONE else View.VISIBLE
            if (forceViews || lastTrackShuffle != snap.shuffle) {
                lastTrackShuffle = snap.shuffle
                btnHomeShuffle.root.isSelected = snap.shuffle
                val shIcon = getDrawable(R.drawable.ic_shuffle)?.mutate()?.apply {
                    setTint(Color.parseColor(if (snap.shuffle) "#38BDF8" else "#CBD5E1"))
                }
                btnHomeShuffle.icon.setImageDrawable(shIcon)
            }
        }
    }

    private fun formatTimeMs(ms: Long): String {
        val secTotal = (ms / 1000L).coerceAtLeast(0L)
        val m = secTotal / 60L
        val s = secTotal % 60L
        return String.format(Locale.US, "%02d:%02d", m, s)
    }

    private fun sendMusicServiceCmd(cmd: String, extraAction: String = "") {
        val p = StationAudioService.instance?.musicPlayer
        if (p != null) {
            when (cmd) {
                "play_my_wave" -> p.playMyWave("any", "", openUiOnAuthNeeded = true)
                "action" -> sendMusicAction(extraAction)
            }
            return
        }
        try {
            startForegroundService(Intent(this, StationAudioService::class.java).apply {
                action = StationAudioService.ACTION_MUSIC_CMD
                putExtra("cmd", cmd)
                if (extraAction.isNotEmpty()) putExtra("action", extraAction)
            })
        } catch (t: Throwable) {
            Toast.makeText(this, "Ошибка музыки: ${t.message}", Toast.LENGTH_SHORT).show()
        }
    }

    private fun sendMusicAction(action: String) {
        val svc = StationAudioService.instance
        if (svc != null) {
            svc.dispatchMusicAction(action)
            return
        }
        sendMusicServiceCmd("action", action)
    }

    private fun launchRadio(sourceView: View? = null) {
        launchWithGlassTransition(sourceView) {
            try {
                val i = Intent(this, RadioActivity::class.java).apply {
                    addFlags(Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_SINGLE_TOP)
                }
                startActivity(i)
                overridePendingTransition(android.R.anim.fade_in, android.R.anim.fade_out)
            } catch (t: Throwable) {
                Toast.makeText(this, "Не удалось открыть Радио: ${t.message}", Toast.LENGTH_SHORT).show()
            }
        }
    }

    private fun launchYandexMusic(sourceView: View? = null) {
        launchWithGlassTransition(sourceView) {
            try {
                val i = Intent(this, YandexMusicActivity::class.java).apply {
                    addFlags(Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_SINGLE_TOP)
                }
                startActivity(i)
                overridePendingTransition(android.R.anim.fade_in, android.R.anim.fade_out)
            } catch (t: Throwable) {
                Toast.makeText(this, "Не удалось открыть Яндекс Музыку: ${t.message}", Toast.LENGTH_SHORT).show()
            }
        }
    }

    private fun launchMarket(sourceView: View? = null) {
        launchWithGlassTransition(sourceView) {
            try {
                val i = Intent(this, MarketActivity::class.java).apply {
                    addFlags(Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_SINGLE_TOP)
                }
                startActivity(i)
                overridePendingTransition(android.R.anim.fade_in, android.R.anim.fade_out)
            } catch (t: Throwable) {
                Toast.makeText(this, "Не удалось открыть Маркет приложений: ${t.message}", Toast.LENGTH_SHORT).show()
            }
        }
    }

    private val otaDialogPollRunnable = object : Runnable {
        override fun run() {
            if (otaDialog?.isShowing != true) return
            thread(isDaemon = true) {
                try {
                    val conn = (URL("http://127.0.0.1:8080/api/ota/status").openConnection() as HttpURLConnection).apply {
                        connectTimeout = 900
                        readTimeout = 1200
                    }
                    if (conn.responseCode == 200) {
                        val txt = conn.inputStream.bufferedReader().use { it.readText() }
                        val o = JSONObject(txt)
                        handler.post { applyOtaUi(o) }
                    }
                    conn.disconnect()
                } catch (_: Throwable) {}
            }
            handler.postDelayed(this, 1000L)
        }
    }

    private fun applyOtaUi(ota: JSONObject?) {
        if (ota != null) otaLatestJson = ota
        val cur = ota ?: otaLatestJson ?: return
        val avail = cur.optBoolean("updateAvailable", false)
        val busy = cur.optBoolean("busy", false)
        val otaState = cur.optString("state")
        if (otaState in setOf("downloading", "verifying", "installing", "restarting") && !isFinishing) {
            try {
                otaDialog?.dismiss()
                startActivity(Intent(this, OtaProgressActivity::class.java).apply {
                    putExtra("targetVersion", cur.optString("latestVersion", ""))
                    addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP)
                })
            } catch (_: Exception) {}
        }
        val latestVer = cur.optString("latestVersion", "")
        val pct = cur.optInt("progressPct", 0)
        val key = "$avail|$busy|$latestVer|${if (busy) pct else -1}"
        if (key != lastOtaBtnKey && ::btnOtaUpdate.isInitialized) {
            lastOtaBtnKey = key
            when {
                busy -> {
                    SpriteIcons.setBadge(btnOtaUpdate, R.drawable.ic_sp_hourglass, "$pct%", 13, 5)
                    btnOtaUpdate.setBackgroundResource(R.drawable.bg_pill)
                    btnOtaUpdate.setTextColor(Color.parseColor("#38BDF8"))
                }
                avail -> {
                    SpriteIcons.setBadge(btnOtaUpdate, R.drawable.ic_sp_download, if (latestVer.isNotBlank()) "v$latestVer" else "Обновить", 13, 5)
                    btnOtaUpdate.setBackgroundResource(R.drawable.bg_pill_gold)
                    btnOtaUpdate.setTextColor(Color.parseColor("#0B0F17"))
                }
                else -> {
                    SpriteIcons.setBadge(btnOtaUpdate, R.drawable.ic_sp_download, "OTA", 13, 5)
                    btnOtaUpdate.setBackgroundResource(R.drawable.bg_pill)
                    btnOtaUpdate.setTextColor(Color.parseColor("#E2E8F0"))
                }
            }
        }
        refreshOtaDialogViews()
    }

    private fun refreshOtaDialogViews() {
        val dlg = otaDialog ?: return
        if (!dlg.isShowing) return
        val o = otaLatestJson
        val tv = otaDialogStatusTv
        val clTv = otaDialogChangelogTv
        val instBtn = otaDialogInstallBtn
        if (o == null) {
            tv?.text = "Проверка обновлений..."
            clTv?.visibility = View.GONE
            instBtn?.isEnabled = false
            return
        }
        val instVer = o.optString("installedVersion", BuildConfig.VERSION_NAME)
        val latVer = o.optString("latestVersion", "")
        val repo = o.optString("repo", "Olegu621/OPENSTATION")
        val st = o.optString("state", "idle")
        val busy = o.optBoolean("busy", false)
        val avail = o.optBoolean("updateAvailable", false)
        val pct = o.optInt("progressPct", 0)
        val ptxt = o.optString("progressText", "")
        val err = o.optString("error", "")
        val lastErr = o.optString("lastError", "")
        val effectiveErr = err.ifBlank { lastErr }
        val launcherDaemonMismatch = OtaUiGuard.isVersionMismatch(BuildConfig.VERSION_NAME, instVer)
        val chArr = o.optJSONArray("changedComponents")
        val comps = buildString {
            if (chArr != null && chArr.length() > 0) {
                for (i in 0 until chArr.length()) {
                    if (i > 0) append(", ")
                    val comp = when (val rawC = chArr.optString(i)) {
                        "daemon" -> "система"
                        "launcher" -> "ТВ-экран"
                        "ime" -> "клавиатура"
                        "bootanimation" -> "заставка"
                        else -> rawC
                    }
                    append(comp)
                }
            }
        }
        val sb = android.text.SpannableStringBuilder()
        sb.append("Установлена версия: v").append(instVer).append('\n')
        if (launcherDaemonMismatch) {
            sb.append("⚠ ТВ-лаунчер v").append(BuildConfig.VERSION_NAME)
                .append(" отличается от службы v").append(instVer).append(" — требуется обновление\n")
        }
        if (latVer.isNotBlank()) {
            sb.append("Доступно на GitHub (").append(repo).append("): v").append(latVer)
            if (comps.isNotBlank()) sb.append(" — ").append(comps)
            sb.append('\n')
        }
        sb.append('\n')
        when {
            st == "error" -> sb.append(SpriteIcons.makeInlineText(this, listOf(R.drawable.ic_sp_cross to " Ошибка: ${effectiveErr.ifBlank { ptxt }}"), 14))
            busy -> sb.append(SpriteIcons.makeInlineText(this, listOf(R.drawable.ic_sp_hourglass to " $pct% — $ptxt"), 14))
            avail -> sb.append(SpriteIcons.makeInlineText(this, listOf(R.drawable.ic_sp_sparkle to " Доступно обновление! Ваши настройки, ключи и аккаунт сохранятся."), 14))
            st == "up_to_date" -> sb.append(SpriteIcons.makeInlineText(this, listOf(R.drawable.ic_sp_check to " ${ptxt.ifBlank { "Установлена актуальная версия" }}"), 14))
            else -> sb.append("Нажмите «Проверить обновления» для поиска новой версии.")
        }
        tv?.text = sb
        val cl = o.optString("changelog", "")
        if (cl.isNotBlank()) {
            clTv?.visibility = View.VISIBLE
            clTv?.text = "Что нового:\n$cl"
        } else {
            clTv?.visibility = View.GONE
        }
        instBtn?.isEnabled = !busy && (avail || st == "up_to_date" || launcherDaemonMismatch || (st == "error" && latVer.isNotBlank()))
        instBtn?.text = when {
            busy -> "Обновление ($pct%)..."
            avail && latVer.isNotBlank() -> "Установить v$latVer"
            launcherDaemonMismatch -> "Восстановить / переустановить"
            else -> "Переустановить с GitHub"
        }
    }

    private fun openOtaDialog() {
        try { otaDialog?.dismiss() } catch (_: Throwable) {}
        val body = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(22), dp(16), dp(22), dp(8))
        }
        val statusTv = TextView(this).apply {
            setTextColor(Color.parseColor("#E2E8F0"))
            textSize = 13.5f
            setLineSpacing(dp(3).toFloat(), 1.0f)
        }
        val changelogTv = TextView(this).apply {
            setTextColor(Color.parseColor("#93C5FD"))
            textSize = 12.5f
            setPadding(0, dp(10), 0, 0)
            visibility = View.GONE
        }
        body.addView(statusTv)
        body.addView(changelogTv)
        otaDialogStatusTv = statusTv
        otaDialogChangelogTv = changelogTv

        val dlg = AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle("Обновление прошивки")
            .setIcon(R.drawable.ic_sp_cloud)
            .setView(body)
            .setPositiveButton("Установить обновление", null)
            .setNeutralButton("Проверить обновления", null)
            .setNegativeButton("Закрыть") { d, _ -> d.dismiss() }
            .create()
        dlg.setOnDismissListener {
            handler.removeCallbacks(otaDialogPollRunnable)
            if (otaDialog === dlg) {
                otaDialog = null
                otaDialogStatusTv = null
                otaDialogChangelogTv = null
                otaDialogInstallBtn = null
            }
        }
        otaDialog = dlg
        dlg.show()

        val posBtn = dlg.getButton(AlertDialog.BUTTON_POSITIVE)
        val neuBtn = dlg.getButton(AlertDialog.BUTTON_NEUTRAL)
        otaDialogInstallBtn = posBtn
        posBtn?.setOnClickListener {
            val cur = otaLatestJson
            val force = !(cur?.optBoolean("updateAvailable", false) ?: false)
            posBtn.isEnabled = false
            postAsync("http://127.0.0.1:8080/api/ota/install", JSONObject().put("force", force).toString())
            Toast.makeText(this, "Запуск OTA с GitHub...", Toast.LENGTH_SHORT).show()
            handler.removeCallbacks(otaDialogPollRunnable)
            handler.postDelayed(otaDialogPollRunnable, 350L)
        }
        neuBtn?.setOnClickListener {
            postAsync("http://127.0.0.1:8080/api/ota/check", "{}")
            Toast.makeText(this, "Проверка GitHub...", Toast.LENGTH_SHORT).show()
            handler.removeCallbacks(otaDialogPollRunnable)
            handler.postDelayed(otaDialogPollRunnable, 250L)
        }

        refreshOtaDialogViews()
        handler.removeCallbacks(otaDialogPollRunnable)
        handler.post(otaDialogPollRunnable)
    }

    private fun openSetupWizard(manual: Boolean, postOtaVer: String = "") {
        try {
            val i = Intent(this, SetupWizardActivity::class.java).apply {
                putExtra(SetupWizardActivity.EXTRA_MANUAL, manual)
                if (postOtaVer.isNotEmpty()) {
                    putExtra(SetupWizardActivity.EXTRA_POST_OTA_VER, postOtaVer)
                }
                addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP)
            }
            startActivity(i)
        } catch (t: Throwable) {
            Toast.makeText(this, "Не удалось открыть мастер: ${t.message}", Toast.LENGTH_SHORT).show()
        }
    }

    private fun triggerAlice() {
        val activeNow = (LiveOrbState.assistantState != "idle" && LiveOrbState.assistantState != "error") ||
            (assistantState != "idle" && assistantState != "error")
        if (activeNow) {
            postAsync("http://127.0.0.1:8080/api/assistant/stop", "{}")
        } else {
            postAsync("http://127.0.0.1:8080/api/assistant/trigger", """{"reason":"launcher"}""")
        }
    }

    private fun cycleRingMode() {
        val order = StationCapabilities.ringModes
        val next = order[(order.indexOf(ringMode) + 1) % order.size]
        ringMode = next
        syncPills()
        val body = JSONObject().put("ledRing", JSONObject().put("mode", next)).toString()
        postAsync("http://127.0.0.1:8080/api/config", body)
    }

    private fun toggleMute() {
        micMuted = !micMuted
        syncPills()
        val body = JSONObject().put("audio", JSONObject().put("micMuted", micMuted)).toString()
        postAsync("http://127.0.0.1:8080/api/config", body)
    }

    private fun cycleOutputRoute() {
        val order = StationCapabilities.audioRoutes
        val next = order[(order.indexOf(outputRoute) + 1) % order.size]
        outputRoute = next
        syncPills()
        val body = JSONObject().put("route", next).toString()
        postAsync("http://127.0.0.1:8080/api/audio/route", body)
    }

    private fun cycleEqPreset() {
        val order = StationCapabilities.eqPresets
        val next = order[(order.indexOf(eqPreset) + 1) % order.size]
        eqPreset = next
        if (::eqWidgetController.isInitialized) {
            eqWidgetController.setLocalPreset(next)
        }
        syncPills()
        syncHomeWidgetsUi()
        try {
            startForegroundService(Intent(this, StationAudioService::class.java).apply {
                action = StationAudioService.ACTION_SET_EQ
                putExtra(StationAudioService.EXTRA_PRESET, next)
            })
        } catch (_: Throwable) {}
        val body = JSONObject().put("audio", JSONObject().put("eqPreset", next)).toString()
        postAsync("http://127.0.0.1:8080/api/config", body)
    }

    private fun sendCec(cmd: String) {
        val body = JSONObject().put("cmd", cmd).toString()
        postAsync("http://127.0.0.1:8080/api/remote/cec", body)
        val msg = if (cmd == "standby") "Выключение ТВ отправлено" else "Включение ТВ отправлено"
        Toast.makeText(this, msg, Toast.LENGTH_SHORT).show()
    }

    private var cecState = false
    private fun toggleCec() {
        cecState = !cecState
        val cmd = if (cecState) "standby" else "wake"
        sendCec(cmd)
        tileCec.label.text = if (cecState) "Выключение отправлено" else "Включение отправлено"
    }

    private val visualizerStyles = listOf(
        "stock_wave" to "Волна Макс",
        "stock_pads" to "Плитки Макс",
        "stock_bricks" to "Кирпичики Макс",
        "stock_fluid" to "Жидкость Макс",
        "pulse_bars" to "Эквалайзер",
        "beat_wave" to "Аудио-волна",
        "bass_nova" to "Бас-нова",
        "mirror_meter" to "Зеркало",
        "spark_burst" to "Искры",
        "vu_plasma" to "VU-плазма",
        "track_title" to "Трек"
    )

    private fun visualizerLabel(style: String): String =
        visualizerStyles.firstOrNull { it.first == style }?.second ?: "Эквалайзер"

    private fun cycleVisualizerStyle() {
        val cur = LiveOrbState.visualizerStyle
        val curIdx = visualizerStyles.indexOfFirst { it.first == cur }.takeIf { it >= 0 } ?: 0
        val (next, name) = visualizerStyles[(curIdx + 1) % visualizerStyles.size]
        LiveOrbState.visualizerStyle = next
        LiveOrbState.previewUntilMs = System.currentTimeMillis() + 8000L
        tileVis.label.text = name
        Toast.makeText(this, "Визуализация экранчика: $name", Toast.LENGTH_SHORT).show()
        val body = JSONObject()
            .put("ledScreen", JSONObject().put("visualizerStyle", next))
            .toString()
        postAsync("http://127.0.0.1:8080/api/config", body)
    }

    private fun makeGlassWidgetCard(accentHex: String, onClick: () -> Unit): LinearLayout {
        val accent = Color.parseColor(accentHex)
        val normStroke = Color.argb(86, Color.red(accent), Color.green(accent), Color.blue(accent))
        val focStroke = Color.argb(235, Color.red(accent), Color.green(accent), Color.blue(accent))
        return LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            LiquidGlassKit.applyGlass(
                this,
                radiusDp = 18f,
                baseTint = Color.parseColor("#5C0B1324"),
                focusTint = Color.parseColor("#86142542"),
                normalStroke = normStroke,
                focusStroke = focStroke,
                refractStrength = 1.0f
            )
            elevation = dp(10).toFloat()
            setPadding(dp(14), dp(10), dp(14), dp(10))
            isFocusable = true
            isClickable = true

            setOnClickListener { onClick() }
        }
    }

    private fun toggleBtFromWidget() {
        btEnabledState = !btEnabledState
        btDiscoverableState = btEnabledState
        syncHomeWidgetsUi()
        postAsync("http://127.0.0.1:8080/api/bluetooth/toggle", "{}")
    }

    private fun showWidgetsConfigDialog() {
        showHomeCustomizationMenu()
    }

    private fun applyWidgetsVisibility() {
        val prefs = getSharedPreferences("openstation_widgets", MODE_PRIVATE)
        if (!prefs.getBoolean("widgets_v2_initialized", false)) {
            prefs.edit()
                .putBoolean("widgets_v2_initialized", true)
                .putBoolean("widget_eq", false)
                .putBoolean("widget_bt", false)
                .putBoolean("widget_weather", false)
                .putBoolean("widget_remote", false)
                .apply()
        }
        val showEq = prefs.getBoolean("widget_eq", false)
        val showBt = prefs.getBoolean("widget_bt", false)
        val showWeather = prefs.getBoolean("widget_weather", false)
        val showRemote = prefs.getBoolean("widget_remote", false)

        if (::eqWidgetController.isInitialized) {
            eqWidgetController.rootCard.visibility = if (showEq) View.VISIBLE else View.GONE
        }
        if (::wBtCard.isInitialized) wBtCard.visibility = if (showBt) View.VISIBLE else View.GONE
        if (::wWeatherCard.isInitialized) wWeatherCard.visibility = if (showWeather) View.VISIBLE else View.GONE
        if (::wRemoteCard.isInitialized) wRemoteCard.visibility = if (showRemote) View.VISIBLE else View.GONE
        if (::wLeftCol.isInitialized) wLeftCol.visibility = if (showEq || showBt) View.VISIBLE else View.GONE
        if (::wRightCol.isInitialized) wRightCol.visibility = if (showWeather || showRemote) View.VISIBLE else View.GONE
    }

    private fun syncHomeWidgetsUi() {
        if (::tvWidgetBtState.isInitialized && ::vWidgetBtDotBg.isInitialized) {
            when {
                btDiscoverableState -> {
                    vWidgetBtDotBg.setColor(Color.parseColor("#00D4FF"))
                    tvWidgetBtState.text = "Поиск пары: OpenStation Max"
                }
                btEnabledState -> {
                    vWidgetBtDotBg.setColor(Color.parseColor("#10D281"))
                    tvWidgetBtState.text = "Включена · Готова к музыке"
                }
                else -> {
                    vWidgetBtDotBg.setColor(Color.parseColor("#64748B"))
                    tvWidgetBtState.text = "Выключена · Нажмите"
                }
            }
        }
        if (::tvWidgetWeatherTemp.isInitialized && LiveOrbState.weatherValid) {
            val sign = if (LiveOrbState.weatherTemp > 0) "+" else ""
            tvWidgetWeatherCity.text = LiveOrbState.weatherCity.ifBlank { "ПОГОДА" }.uppercase(Locale.getDefault())
            tvWidgetWeatherTemp.text = "$sign${LiveOrbState.weatherTemp}°"
            tvWidgetWeatherDesc.text = LiveOrbState.weatherConditionText.ifBlank { "Обновлено" }
        }
        if (::tvWidgetRemoteState.isInitialized) {
            val st = StationAudioService.instance?.bleRemoteManager?.getRemoteStatus()
            if (st != null && st.bonded) {
                val bat = if (st.batteryPct >= 0) " · ${st.batteryPct}%" else ""
                tvWidgetRemoteState.text = "${st.name}$bat · Нажмите (Зуммер)"
            }
        }
    }

    // -----------------------------------------------------------------------------------------
    // SYNCHRONIZED BOOT REVEAL + BLURRED GLASS TRANSITIONS + WALLPAPER ENGINE
    // -----------------------------------------------------------------------------------------
    private var ivDrawerBlurBg: ImageView? = null
    private var launchTimeoutRunnable: Runnable? = null

    private fun startBootRevealFlow() {
        if (bootRevealStarted) return
        bootRevealStarted = true

        shellCol.alpha = 0f
        shellCol.scaleX = 0.96f
        shellCol.scaleY = 0.96f
        shellCol.translationY = dp(18).toFloat()

        heroOrbView.alpha = 0f
        heroOrbView.scaleX = 0.68f
        heroOrbView.scaleY = 0.68f

        var revealed = false
        val safety = Runnable {
            if (!revealed) {
                revealed = true
                runSynchronizedDesktopReveal(fullReveal = false)
            }
        }
        handler.postDelayed(safety, 950L)

        thread(isDaemon = true, name = "BootRevealSync") {
            var coldFirstBoot = false
            try {
                val conn = (URL("http://127.0.0.1:8080/api/system/startup_show").openConnection() as HttpURLConnection).apply {
                    requestMethod = "POST"
                    doOutput = true
                    connectTimeout = 750
                    readTimeout = 750
                    setRequestProperty("Content-Type", "application/json")
                }
                conn.outputStream.use { it.write("{}".toByteArray(Charsets.UTF_8)) }
                if (conn.responseCode == 200) {
                    val body = conn.inputStream.bufferedReader().use { it.readText() }
                    val obj = JSONObject(body)
                    coldFirstBoot = obj.optBoolean("ok", false) && !obj.optBoolean("alreadyShown", true)
                }
                conn.disconnect()
            } catch (_: Throwable) {}

            handler.post {
                if (!revealed) {
                    revealed = true
                    handler.removeCallbacks(safety)
                    runSynchronizedDesktopReveal(fullReveal = coldFirstBoot)
                }
            }
        }
    }

    private fun runSynchronizedDesktopReveal(fullReveal: Boolean) {
        if (!::heroOrbView.isInitialized || !::shellCol.isInitialized) return
        if (startupShowActive) return

        if (!fullReveal) {
            shellCol.animate().cancel()
            heroOrbView.animate().cancel()
            shellCol.animate()
                .alpha(1f)
                .scaleX(1f)
                .scaleY(1f)
                .translationY(0f)
                .setDuration(280L)
                .setInterpolator(easeOutCubic)
                .start()
            heroOrbView.animate()
                .alpha(1f)
                .scaleX(1f)
                .scaleY(1f)
                .setDuration(300L)
                .setInterpolator(easeOutCubic)
                .start()
            return
        }

        startupShowActive = true
        setPage(0, animate = false)
        shellCol.animate().cancel()
        heroOrbView.animate().cancel()

        shellCol.alpha = 0f
        shellCol.scaleX = 0.96f
        shellCol.scaleY = 0.96f
        shellCol.translationY = dp(18).toFloat()

        heroOrbView.alpha = 0f
        heroOrbView.scaleX = 0.68f
        heroOrbView.scaleY = 0.68f

        heroOrbView.animate()
            .alpha(1f)
            .scaleX(1.09f)
            .scaleY(1.09f)
            .setDuration(820L)
            .setInterpolator(easeOutCubic)
            .withEndAction {
                heroOrbView.animate()
                    .scaleX(1.0f)
                    .scaleY(1.0f)
                    .setDuration(980L)
                    .setInterpolator(easeOutCubic)
                    .start()
            }
            .start()

        handler.postDelayed({
            shellCol.animate()
                .alpha(1f)
                .scaleX(1f)
                .scaleY(1f)
                .translationY(0f)
                .setDuration(980L)
                .setInterpolator(easeOutCubic)
                .start()
        }, 320L)

        if (::tvHeroState.isInitialized && ::tvHeroReply.isInitialized) {
            tvHeroState.text = "OPENSTATION MAX · ДОБРО ПОЖАЛОВАТЬ"
            tvHeroReply.text = "Жидкое стекло, акустика и матричный дисплей активны."
        }
        handler.postDelayed({
            startupShowActive = false
            renderOrbAssistantUi()
        }, 4400L)
    }

    private fun runStartupOrbShow() {
        runSynchronizedDesktopReveal(fullReveal = true)
    }

    private fun launchWithGlassTransition(anchorView: View?, launchBlock: () -> Unit) {
        if (!::blurCurtainHost.isInitialized) {
            launchBlock()
            return
        }
        launchTimeoutRunnable?.let { handler.removeCallbacks(it) }
        LiquidGlassKit.blurredWallpaper?.let { ivBlurCurtain.setImageBitmap(it) }

        closeAllOverlays(immediate = false)
        returningFromExternalApp = true

        blurCurtainHost.animate().cancel()
        shellCol.animate().cancel()
        heroOrbView.animate().cancel()

        blurCurtainHost.visibility = View.VISIBLE
        blurCurtainHost.alpha = 0f
        blurCurtainHost.animate()
            .alpha(1f)
            .setDuration(200L)
            .setInterpolator(easeOutCubic)
            .start()

        shellCol.animate()
            .scaleX(0.94f)
            .scaleY(0.94f)
            .alpha(0.32f)
            .setDuration(200L)
            .setInterpolator(easeOutCubic)
            .start()

        heroOrbView.animate()
            .alpha(0.24f)
            .setDuration(180L)
            .start()

        anchorView?.animate()
            ?.scaleX(1.10f)
            ?.scaleY(1.10f)
            ?.setDuration(150L)
            ?.setInterpolator(easeOutCubic)
            ?.start()

        val safety = Runnable {
            if (returningFromExternalApp && hasWindowFocus()) {
                settleFromExternalAppIfNeeded()
            }
        }
        launchTimeoutRunnable = safety
        handler.postDelayed(safety, 950L)

        handler.postDelayed({
            launchBlock()
        }, 145L)
    }

    private fun settleFromExternalAppIfNeeded() {
        if (!returningFromExternalApp) return
        returningFromExternalApp = false
        launchTimeoutRunnable?.let { handler.removeCallbacks(it) }
        launchTimeoutRunnable = null

        if (!::blurCurtainHost.isInitialized || !::shellCol.isInitialized) return
        LiquidGlassKit.blurredWallpaper?.let { ivBlurCurtain.setImageBitmap(it) }

        blurCurtainHost.animate().cancel()
        shellCol.animate().cancel()
        heroOrbView.animate().cancel()

        blurCurtainHost.visibility = View.VISIBLE
        blurCurtainHost.alpha = 0.90f
        shellCol.scaleX = 0.94f
        shellCol.scaleY = 0.94f
        shellCol.alpha = 0.35f

        shellCol.animate()
            .scaleX(1f)
            .scaleY(1f)
            .alpha(1f)
            .setDuration(300L)
            .setInterpolator(easeOutCubic)
            .start()

        heroOrbView.animate()
            .alpha(1f)
            .setDuration(300L)
            .setInterpolator(easeOutCubic)
            .withEndAction { applyPageVisuals(currentPagePos) }
            .start()

        blurCurtainHost.animate()
            .alpha(0f)
            .setDuration(320L)
            .setInterpolator(easeOutCubic)
            .withEndAction {
                blurCurtainHost.visibility = View.GONE
            }
            .start()
    }

    private fun applyWallpaperTheme(themeId: String, persist: Boolean = true) {
        LiquidGlassKit.setWallpaper(this, themeId, persist)
        if (::ivBg.isInitialized) {
            LiquidGlassKit.sharpWallpaper?.let { ivBg.setImageBitmap(it) }
        }
        if (::ivBlurCurtain.isInitialized) {
            LiquidGlassKit.blurredWallpaper?.let { ivBlurCurtain.setImageBitmap(it) }
        }
        ivDrawerBlurBg?.let { iv ->
            LiquidGlassKit.blurredWallpaper?.let { iv.setImageBitmap(it) }
        }
        if (::rootFrame.isInitialized) {
            LiquidGlassKit.refreshGlassTree(rootFrame)
        }
    }

    // -----------------------------------------------------------------------------------------
    // APPS DRAWER OVERLAY (DPAD_DOWN on Home -> Frosted Grid with OPENSTATION APPS #1)
    // -----------------------------------------------------------------------------------------
    private fun buildAppsDrawerOverlay(): FrameLayout {
        val overlay = FrameLayout(this).apply {
            isClickable = true
            isFocusable = false
        }
        val blurBg = ImageView(this).apply {
            LiquidGlassKit.blurredWallpaper?.let { setImageBitmap(it) }
            scaleType = ImageView.ScaleType.CENTER_CROP
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT
            )
        }
        ivDrawerBlurBg = blurBg
        val scrim = View(this).apply {
            setBackgroundColor(Color.parseColor("#BA040812"))
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT
            )
        }
        overlay.addView(blurBg)
        overlay.addView(scrim)

        val panel = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(26), dp(22), dp(26), dp(20))
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT
            )
        }

        val headerRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT
            ).apply {
                bottomMargin = dp(14)
            }
        }
        val titleCol = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            layoutParams = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f)
        }
        val tvTitle = TextView(this).apply {
            text = "Приложения"
            setTextColor(UiTokens.TEXT_PRIMARY)
            textSize = 22f
            typeface = Typeface.create("sans-serif-medium", Typeface.BOLD)
        }
        val tvSub = TextView(this).apply {
            text = "Удерживайте OK на плитке — переместить, скрыть или удалить"
            setTextColor(UiTokens.TEXT_MUTED)
            textSize = 11.5f
            setPadding(0, dp(2), 0, 0)
        }
        titleCol.addView(tvTitle)
        titleCol.addView(tvSub)

        tvDrawerStatusPill = TextView(this).apply {
            text = "Список приложений"
            setTextColor(Color.parseColor("#E2E8F0"))
            textSize = 11.5f
            typeface = Typeface.DEFAULT_BOLD
            setPadding(dp(14), dp(6), dp(14), dp(6))
            LiquidGlassKit.applyGlass(
                this,
                radiusDp = 999f,
                baseTint = Color.parseColor("#38090F1A"),
                normalStroke = Color.parseColor("#24FFFFFF"),
                refractStrength = 0.85f
            )
            isFocusable = false
        }
        headerRow.addView(titleCol)
        headerRow.addView(tvDrawerStatusPill)
        panel.addView(headerRow)

        drawerScrollView = ScrollView(this).apply {
            isVerticalScrollBarEnabled = false
            clipToPadding = false
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                0,
                1f
            )
        }
        drawerAppsGrid = GridLayout(this).apply {
            clipChildren = false
            clipToPadding = false
            columnCount = APP_GRID_COLUMNS
            useDefaultMargins = false
            layoutParams = ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT
            )
        }
        drawerScrollView.addView(drawerAppsGrid)
        panel.addView(drawerScrollView)

        val footerHint = TextView(this).apply {
            text = SpriteIcons.makeInlineText(
                this@MainActivity,
                listOf(R.drawable.ic_sp_arrow_up to " или BACK — вернуться на рабочий стол (${LiveOrbState.effectiveName()})"),
                12
            )
            setTextColor(Color.parseColor("#64748B"))
            textSize = 11f
            gravity = Gravity.CENTER
            setPadding(0, dp(10), 0, 0)
        }
        panel.addView(footerHint)

        overlay.addView(panel)
        return overlay
    }

    private fun openAppsDrawer(focusPkg: String = PKG_OPENSTATION_APPS) {
        if (!::appsDrawerOverlay.isInitialized) return
        reorderingPkg = null
        appsDrawerOpen = true
        loadAndRenderApps()
        LiquidGlassKit.blurredWallpaper?.let { ivDrawerBlurBg?.setImageBitmap(it) }

        appsDrawerOverlay.animate().cancel()
        appsDrawerOverlay.visibility = View.VISIBLE
        syncLayerFocusability()
        appsDrawerOverlay.alpha = 0f
        appsDrawerOverlay.translationY = dp(48).toFloat()
        appsDrawerOverlay.animate()
            .alpha(1f)
            .translationY(0f)
            .setDuration(250L)
            .setInterpolator(easeOutCubic)
            .start()

        drawerScrollView.scrollTo(0, 0)
        val immediateTarget = drawerTileViews[focusPkg] ?: drawerTileViews[PKG_OPENSTATION_APPS]
        immediateTarget?.requestFocus()
        handler.post {
            if (appsDrawerOpen && !appContextOpen && !appInfoOpen) {
                val target = drawerTileViews[focusPkg] ?: drawerTileViews[PKG_OPENSTATION_APPS]
                target?.requestFocus()
            }
        }
    }

    private fun closeAppsDrawer(immediate: Boolean = false) {
        if (!::appsDrawerOverlay.isInitialized) return
        if (!appsDrawerOpen && appsDrawerOverlay.visibility != View.VISIBLE) return
        reorderingPkg = null
        appsDrawerOpen = false
        syncLayerFocusability()
        if (immediate) {
            appsDrawerOverlay.animate().cancel()
            appsDrawerOverlay.visibility = View.GONE
            appsDrawerOverlay.alpha = 0f
            appsDrawerOverlay.translationY = 0f
            return
        }
        focusPageControlDirect(currentPage)
        appsDrawerOverlay.animate().cancel()
        appsDrawerOverlay.animate()
            .alpha(0f)
            .translationY(dp(42).toFloat())
            .setDuration(200L)
            .setInterpolator(easeOutCubic)
            .withEndAction {
                if (!appsDrawerOpen) {
                    appsDrawerOverlay.visibility = View.GONE
                    appsDrawerOverlay.translationY = 0f
                    syncLayerFocusability()
                    if (!homeCustomOpen && !appContextOpen && !appInfoOpen && currentPage == 0) {
                        focusPageControlDirect(0)
                    }
                }
            }
            .start()
    }

    // -----------------------------------------------------------------------------------------
    // HOME CUSTOMIZATION OVERLAY (Long-Press OK on Home: Wallpapers + Widgets + Hidden Apps)
    // -----------------------------------------------------------------------------------------
    private fun showHomeCustomizationMenu() {
        if (!::homeCustomOverlay.isInitialized) return
        timersScreenRef = null
        homeCustomOverlay.removeAllViews()

        val scrim = View(this).apply {
            setBackgroundColor(Color.parseColor("#A6030711"))
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT
            )
        }
        homeCustomOverlay.addView(scrim)

        val panel = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(22), dp(18), dp(22), dp(18))
            LiquidGlassKit.applyGlass(
                this,
                radiusDp = 24f,
                baseTint = Color.parseColor("#D4080D18"),
                focusTint = Color.parseColor("#E010182C"),
                normalStroke = Color.parseColor("#24FFFFFF"),
                focusStroke = Color.parseColor("#8C7DB8D6"),
                refractStrength = 1.05f
            )
            elevation = dp(28).toFloat()
            isClickable = true
            layoutParams = FrameLayout.LayoutParams(
                dp(740),
                ViewGroup.LayoutParams.WRAP_CONTENT,
                Gravity.CENTER
            )
        }

        val tvHead = TextView(this).apply {
            text = "НАСТРОЙКА ГЛАВНОГО ЭКРАНА"
            setTextColor(Color.WHITE)
            textSize = 18f
            letterSpacing = 0.05f
            typeface = Typeface.DEFAULT_BOLD
        }
        val tvSub = TextView(this).apply {
            text = "Обои с оптическим преломлением Liquid Glass · Модульные виджеты рабочего стола"
            setTextColor(Color.parseColor("#94A3B8"))
            textSize = 11.5f
            setPadding(0, dp(2), 0, dp(10))
        }
        panel.addView(tvHead)
        panel.addView(tvSub)

        val scroll = ScrollView(this).apply {
            isVerticalScrollBarEnabled = false
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT
            )
        }
        val body = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
        }

        val saverDelay = makeTextIconPill(R.drawable.ic_settings, "Заставка", gold = false) { }
        fun updateSaverDelayLabel() {
            val minutes = getSharedPreferences("openstation_ui", MODE_PRIVATE).getInt("screensaver_idle_minutes", 10)
            (saverDelay.getChildAt(1) as TextView).text = if (minutes == 0) "Заставка автоматически: выключена" else "Заставка через $minutes мин"
        }
        updateSaverDelayLabel()
        saverDelay.setOnClickListener {
            val prefs = getSharedPreferences("openstation_ui", MODE_PRIVATE)
            val current = prefs.getInt("screensaver_idle_minutes", 10)
            val next = ScreensaverIdlePolicy.nextMinutes(current)
            prefs.edit().putInt("screensaver_idle_minutes", next).apply()
            updateSaverDelayLabel()
            scheduleScreensaver()
        }
        body.addView(saverDelay)

        val saverControlsRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT
            ).apply {
                topMargin = dp(8)
            }
        }
        val saverThemeBtn = makeTextIconPill(R.drawable.ic_wave, "Тема заставки", gold = false) { }
        fun updateSaverThemeLabel() {
            val prefs = getSharedPreferences("openstation_ui", MODE_PRIVATE)
            val curId = prefs.getString(ScreensaverScenes.PREF_KEY_SCENE, ScreensaverScenes.SCENE_AUTO)
            (saverThemeBtn.getChildAt(1) as TextView).text = "Мир заставки: ${ScreensaverScenes.preferenceLabel(curId)}"
        }
        updateSaverThemeLabel()
        saverThemeBtn.setOnClickListener {
            val prefs = getSharedPreferences("openstation_ui", MODE_PRIVATE)
            val curId = prefs.getString(ScreensaverScenes.PREF_KEY_SCENE, ScreensaverScenes.SCENE_AUTO)
            val nextId = ScreensaverScenes.nextPreference(curId)
            prefs.edit().putString(ScreensaverScenes.PREF_KEY_SCENE, nextId).apply()
            updateSaverThemeLabel()
        }
        saverThemeBtn.layoutParams = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).apply {
            marginEnd = dp(8)
        }
        val saverPreviewBtn = makeTextIconPill(R.drawable.ic_play, "Включить сейчас", gold = true) {
            closeHomeCustomizationMenu()
            handler.postDelayed({ openScreensaver() }, 180L)
        }
        saverControlsRow.addView(saverThemeBtn)
        saverControlsRow.addView(saverPreviewBtn)
        body.addView(saverControlsRow)

        body.addView(makeSectionTitle("Обои рабочего стола", R.drawable.ic_wave))

        val wallGrid = GridLayout(this).apply {
            columnCount = 3
            useDefaultMargins = false
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT
            ).apply {
                bottomMargin = dp(12)
            }
        }

        var firstWallpaperBtn: View? = null
        val wallSwatches = ArrayList<Pair<String, ImageView>>()
        val tileW = dp(220)
        LiquidGlassKit.THEMES.forEachIndexed { idx, theme ->
            val card = LinearLayout(this).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                setPadding(dp(10), dp(8), dp(10), dp(8))
                isFocusable = true
                isClickable = true
                LiquidGlassKit.applyGlass(
                    this,
                    radiusDp = 14f,
                    baseTint = Color.parseColor("#44090E18"),
                    focusTint = Color.parseColor("#78162338"),
                    normalStroke = if (theme.id == LiquidGlassKit.currentThemeId) Color.parseColor("#99FFFFFF") else Color.parseColor("#1AFFFFFF"),
                    focusStroke = Color.parseColor("#8C7DB8D6")
                )
                layoutParams = GridLayout.LayoutParams().apply {
                    width = tileW
                    height = dp(52)
                    setMargins(dp(4), dp(4), dp(4), dp(4))
                }

            }
            if (idx == 0) firstWallpaperBtn = card

            val swatch = ImageView(this).apply {
                scaleType = ImageView.ScaleType.CENTER_CROP
                setImageBitmap(LiquidGlassKit.loadThumbnail(this@MainActivity, theme.id, dp(56), dp(34)))
                background = GradientDrawable(
                    GradientDrawable.Orientation.TL_BR,
                    intArrayOf(
                        Color.parseColor(theme.baseDarkHex),
                        Color.parseColor(theme.secondaryHex),
                        Color.parseColor(theme.primaryHex)
                    )
                ).apply {
                    cornerRadius = dp(8).toFloat()
                    setStroke(dp(1), Color.parseColor("#88FFFFFF"))
                }
                clipToOutline = true
                outlineProvider = object : ViewOutlineProvider() {
                    override fun getOutline(v: View, o: Outline) {
                        o.setRoundRect(0, 0, v.width, v.height, dp(8).toFloat())
                    }
                }
                layoutParams = LinearLayout.LayoutParams(dp(56), dp(34)).apply {
                    marginEnd = dp(9)
                }
            }
            val txtCol = LinearLayout(this).apply {
                orientation = LinearLayout.VERTICAL
                layoutParams = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f)
            }
            val tvT = TextView(this).apply {
                text = theme.title
                setTextColor(Color.WHITE)
                textSize = 11.5f
                typeface = Typeface.DEFAULT_BOLD
                maxLines = 1
                ellipsize = TextUtils.TruncateAt.END
            }
            val tvS = TextView(this).apply {
                text = theme.subtitle
                setTextColor(Color.parseColor("#94A3B8"))
                textSize = 9.5f
                maxLines = 1
            }
            txtCol.addView(tvT)
            txtCol.addView(tvS)

            val tvMark = ImageView(this).apply {
                setImageResource(R.drawable.ic_sp_check)
                scaleType = ImageView.ScaleType.FIT_CENTER
                val sz = dp(18)
                layoutParams = LinearLayout.LayoutParams(sz, sz)
                visibility = if (theme.id == LiquidGlassKit.currentThemeId) View.VISIBLE else View.INVISIBLE
            }
            wallSwatches.add(theme.id to tvMark)

            card.addView(swatch)
            card.addView(txtCol)
            card.addView(tvMark)
            card.setOnClickListener {
                applyWallpaperTheme(theme.id, persist = true)
                wallSwatches.forEach { (id, badge) ->
                    badge.visibility = if (id == theme.id) View.VISIBLE else View.INVISIBLE
                }
                LiquidGlassKit.refreshGlassTree(homeCustomOverlay)
                Toast.makeText(this, "Обои: ${theme.title}", Toast.LENGTH_SHORT).show()
            }
            wallGrid.addView(card)
        }
        body.addView(wallGrid)

        body.addView(makeSectionTitle("Виджеты на главном экране", R.drawable.ic_hw_eq))

        val prefs = getSharedPreferences("openstation_widgets", MODE_PRIVATE)
        val widgetDefs = listOf(
            Triple("widget_eq", "Эквалайзер (Live EQ)", "Полосы БАС · 60Hz–14kHz"),
            Triple("widget_bt", "Bluetooth колонка", "Быстрое подключение телефона"),
            Triple("widget_weather", "Виджет погоды", "Температура и прогноз"),
            Triple("widget_remote", "Поиск BLE-пульта", "Заряд и звуковой сигнал")
        )

        val widgetsGrid = GridLayout(this).apply {
            columnCount = 2
            useDefaultMargins = false
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT
            ).apply {
                bottomMargin = dp(14)
            }
        }
        val wCardW = dp(336)
        for ((key, title, desc) in widgetDefs) {
            var enabled = prefs.getBoolean(key, false)
            val row = LinearLayout(this).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                setPadding(dp(12), dp(8), dp(12), dp(8))
                isFocusable = true
                isClickable = true
                LiquidGlassKit.applyGlass(
                    this,
                    radiusDp = 14f,
                    baseTint = Color.parseColor("#44090E18"),
                    focusTint = Color.parseColor("#78162338"),
                    normalStroke = Color.parseColor("#1AFFFFFF"),
                    focusStroke = Color.parseColor("#8C7DB8D6")
                )
                layoutParams = GridLayout.LayoutParams().apply {
                    width = wCardW
                    height = dp(48)
                    setMargins(dp(4), dp(4), dp(4), dp(4))
                }

            }
            val txtCol = LinearLayout(this).apply {
                orientation = LinearLayout.VERTICAL
                layoutParams = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f)
            }
            val tvTitle = TextView(this).apply {
                text = title
                setTextColor(Color.WHITE)
                textSize = 12f
                typeface = Typeface.DEFAULT_BOLD
                maxLines = 1
            }
            val tvDesc = TextView(this).apply {
                text = desc
                setTextColor(Color.parseColor("#94A3B8"))
                textSize = 9.5f
                maxLines = 1
            }
            txtCol.addView(tvTitle)
            txtCol.addView(tvDesc)

            val pill = TextView(this).apply {
                textSize = 10.5f
                typeface = Typeface.DEFAULT_BOLD
                setPadding(dp(10), dp(4), dp(10), dp(4))
            }
            fun updatePill() {
                pill.text = if (enabled) "ВКЛ" else "ВЫКЛ"
                pill.setTextColor(Color.parseColor(if (enabled) "#090D16" else "#94A3B8"))
                pill.background = GradientDrawable().apply {
                    cornerRadius = dp(999).toFloat()
                    setColor(Color.parseColor(if (enabled) "#F1F5F9" else "#1E293B"))
                    if (!enabled) setStroke(dp(1), Color.parseColor("#2AFFFFFF"))
                }
            }
            updatePill()

            row.addView(txtCol)
            row.addView(pill)
            row.setOnClickListener {
                enabled = !enabled
                prefs.edit()
                    .putBoolean("widgets_v2_initialized", true)
                    .putBoolean(key, enabled)
                    .apply()
                updatePill()
                applyWidgetsVisibility()
                syncHomeWidgetsUi()
                handler.removeCallbacks(widgetEqTickRunnable)
                handler.post(widgetEqTickRunnable)
            }
            widgetsGrid.addView(row)
        }
        body.addView(widgetsGrid)
        scroll.addView(body)
        panel.addView(scroll)

        val actionsRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.END or Gravity.CENTER_VERTICAL
            setPadding(0, dp(4), 0, 0)
        }

        val hiddenCount = getHiddenAppPackages().size
        if (hiddenCount > 0) {
            val btnHidden = makeTextIconPill(R.drawable.ic_yaos_apps, "Скрытые ($hiddenCount)", gold = false) {
                showHiddenAppsMenu()
            }.apply {
                layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, dp(36)).apply {
                    marginEnd = dp(8)
                }
            }
            actionsRow.addView(btnHidden)
        }

        val btnOpenMarket = makeTextIconPill(R.drawable.ic_market_app, "Маркет", gold = false) {
            closeHomeCustomizationMenu(immediate = true)
            launchMarket()
        }.apply {
            layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, dp(36)).apply {
                marginEnd = dp(8)
            }
        }
        val btnOpenDrawer = makeTextIconPill(R.drawable.ic_yaos_apps, "Приложения", gold = false) {
            closeHomeCustomizationMenu(immediate = true)
            openAppsDrawer()
        }.apply {
            layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, dp(36)).apply {
                marginEnd = dp(8)
            }
        }
        val btnDone = makeTextIconPill(R.drawable.ic_play, "Готово", gold = true) {
            closeHomeCustomizationMenu()
        }.apply {
            layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, dp(36))
        }
        actionsRow.addView(btnOpenMarket)
        actionsRow.addView(btnOpenDrawer)
        actionsRow.addView(btnDone)
        panel.addView(actionsRow)

        homeCustomOverlay.addView(panel)
        homeCustomOpen = true
        homeCustomOverlay.animate().cancel()
        homeCustomOverlay.visibility = View.VISIBLE
        syncLayerFocusability()
        homeCustomOverlay.alpha = 0f
        panel.scaleX = 0.94f
        panel.scaleY = 0.94f
        homeCustomOverlay.animate()
            .alpha(1f)
            .setDuration(200L)
            .setInterpolator(easeOutCubic)
            .start()
        panel.animate()
            .scaleX(1f)
            .scaleY(1f)
            .setDuration(220L)
            .setInterpolator(easeOutCubic)
            .start()

        (firstWallpaperBtn ?: btnDone).requestFocus()
        handler.post { if (homeCustomOpen && !appInfoOpen) (firstWallpaperBtn ?: btnDone).requestFocus() }
    }

    private fun closeHomeCustomizationMenu(immediate: Boolean = false) {
        if (!::homeCustomOverlay.isInitialized) return
        timersScreenRef = null
        if (!homeCustomOpen && homeCustomOverlay.visibility != View.VISIBLE) return
        homeCustomOpen = false
        syncLayerFocusability()
        if (immediate) {
            homeCustomOverlay.animate().cancel()
            homeCustomOverlay.visibility = View.GONE
            homeCustomOverlay.alpha = 0f
            homeCustomOverlay.removeAllViews()
            overlayReturnFocus = null
            return
        }
        val returnTo = overlayReturnFocus
        overlayReturnFocus = null
        if (returnTo != null && returnTo.isAttachedToWindow && returnTo.isShown && returnTo.isFocusable) {
            returnTo.requestFocus()
        } else {
            focusPageControlDirect(currentPage)
        }
        homeCustomOverlay.animate().cancel()
        homeCustomOverlay.animate()
            .alpha(0f)
            .setDuration(170L)
            .setInterpolator(easeOutCubic)
            .withEndAction {
                if (!homeCustomOpen) {
                    homeCustomOverlay.visibility = View.GONE
                    homeCustomOverlay.removeAllViews()
                    syncLayerFocusability()
                    if (!appsDrawerOpen && !appContextOpen && !appInfoOpen && currentPage == 0 &&
                        (currentFocus == null || isViewInside(currentFocus!!, homeCustomOverlay))
                    ) {
                        focusPageControlDirect(0)
                    }
                }
            }
            .start()
    }

    private fun syncServiceChips() {
        if (::tvServicePersona.isInitialized) {
            val eff = LiveOrbState.effectiveName()
            tvServicePersona.text = eff
        }
        if (::tvServiceTimers.isInitialized) {
            val ringing = lastRingingAlarmJson
            val tCount = lastTimersJson?.length() ?: 0
            val aEnabled = (0 until (lastAlarmsJson?.length() ?: 0)).count {
                lastAlarmsJson?.optJSONObject(it)?.optBoolean("enabled", false) == true
            }
            val isRingingTimer = ringing?.optBoolean("isTimer", false) == true
            val lbl = when {
                ringing != null && isRingingTimer -> "Сработал таймер!"
                ringing != null -> "Звонит будильник!"
                tCount > 0 && aEnabled > 0 -> "Таймеров: $tCount · будильников: $aEnabled"
                tCount > 0 -> "Активных таймеров: $tCount"
                aEnabled > 0 -> "Будильников: $aEnabled"
                else -> "Нет активных"
            }
            tvServiceTimers.text = lbl
            tvServiceTimers.setTextColor(if (ringing != null) Color.parseColor("#FCA5A5") else UiTokens.TEXT_MUTED)
        }
    }

    private fun makeModalGlassPanel(widthDp: Int): LinearLayout = LinearLayout(this).apply {
        orientation = LinearLayout.VERTICAL
        setPadding(dp(22), dp(18), dp(22), dp(18))
        LiquidGlassKit.applyGlass(
            this,
            radiusDp = 24f,
            baseTint = Color.parseColor("#D8080D18"),
            focusTint = Color.parseColor("#E010182C"),
            normalStroke = Color.parseColor("#2AFFFFFF"),
            focusStroke = Color.parseColor("#8C7DB8D6"),
            refractStrength = 1.05f
        )
        elevation = dp(28).toFloat()
        isClickable = true
        layoutParams = FrameLayout.LayoutParams(
            dp(widthDp),
            ViewGroup.LayoutParams.WRAP_CONTENT,
            Gravity.CENTER
        )
    }

    private fun isViewInside(v: View, ancestor: View): Boolean {
        var p: Any? = v
        while (p is View) {
            if (p === ancestor) return true
            p = p.parent
        }
        return false
    }

    private fun presentOverlayModal(panel: View, initialFocus: View?) {
        if (!::homeCustomOverlay.isInitialized) return
        if (!homeCustomOpen) {
            overlayReturnFocus = currentFocus?.takeIf { !isViewInside(it, homeCustomOverlay) }
        }
        homeCustomOverlay.removeAllViews()
        val scrim = View(this).apply {
            setBackgroundColor(Color.parseColor("#A6030711"))
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT
            )
        }
        homeCustomOverlay.addView(scrim)
        val scrollHost = ScrollView(this).apply {
            isVerticalScrollBarEnabled = false
            clipToPadding = false
            clipChildren = false
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
                Gravity.CENTER
            )
        }
        scrollHost.addView(panel)
        homeCustomOverlay.addView(scrollHost)
        homeCustomOpen = true
        homeCustomOverlay.animate().cancel()
        homeCustomOverlay.visibility = View.VISIBLE
        syncLayerFocusability()
        homeCustomOverlay.alpha = 0f
        scrollHost.scaleX = 0.94f
        scrollHost.scaleY = 0.94f
        homeCustomOverlay.animate()
            .alpha(1f)
            .setDuration(200L)
            .setInterpolator(easeOutCubic)
            .start()
        scrollHost.animate()
            .scaleX(1f)
            .scaleY(1f)
            .setDuration(220L)
            .setInterpolator(easeOutCubic)
            .start()
        initialFocus?.requestFocus()
        handler.post { if (homeCustomOpen && !appInfoOpen) initialFocus?.requestFocus() }
    }

    private fun makeModalSubHeading(title: String): TextView = TextView(this).apply {
        text = title.uppercase(Locale.getDefault())
        setTextColor(Color.parseColor("#E8C686"))
        textSize = 10.5f
        letterSpacing = 0.08f
        typeface = Typeface.DEFAULT_BOLD
        setPadding(0, dp(8), 0, dp(5))
    }

    private fun makeModalChoicePill(label: String, selected: Boolean, onClick: () -> Unit): TextView =
        TextView(this).apply {
            text = label
            textSize = 12f
            typeface = Typeface.create("sans-serif-medium", Typeface.BOLD)
            setTextColor(Color.parseColor(if (selected) "#FFE8C686" else "#E2E8F0"))
            setPadding(dp(12), dp(7), dp(12), dp(7))
            setBackgroundResource(R.drawable.bg_tile)
            isSelected = selected
            isFocusable = true
            isClickable = true
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT,
                ViewGroup.LayoutParams.WRAP_CONTENT
            ).apply {
                marginEnd = dp(6)
            }

            setOnClickListener { onClick() }
        }

    /**
     * Splits [pills] into horizontal rows no wider than [maxWidthPx]; a short list stays a
     * single row (as before the voice catalogue came from the daemon).
     */
    private fun addWrappedModalPills(pills: List<TextView>, maxWidthPx: Int, outRows: MutableList<LinearLayout>) {
        var row: LinearLayout? = null
        var used = 0
        for (p in pills) {
            p.measure(View.MeasureSpec.UNSPECIFIED, View.MeasureSpec.UNSPECIFIED)
            val margin = (p.layoutParams as? ViewGroup.MarginLayoutParams)?.marginEnd ?: 0
            val w = p.measuredWidth + margin
            if (row == null || (used > 0 && used + w > maxWidthPx)) {
                row = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL }
                outRows.add(row)
                used = 0
            }
            row.addView(p)
            used += w
        }
    }

    private fun showAssistantPersonaModal() {
        timersScreenRef = null
        val panel = makeModalGlassPanel(690)
        panel.addView(TextView(this).apply {
            text = "ИМЯ, ГОЛОС И ХАРАКТЕР АССИСТЕНТА"
            setTextColor(Color.WHITE)
            textSize = 17.5f
            letterSpacing = 0.05f
            typeface = Typeface.DEFAULT_BOLD
        })
        panel.addView(TextView(this).apply {
            text = "Выберите имя для офлайн-распознавания (Wake Word), тембр голоса и стиль ответов. Если установлен штатный Yandex-споттер, для «Алиса» доступно переключение слова «Алиса»/«Яндекс»."
            setTextColor(Color.parseColor("#94A3B8"))
            textSize = 11.5f
            setPadding(0, dp(2), 0, dp(8))
        })

        val nameMap = LinkedHashMap<String, TextView>()
        val wakeMap = LinkedHashMap<String, TextView>()
        val voiceMap = LinkedHashMap<String, TextView>()
        val promptMap = LinkedHashMap<String, TextView>()
        var curPromptKey = AssistantPersonalities.keyForPrompt(assistantPromptState)
        lateinit var wakeHeading: TextView
        lateinit var wakeRow: LinearLayout

        fun refreshHighlights() {
            val preset = listOf("Алиса", "Джарвис", "Пятница", "Макс")
                .firstOrNull { it.equals(assistantNameState, ignoreCase = true) }
            nameMap["custom"]?.let {
                SpriteIcons.setBadge(it, R.drawable.ic_sp_edit, if (preset == null) assistantNameState else "Своё имя", 14, 5)
            }
            nameMap.forEach { (k, tv) ->
                val sel = (k == (preset ?: "custom"))
                tv.isSelected = sel
                tv.setTextColor(Color.parseColor(if (sel) "#FFE8C686" else "#E2E8F0"))
            }
            val isAlisa = assistantNameState.equals("Алиса", ignoreCase = true) ||
                assistantNameState.equals("Alisa", ignoreCase = true)
            val showWakeRow = isAlisa && assistantWakeAvailablePhrases.isNotEmpty()
            wakeHeading.visibility = if (showWakeRow) View.VISIBLE else View.GONE
            wakeRow.visibility = if (showWakeRow) View.VISIBLE else View.GONE
            wakeMap.forEach { (k, tv) ->
                val phraseRu = if (k == "yandex") "яндекс" else "алиса"
                val available = assistantWakeAvailablePhrases.contains(phraseRu)
                val sel = (k == assistantWakePhraseState) && available
                tv.isEnabled = available
                tv.alpha = if (available) 1f else 0.45f
                tv.isSelected = sel
                tv.setTextColor(Color.parseColor(if (sel) "#FFE8C686" else "#E2E8F0"))
            }
            voiceMap.forEach { (k, tv) ->
                val sel = (k == assistantVoiceState)
                tv.isSelected = sel
                tv.setTextColor(Color.parseColor(if (sel) "#FFE8C686" else "#E2E8F0"))
            }
            promptMap.forEach { (k, tv) ->
                val sel = (k == curPromptKey)
                tv.isSelected = sel
                tv.setTextColor(Color.parseColor(if (sel) "#FFE8C686" else "#E2E8F0"))
            }
        }

        fun applyName(newName: String) {
            val clean = newName.trim().ifEmpty { "Алиса" }
            assistantNameState = clean
            val patch = JSONObject().put("name", clean)
            val wantMale = AssistantPersonalities.isLikelyMaleName(clean)
            val curIsMale = AssistantPersonalities.isMaleVoice(assistantVoiceState, assistantProviderState)
            if (wantMale != curIsMale) {
                assistantVoiceState = AssistantPersonalities.defaultVoiceForName(clean, assistantProviderState)
                assistantVoiceGenderState = assistantVoiceOptions.firstOrNull { it.id == assistantVoiceState }?.gender.orEmpty()
                // voiceName for Gemini, openaiVoice for ChatGPT — never both.
                patch.put(AssistantPersonalities.voiceKey(assistantProviderState), assistantVoiceState)
            }
            LiveOrbState.updateAssistantPersona(assistantNameState, assistantVoiceState, assistantVoiceGenderState)
            renderOrbAssistantUi()
            syncServiceChips()
            refreshHighlights()
            postAsync("http://127.0.0.1:8080/api/config", JSONObject().put("assistant", patch).toString())
            Toast.makeText(this, "Имя ассистента: «$clean»", Toast.LENGTH_SHORT).show()
        }

        panel.addView(makeModalSubHeading("Ключевое слово отклика (Wake Word)"))
        val nameScroll = HorizontalScrollView(this).apply {
            isHorizontalScrollBarEnabled = false
            clipChildren = false
            clipToPadding = false
        }
        val nameRow = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL }
        var firstFocusView: View? = null
        listOf("Алиса", "Джарвис", "Пятница", "Макс").forEachIndexed { idx, n ->
            val pill = makeModalChoicePill(n, n.equals(assistantNameState, ignoreCase = true)) {
                applyName(n)
            }
            if (idx == 0) firstFocusView = pill
            nameMap[n] = pill
            nameRow.addView(pill)
        }
        val customBtn = makeModalChoicePill("Своё имя", false) {
            val et = EditText(this).apply {
                hint = "Например: Алиса, Джарвис, Ника..."
                setText(assistantNameState)
                setSingleLine(true)
            }
            AlertDialog.Builder(this)
                .setTitle("Своё имя ассистента")
                .setMessage("Ключевое слово Wake Word и фразы приветствия автоматически перестроятся.")
                .setView(et)
                .setPositiveButton("Сохранить") { _, _ ->
                    val entered = et.text?.toString()?.trim().orEmpty()
                    if (entered.isNotEmpty()) applyName(entered)
                }
                .setNegativeButton("Отмена", null)
                .show()
        }
        nameMap["custom"] = customBtn
        nameRow.addView(customBtn)
        nameScroll.addView(nameRow)
        panel.addView(nameScroll)

        wakeHeading = makeModalSubHeading("Слово активации (штатный споттер, для имени «Алиса»)")
        panel.addView(wakeHeading)
        wakeRow = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL }
        listOf("alisa" to "Алиса", "yandex" to "Яндекс").forEach { (id, lbl) ->
            val pill = makeModalChoicePill(lbl, id == assistantWakePhraseState) {
                val phraseRu = if (id == "yandex") "яндекс" else "алиса"
                if (!assistantWakeAvailablePhrases.contains(phraseRu)) return@makeModalChoicePill
                assistantWakePhraseState = id
                refreshHighlights()
                postAsync(
                    "http://127.0.0.1:8080/api/config",
                    JSONObject().put("assistant", JSONObject().put("wakePhrase", id)).toString()
                )
                Toast.makeText(this, "Слово активации: $lbl", Toast.LENGTH_SHORT).show()
            }
            wakeMap[id] = pill
            wakeRow.addView(pill)
        }
        panel.addView(wakeRow)

        panel.addView(makeModalSubHeading("Голос ассистента"))
        // Catalogue of the active backend as published by the daemon; the hard-coded Gemini
        // list serves a daemon without `assistant.voices[]`.
        val voiceOptions = AssistantPersonalities.voicesFor(
            assistantProviderState,
            assistantVoiceOptions,
            fallbackGemini = AssistantPersonalities.geminiModalVoices
        )
        val voicePills = ArrayList<TextView>()
        voiceOptions.forEach { opt ->
            val id = opt.id
            val lbl = opt.label.ifBlank { id }
            val pill = makeModalChoicePill(lbl, id == assistantVoiceState) {
                assistantVoiceState = id
                assistantVoiceGenderState = opt.gender
                LiveOrbState.updateAssistantPersona(assistantNameState, id, opt.gender)
                renderOrbAssistantUi()
                refreshHighlights()
                postAsync(
                    "http://127.0.0.1:8080/api/config",
                    JSONObject().put("assistant", JSONObject().put(AssistantPersonalities.voiceKey(assistantProviderState), id)).toString()
                )
                Toast.makeText(this, "Голос: $lbl", Toast.LENGTH_SHORT).show()
            }
            voiceMap[id] = pill
            voicePills.add(pill)
        }
        // Up to 10 voices of one backend do not fit a single 646dp-wide row: wrap them.
        val voiceRows = ArrayList<LinearLayout>()
        addWrappedModalPills(voicePills, dp(690) - dp(44), voiceRows)
        voiceRows.forEach { panel.addView(it) }

        panel.addView(makeModalSubHeading("Характер ответов"))
        val promptScroll = HorizontalScrollView(this).apply {
            isHorizontalScrollBarEnabled = false
            clipChildren = false
            clipToPadding = false
        }
        val promptRow = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL }
        AssistantPersonalities.presets.forEach { (key, label, fullPrompt) ->
            val pill = makeModalChoicePill(label, key == curPromptKey) {
                curPromptKey = key
                assistantPromptState = fullPrompt
                refreshHighlights()
                postAsync(
                    "http://127.0.0.1:8080/api/config",
                    JSONObject().put("assistant", JSONObject().put("systemPrompt", fullPrompt)).toString()
                )
                Toast.makeText(this, "Характер: $label", Toast.LENGTH_SHORT).show()
            }
            promptMap[key] = pill
            promptRow.addView(pill)
        }
        promptScroll.addView(promptRow)
        panel.addView(promptScroll)

        refreshHighlights()

        val footer = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.END
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT
            ).apply { topMargin = dp(16) }
        }
        val btnDone = makeTextIconPill(R.drawable.ic_play, "Готово", gold = true) {
            closeHomeCustomizationMenu()
        }.apply {
            layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, dp(36))
        }
        footer.addView(btnDone)
        panel.addView(footer)
        presentOverlayModal(panel, firstFocusView ?: btnDone)
    }

    private fun showBlindControlsModal() {
        timersScreenRef = null
        val panel = makeModalGlassPanel(700)
        panel.addView(TextView(this).apply {
            text = "УПРАВЛЕНИЕ В СЛЕПУЮ И ГОЛОС"
            setTextColor(Color.WHITE)
            textSize = 17f
            letterSpacing = 0.05f
            typeface = Typeface.DEFAULT_BOLD
        })
        panel.addView(TextView(this).apply {
            text = "Общие настройки с веб-интерфейсом: жесты пульта работают в фоне и при выключенном ТВ, а любое нажатие глушит звонящий таймер или будильник."
            setTextColor(Color.parseColor("#94A3B8"))
            textSize = 11.5f
            setPadding(0, dp(2), 0, dp(10))
        })

        val actionLabels = mapOf(
            "assistant" to "Алиса",
            "play_pause" to "Пауза / Воспроизведение",
            "next" to "Следующий трек",
            "prev" to "Предыдущий трек",
            "mic_mute" to "Микрофон вкл/выкл",
            "stop_alarm" to "Стоп таймера/будильника",
            "led_cycle" to "Сменить подсветку",
            "bt_toggle" to "Bluetooth колонка",
            "vol_up" to "Громче",
            "vol_down" to "Тише",
            "push_to_talk" to "Рация (пока держат)",
            "launcher" to "Домой (ТВ)",
            "none" to "Ничего"
        )
        val baseCycle = StationCapabilities.inputActions
        val longCycle = (StationCapabilities.inputActions.filter { it != "none" } + listOf("push_to_talk", "none")).distinct()

        lateinit var pillEcho: TextView
        fun addCycleRow(title: CharSequence, getter: () -> String, setter: (String) -> Unit, field: String, allowPtt: Boolean = false) {
            val row = LinearLayout(this).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                    bottomMargin = dp(6)
                }
            }
            row.addView(TextView(this).apply {
                text = title
                setTextColor(Color.parseColor("#CBD5E1"))
                textSize = 12.5f
                layoutParams = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f)
            })
            val opts = if (allowPtt) longCycle else baseCycle
            lateinit var pill: TextView
            pill = makeModalChoicePill(actionLabels[getter()] ?: getter(), true) {
                val cur = getter()
                val next = opts[(opts.indexOf(cur) + 1) % opts.size]
                setter(next)
                pill.text = actionLabels[next] ?: next
                postAsync(
                    "http://127.0.0.1:8080/api/config",
                    JSONObject().put("input", JSONObject().put(field, next)).toString()
                )
            }
            row.addView(pill)
            panel.addView(row)
        }

        val echoRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                bottomMargin = dp(10)
            }
        }
        echoRow.addView(TextView(this).apply {
            text = "Защита от эха (игнорировать свой голос)"
            setTextColor(Color.WHITE)
            textSize = 13f
            typeface = Typeface.DEFAULT_BOLD
            layoutParams = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f)
        })
        pillEcho = makeModalChoicePill(if (astEchoGuardState) "Вкл" else "Выкл", true) {
            astEchoGuardState = !astEchoGuardState
            pillEcho.text = if (astEchoGuardState) "Вкл" else "Выкл"
            postAsync(
                "http://127.0.0.1:8080/api/config",
                JSONObject().put("assistant", JSONObject().put("echoGuard", astEchoGuardState)).toString()
            )
        }
        echoRow.addView(pillEcho)
        panel.addView(echoRow)

        val bargeRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                bottomMargin = dp(10)
            }
        }
        bargeRow.addView(TextView(this).apply {
            text = "Голосовое перебивание"
            setTextColor(Color.parseColor("#CBD5E1"))
            textSize = 12.5f
            layoutParams = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f)
        })
        lateinit var pillBarge: TextView
        val bargeModes = listOf("commands", "off", "full")
        val bargeLabels = arrayOf("По имени и командам", "Выключено", "На любую речь (бэта)")
        fun bargeLabel() = bargeLabels[bargeModes.indexOf(astVoiceBargeInMode).coerceAtLeast(0)]
        pillBarge = makeModalChoicePill(bargeLabel(), true) {
            AlertDialog.Builder(this)
                .setTitle("Голосовое перебивание")
                .setSingleChoiceItems(bargeLabels, bargeModes.indexOf(astVoiceBargeInMode).coerceAtLeast(0)) { dialog, which ->
                    astVoiceBargeInMode = bargeModes[which]
                    pillBarge.text = bargeLabel()
                    postAsync(
                        "http://127.0.0.1:8080/api/config",
                        JSONObject().put("assistant", JSONObject().put("voiceBargeInMode", astVoiceBargeInMode)).toString()
                    )
                    dialog.dismiss()
                }
                .setNegativeButton("Отмена", null)
                .show()
        }
        bargeRow.addView(pillBarge)
        panel.addView(bargeRow)

        addCycleRow("Пульт: Алиса (1 нажатие)", { remoteShortState }, { remoteShortState = it }, "remoteShort")
        addCycleRow("Пульт: Алиса (2x тап)", { remoteDoubleState }, { remoteDoubleState = it }, "remoteDouble")
        addCycleRow("Пульт: Алиса (удержание)", { remoteLongState }, { remoteLongState = it }, "remoteLong", allowPtt = true)
        addCycleRow("Пульт: Play/Pause (2x тап)", { remotePlayDoubleState }, { remotePlayDoubleState = it }, "remotePlayDouble")
        addCycleRow(
            SpriteIcons.makeInlineText(this, listOf(0 to "Пульт: ", R.drawable.ic_sp_arrow_left to " (удержание)"), 13),
            { remoteLeftLongState },
            { remoteLeftLongState = it },
            "remoteLeftLong"
        )
        addCycleRow(
            SpriteIcons.makeInlineText(this, listOf(0 to "Пульт: ", R.drawable.ic_sp_arrow_right to " (удержание)"), 13),
            { remoteRightLongState },
            { remoteRightLongState = it },
            "remoteRightLong"
        )
        addCycleRow("Пульт: Назад (удержание)", { remoteBackLongState }, { remoteBackLongState = it }, "remoteBackLong")

        val footer = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.END
            layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                topMargin = dp(10)
            }
        }
        val btnDone = TextView(this).apply {
            text = "Готово"
            setTextColor(Color.parseColor("#090D16"))
            textSize = 12.5f
            typeface = Typeface.DEFAULT_BOLD
            setPadding(dp(20), dp(8), dp(20), dp(8))
            setBackgroundResource(R.drawable.bg_pill_gold)
            isFocusable = true
            isClickable = true
            setOnClickListener { closeHomeCustomizationMenu() }
        }
        footer.addView(btnDone)
        panel.addView(footer)
        presentOverlayModal(panel, pillEcho)
    }

    private fun showKeyboardModal() {
        timersScreenRef = null
        val panel = makeModalGlassPanel(620)
        panel.addView(TextView(this).apply {
            text = "ВИРТУАЛЬНАЯ КЛАВИАТУРА"
            setTextColor(Color.WHITE)
            textSize = 17f
            letterSpacing = 0.05f
            typeface = Typeface.DEFAULT_BOLD
        })
        panel.addView(TextView(this).apply {
            text = "Экранная клавиатура OpenStation для поиска и ввода текста с пульта ДУ в любом ТВ-приложении."
            setTextColor(Color.parseColor("#94A3B8"))
            textSize = 12f
            setPadding(0, dp(4), 0, dp(12))
        })

        val tvStatus = TextView(this).apply {
            text = "Проверяю состояние клавиатуры…"
            setTextColor(Color.parseColor("#E2E8F0"))
            textSize = 13f
            setPadding(dp(12), dp(10), dp(12), dp(10))
            setBackgroundColor(Color.parseColor("#18FFFFFF"))
            layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                bottomMargin = dp(12)
            }
        }
        panel.addView(tvStatus)

        fun applyStatusJson(obj: JSONObject?) {
            if (obj == null) {
                val cur = try { Settings.Secure.getString(contentResolver, Settings.Secure.DEFAULT_INPUT_METHOD).orEmpty() } catch (_: Throwable) { "" }
                tvStatus.text = "Текущая клавиатура: ${cur.ifBlank { "не выбрана" }}\nПоказ с пультом: локальная проверка"
                return
            }
            val inst = obj.optBoolean("installed", false)
            val en = obj.optBoolean("enabled", false)
            val sel = obj.optBoolean("selected", false)
            val hard = obj.optBoolean("showWithHardKeyboard", false)
            val def = obj.optString("defaultIme", "")
            val stateLine = when {
                !inst -> "OpenStation Клавиатура не найдена (нажмите «Включить» или обновите прошивку через OTA)"
                sel && en && hard -> "Активна: OpenStation Клавиатура (отображается с пультом и виртуальным пультом)"
                else -> "Установлена, но требует активации (сейчас: ${def.ifBlank { "не выбрана" }})"
            }
            tvStatus.text = "$stateLine\nВключена: ${if (en) "да" else "нет"} · По умолчанию: ${if (sel) "да" else "нет"} · При пульте: ${if (hard) "да" else "нет"}"
        }

        fun queryImeStatus(activate: Boolean) {
            thread(isDaemon = true) {
                var parsed: JSONObject? = null
                try {
                    val conn = (java.net.URL("http://127.0.0.1:8080/api/system/ime").openConnection() as java.net.HttpURLConnection).apply {
                        connectTimeout = 1500
                        readTimeout = if (activate) 8000 else 2000
                        requestMethod = if (activate) "POST" else "GET"
                        if (activate) {
                            doOutput = true
                            setRequestProperty("Content-Type", "application/json")
                            outputStream.use { it.write("{}".toByteArray()) }
                        }
                    }
                    val code = conn.responseCode
                    val body = (if (code in 200..299) conn.inputStream else conn.errorStream)?.bufferedReader()?.use { it.readText() }
                    conn.disconnect()
                    if (!body.isNullOrBlank()) parsed = JSONObject(body)
                } catch (_: Throwable) {}
                runOnUiThread {
                    applyStatusJson(parsed)
                    if (activate && parsed != null) {
                        val ok = parsed.optBoolean("ok", false)
                        Toast.makeText(
                            this,
                            if (ok) "Клавиатура OpenStation активирована" else "OpenStationIME не установлена — запустите OTA-восстановление",
                            Toast.LENGTH_SHORT
                        ).show()
                    }
                }
            }
        }

        lateinit var btnActivate: TextView
        btnActivate = makeModalChoicePill("Включить OpenStation Клавиатуру", true) {
            tvStatus.text = "Активация OpenStation Клавиатуры…"
            queryImeStatus(activate = true)
        }
        val rowActions = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                bottomMargin = dp(8)
            }
        }
        rowActions.addView(btnActivate)
        val btnSysIme = makeModalChoicePill("Язык и ввод ТВ", false) {
            closeHomeCustomizationMenu()
            openSettingsIntent(Settings.ACTION_INPUT_METHOD_SETTINGS, "com.android.tv.settings")
        }
        (btnSysIme.layoutParams as? LinearLayout.LayoutParams ?: LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT
        )).apply { marginStart = dp(8) }.also { btnSysIme.layoutParams = it }
        rowActions.addView(btnSysIme)
        panel.addView(rowActions)

        val footer = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.END
            layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                topMargin = dp(8)
            }
        }
        val btnDone = TextView(this).apply {
            text = "Готово"
            setTextColor(Color.parseColor("#090D16"))
            textSize = 12.5f
            typeface = Typeface.DEFAULT_BOLD
            setPadding(dp(20), dp(8), dp(20), dp(8))
            setBackgroundResource(R.drawable.bg_pill_gold)
            isFocusable = true
            isClickable = true
            setOnClickListener { closeHomeCustomizationMenu() }
        }
        footer.addView(btnDone)
        panel.addView(footer)
        presentOverlayModal(panel, btnActivate)
        queryImeStatus(activate = false)
    }

    private fun showTimersModal() {
        val screen = TimersScreen(
            this,
            post = { path, body ->
                thread(isDaemon = true) {
                    httpPostJson("http://127.0.0.1:8080$path", body)
                    pollDaemonStatus()
                }
            },
            onClose = { closeHomeCustomizationMenu() }
        ).apply {
            layoutParams = FrameLayout.LayoutParams(
                dp(820),
                dp(450),
                Gravity.CENTER
            )
        }
        presentOverlayModal(screen, null)
        timersScreenRef = screen
        screen.update(lastTimersJson, lastTimersFetchedMs, lastAlarmsJson, lastRingingAlarmJson)
        screen.focusFirst()
        thread(isDaemon = true) { pollDaemonStatus() }
    }

    // -----------------------------------------------------------------------------------------
    // ANCHORED APP CONTEXT MENU + REORDER + HIDE + UNINSTALL + LIQUID GLASS APP INFO
    // -----------------------------------------------------------------------------------------
    private fun showAnchoredAppMenu(app: AppEntry, anchor: View) {
        if (!::appContextOverlay.isInitialized || !::rootFrame.isInitialized) return
        appContextOverlay.removeAllViews()
        appContextOverlay.tag = app.pkg

        val scrim = View(this).apply {
            setBackgroundColor(Color.parseColor("#6602050E"))
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT
            )
        }
        appContextOverlay.addView(scrim)

        val isPinnedApps = (app.pkg == PKG_OPENSTATION_APPS)
        val isSysPkg = !app.isVirtual && try {
            val ai = packageManager.getApplicationInfo(app.pkg, 0)
            (ai.flags and ApplicationInfo.FLAG_SYSTEM) != 0
        } catch (_: Throwable) {
            false
        }

        val menuW = dp(258)
        val itemCountEst = 2 + (if (!isPinnedApps) 2 else 0) + (if (!app.isVirtual) 1 else 0)
        val menuEstH = dp(66 + itemCountEst * 42)

        val anchorLoc = IntArray(2)
        val rootLoc = IntArray(2)
        anchor.getLocationInWindow(anchorLoc)
        rootFrame.getLocationInWindow(rootLoc)
        val ax = anchorLoc[0] - rootLoc[0]
        val ay = anchorLoc[1] - rootLoc[1]
        val rootW = if (rootFrame.width > 0) rootFrame.width else resources.displayMetrics.widthPixels
        val rootH = if (rootFrame.height > 0) rootFrame.height else resources.displayMetrics.heightPixels

        val placeRightX = ax + anchor.width + dp(10)
        val placeLeftX = ax - menuW - dp(10)
        val finalX = if (placeRightX + menuW <= rootW - dp(14)) {
            placeRightX
        } else {
            placeLeftX.coerceIn(dp(14), maxOf(dp(14), rootW - menuW - dp(14)))
        }
        val finalY = (ay - dp(4)).coerceIn(dp(16), maxOf(dp(16), rootH - menuEstH - dp(16)))

        val panel = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(12), dp(12), dp(12), dp(10))
            LiquidGlassKit.applyGlass(
                this,
                radiusDp = 18f,
                baseTint = Color.parseColor("#D8090E1A"),
                focusTint = Color.parseColor("#E4121D32"),
                normalStroke = Color.parseColor("#28FFFFFF"),
                focusStroke = Color.parseColor("#8C7DB8D6"),
                refractStrength = 1.05f
            )
            elevation = dp(32).toFloat()
            isClickable = true
            layoutParams = FrameLayout.LayoutParams(
                menuW,
                ViewGroup.LayoutParams.WRAP_CONTENT
            ).apply {
                leftMargin = finalX
                topMargin = finalY
            }
        }

        val headRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(dp(4), 0, dp(4), dp(8))
        }
        val headIc = ImageView(this).apply {
            setImageDrawable(app.icon)
            scaleType = ImageView.ScaleType.FIT_CENTER
            layoutParams = LinearLayout.LayoutParams(dp(28), dp(28)).apply { marginEnd = dp(9) }
        }
        val headCol = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            layoutParams = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f)
        }
        val tvHeadTitle = TextView(this).apply {
            text = app.label
            setTextColor(Color.WHITE)
            textSize = 13f
            typeface = Typeface.DEFAULT_BOLD
            maxLines = 1
            ellipsize = TextUtils.TruncateAt.END
        }
        val tvHeadTag = TextView(this).apply {
            text = when {
                isPinnedApps -> "Закреплено первым (#1)"
                app.isVirtual -> "Встроенный модуль"
                isSysPkg -> "Системное приложение"
                else -> app.pkg
            }
            setTextColor(Color.parseColor("#94A3B8"))
            textSize = 9.5f
            maxLines = 1
            ellipsize = TextUtils.TruncateAt.END
        }
        headCol.addView(tvHeadTitle)
        headCol.addView(tvHeadTag)
        headRow.addView(headIc)
        headRow.addView(headCol)
        panel.addView(headRow)

        val div = View(this).apply {
            setBackgroundColor(Color.parseColor("#33FFFFFF"))
            layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(1)).apply {
                bottomMargin = dp(6)
            }
        }
        panel.addView(div)

        var firstBtn: View? = null
        fun addMenuAction(label: String, accentHex: String = "#F8FAFC", onAction: () -> Unit) {
            val btn = TextView(this).apply {
                text = label
                setTextColor(Color.parseColor(accentHex))
                textSize = 12.5f
                typeface = Typeface.create("sans-serif-medium", Typeface.NORMAL)
                setPadding(dp(12), dp(8), dp(12), dp(8))
                isFocusable = true
                isClickable = true
                LiquidGlassKit.applyGlass(
                    this,
                    radiusDp = 12f,
                    baseTint = Color.parseColor("#320E1526"),
                    focusTint = Color.parseColor("#90223452"),
                    normalStroke = Color.parseColor("#18FFFFFF"),
                    focusStroke = Color.parseColor("#8C7DB8D6"),
                    refractStrength = 0.75f
                )
                layoutParams = LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.WRAP_CONTENT
                ).apply {
                    bottomMargin = dp(4)
                }

                setOnClickListener {
                    closeAnchoredAppMenu(immediate = true, restoreFocus = false)
                    onAction()
                }
            }
            if (firstBtn == null) firstBtn = btn
            panel.addView(btn)
        }

        addMenuAction("Открыть", "#FFFFFFFF") {
            launchApp(app, anchor)
        }
        if (!isPinnedApps) {
            addMenuAction("Изменить место (переместить)", "#7DD3FC") {
                startReorderMode(app)
            }
            addMenuAction("Скрыть приложение", "#CBD5E1") {
                hideAppPackage(app)
            }
        }
        if (!app.isVirtual) {
            if (!isSysPkg) {
                addMenuAction("Удалить приложение", "#FCA5A5") {
                    uninstallAppEntry(app)
                }
            } else {
                addMenuAction("Параметры пакета", "#FCA5A5") {
                    try {
                        startActivity(Intent(Settings.ACTION_APPLICATION_DETAILS_SETTINGS).apply {
                            data = Uri.parse("package:${app.pkg}")
                            addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
                        })
                    } catch (_: Throwable) {}
                }
            }
        }
        addMenuAction("О приложении", "#E2E8F0") {
            showAppInfoModal(app)
        }

        appContextOverlay.addView(panel)
        appContextOpen = true
        appContextOverlay.animate().cancel()
        appContextOverlay.visibility = View.VISIBLE
        syncLayerFocusability()
        appContextOverlay.alpha = 0f
        panel.scaleX = 0.90f
        panel.scaleY = 0.90f
        appContextOverlay.animate()
            .alpha(1f)
            .setDuration(150L)
            .setInterpolator(easeOutCubic)
            .start()
        panel.animate()
            .scaleX(1f)
            .scaleY(1f)
            .setDuration(170L)
            .setInterpolator(easeOutCubic)
            .start()

        firstBtn?.requestFocus()
        handler.post { if (appContextOpen) firstBtn?.requestFocus() }
    }

    private fun closeAnchoredAppMenu(immediate: Boolean = false, restoreFocus: Boolean = true) {
        if (!::appContextOverlay.isInitialized) return
        if (!appContextOpen && appContextOverlay.visibility != View.VISIBLE) return
        val prevPkg = appContextOverlay.tag as? String
        appContextOpen = false
        syncLayerFocusability()
        if (immediate) {
            appContextOverlay.animate().cancel()
            appContextOverlay.visibility = View.GONE
            appContextOverlay.alpha = 0f
            appContextOverlay.removeAllViews()
            if (restoreFocus && prevPkg != null) focusAppTileByPkg(prevPkg)
            return
        }
        if (restoreFocus && prevPkg != null) focusAppTileByPkg(prevPkg)
        appContextOverlay.animate().cancel()
        appContextOverlay.animate()
            .alpha(0f)
            .setDuration(140L)
            .setInterpolator(easeOutCubic)
            .withEndAction {
                if (!appContextOpen) {
                    appContextOverlay.visibility = View.GONE
                    appContextOverlay.removeAllViews()
                    syncLayerFocusability()
                    if (restoreFocus && prevPkg != null && !appInfoOpen) focusAppTileByPkg(prevPkg)
                }
            }
            .start()
    }

    private fun focusAppTileByPkg(pkg: String) {
        val findView = {
            if (appsDrawerOpen) {
                drawerTileViews[pkg] ?: drawerTileViews[PKG_OPENSTATION_APPS]
            } else {
                screen1TileViews[pkg] ?: screen1TileViews[PKG_OPENSTATION_APPS]
            }
        }
        findView()?.requestFocus()
        handler.post {
            if (!appContextOpen && !appInfoOpen) {
                findView()?.requestFocus()
            }
        }
    }

    private fun startReorderMode(app: AppEntry) {
        if (app.pkg == PKG_OPENSTATION_APPS) {
            Toast.makeText(this, "Маркет приложений всегда закреплён первым", Toast.LENGTH_SHORT).show()
            return
        }
        reorderingPkg = app.pkg
        loadAndRenderApps()
        focusAppTileByPkg(app.pkg)
        Toast.makeText(this, "Перемещение: стрелки сдвинуть · OK сохранить", Toast.LENGTH_SHORT).show()
    }

    private fun moveReorderingApp(delta: Int) {
        val targetPkg = reorderingPkg ?: return
        val movable = activeAppEntries.drop(1).map { it.pkg }.toMutableList()
        val idx = movable.indexOf(targetPkg)
        if (idx < 0 || movable.size < 2) return
        val newIdx = (idx + delta).coerceIn(0, movable.lastIndex)
        if (newIdx == idx) return

        val moving = movable.removeAt(idx)
        movable.add(newIdx, moving)
        saveAppOrder(movable)
        loadAndRenderApps()
        handler.post {
            val tile = if (::appsDrawerOverlay.isInitialized && appsDrawerOverlay.visibility == View.VISIBLE) {
                drawerTileViews[targetPkg]
            } else {
                screen1TileViews[targetPkg]
            }
            tile?.requestFocus()
            tile?.parent?.requestChildFocus(tile, tile)
        }
    }

    private fun finishReorderMode() {
        val pkg = reorderingPkg ?: return
        reorderingPkg = null
        loadAndRenderApps()
        focusAppTileByPkg(pkg)
        Toast.makeText(this, "Расположение сохранено", Toast.LENGTH_SHORT).show()
    }

    private fun hideAppPackage(app: AppEntry) {
        if (app.pkg == PKG_OPENSTATION_APPS) {
            Toast.makeText(this, "Нельзя скрыть Маркет приложений", Toast.LENGTH_SHORT).show()
            return
        }
        val hidden = getHiddenAppPackages()
        hidden.add(app.pkg)
        saveHiddenAppPackages(hidden)
        loadAndRenderApps()
        focusAppTileByPkg(PKG_OPENSTATION_APPS)
        Toast.makeText(this, "«${app.label}» скрыто (вернуть можно через удерж. OK на главном экране)", Toast.LENGTH_SHORT).show()
    }

    private fun unhideAppPackage(pkg: String) {
        val hidden = getHiddenAppPackages()
        hidden.remove(pkg)
        saveHiddenAppPackages(hidden)
        loadAndRenderApps()
    }

    private fun uninstallAppEntry(app: AppEntry) {
        if (app.isVirtual) return
        Toast.makeText(this, "Удаление ${app.label}...", Toast.LENGTH_SHORT).show()
        MarketInstaller.uninstallPackage(this, app.pkg, MarketPrefs.isPreferDaemonRoot(this)) { ok, msg ->
            runOnUiThread {
                Toast.makeText(this, msg, Toast.LENGTH_SHORT).show()
                if (ok) {
                    loadAndRenderApps()
                    focusAppTileByPkg(PKG_OPENSTATION_APPS)
                }
            }
        }
    }

    private fun showHiddenAppsMenu() {
        if (!::appInfoOverlay.isInitialized) return
        appInfoOverlay.removeAllViews()

        val scrim = View(this).apply {
            setBackgroundColor(Color.parseColor("#A6030711"))
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT
            )
        }
        appInfoOverlay.addView(scrim)

        val panel = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(22), dp(18), dp(22), dp(18))
            LiquidGlassKit.applyGlass(
                this,
                radiusDp = 22f,
                baseTint = Color.parseColor("#D8080D18"),
                normalStroke = Color.parseColor("#28FFFFFF"),
                refractStrength = 1.05f
            )
            elevation = dp(34).toFloat()
            isClickable = true
            layoutParams = FrameLayout.LayoutParams(dp(480), ViewGroup.LayoutParams.WRAP_CONTENT, Gravity.CENTER)
        }
        val tvT = TextView(this).apply {
            text = "СКРЫТЫЕ ПРИЛОЖЕНИЯ"
            setTextColor(Color.WHITE)
            textSize = 16f
            typeface = Typeface.DEFAULT_BOLD
        }
        val tvS = TextView(this).apply {
            text = "Нажмите на приложение, чтобы вернуть его в список"
            setTextColor(Color.parseColor("#94A3B8"))
            textSize = 11.5f
            setPadding(0, dp(2), 0, dp(10))
        }
        panel.addView(tvT)
        panel.addView(tvS)

        val hidden = getHiddenAppPackages().toList().sorted()
        var firstFocus: View? = null
        val pm = packageManager
        for (pkg in hidden) {
            val lbl = when (pkg) {
                PKG_YANDEX_MUSIC -> "Музыка"
                PKG_RADIO -> "Радио"
                else -> try { pm.getApplicationLabel(pm.getApplicationInfo(pkg, 0)).toString() } catch (_: Throwable) { pkg }
            }
            val row = makeTextIconPill(R.drawable.ic_yaos_apps, "Вернуть: $lbl", gold = false) {
                unhideAppPackage(pkg)
                Toast.makeText(this, "«$lbl» возвращено в список", Toast.LENGTH_SHORT).show()
                closeAppInfoModal()
                if (::homeCustomOverlay.isInitialized && homeCustomOverlay.visibility == View.VISIBLE) {
                    showHomeCustomizationMenu()
                }
            }.apply {
                layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(38)).apply {
                    bottomMargin = dp(6)
                }
            }
            if (firstFocus == null) firstFocus = row
            panel.addView(row)
        }

        val btnClose = makeTextIconPill(R.drawable.ic_play, "Закрыть", gold = true) {
            closeAppInfoModal()
        }.apply {
            layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, dp(36)).apply {
                gravity = Gravity.END
                topMargin = dp(8)
            }
        }
        panel.addView(btnClose)
        appInfoOverlay.addView(panel)
        appInfoOverlay.tag = null
        appInfoOpen = true
        appInfoOverlay.visibility = View.VISIBLE
        syncLayerFocusability()
        appInfoOverlay.alpha = 1f
        (firstFocus ?: btnClose).requestFocus()
        handler.post { if (appInfoOpen) (firstFocus ?: btnClose).requestFocus() }
    }

    private fun showAppInfoModal(app: AppEntry) {
        if (!::appInfoOverlay.isInitialized) return
        appInfoOverlay.removeAllViews()
        appInfoOverlay.tag = app.pkg

        val scrim = View(this).apply {
            setBackgroundColor(Color.parseColor("#A6030711"))
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT
            )
        }
        appInfoOverlay.addView(scrim)

        val panel = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(22), dp(18), dp(22), dp(18))
            LiquidGlassKit.applyGlass(
                this,
                radiusDp = 22f,
                baseTint = Color.parseColor("#D8080D18"),
                normalStroke = Color.parseColor("#28FFFFFF"),
                refractStrength = 1.05f
            )
            elevation = dp(34).toFloat()
            isClickable = true
            layoutParams = FrameLayout.LayoutParams(dp(500), ViewGroup.LayoutParams.WRAP_CONTENT, Gravity.CENTER)
        }

        val topRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(0, 0, 0, dp(12))
        }
        val iv = ImageView(this).apply {
            setImageDrawable(app.icon)
            scaleType = ImageView.ScaleType.FIT_CENTER
            layoutParams = LinearLayout.LayoutParams(dp(52), dp(52)).apply { marginEnd = dp(14) }
        }
        val titleCol = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            layoutParams = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f)
        }
        val tvTitle = TextView(this).apply {
            text = app.label
            setTextColor(Color.WHITE)
            textSize = 18f
            typeface = Typeface.DEFAULT_BOLD
        }
        val tvPkg = TextView(this).apply {
            text = if (app.isVirtual) "Встроенный модуль OpenStation Max" else app.pkg
            setTextColor(Color.parseColor("#38BDF8"))
            textSize = 11.5f
        }
        titleCol.addView(tvTitle)
        titleCol.addView(tvPkg)
        topRow.addView(iv)
        topRow.addView(titleCol)
        panel.addView(topRow)

        val details = ArrayList<Pair<String, String>>()
        if (app.pkg == PKG_OPENSTATION_APPS) {
            details.add("Модуль" to "Маркет приложений (OPENSTATION APPS · Каталог ТВ и APK)")
            details.add("Версия" to fwVer)
            details.add("Позиция" to "Закреплён #1 в списке приложений")
        } else if (app.pkg == PKG_YANDEX_MUSIC) {
            details.add("Модуль" to "Нативный Hi-Fi плеер Яндекс Музыки")
            details.add("Версия" to fwVer)
            details.add("Режим" to "Винил · Моя волна · DSP 10-band")
        } else if (app.pkg == PKG_RADIO) {
            details.add("Модуль" to "Встроенный плеер Интернет-радио")
            details.add("Версия" to fwVer)
            details.add("Режим" to "ICY метаданные · Каталог Radio-Browser · Свои URL")
        } else {
            try {
                val pi = packageManager.getPackageInfo(app.pkg, 0)
                val ai = packageManager.getApplicationInfo(app.pkg, 0)
                val isSys = (ai.flags and ApplicationInfo.FLAG_SYSTEM) != 0
                val apkMb = try {
                    val f = java.io.File(ai.sourceDir)
                    if (f.exists()) String.format(Locale.US, "%.1f МБ", f.length() / (1024f * 1024f)) else "—"
                } catch (_: Throwable) { "—" }
                @Suppress("DEPRECATION")
                val versionCode = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) pi.longVersionCode else pi.versionCode.toLong()
                details.add("Версия" to "${pi.versionName ?: "—"} ($versionCode)")
                details.add("Тип" to if (isSys) "Системный пакет" else "Установленное APK")
                details.add("Формат" to if (app.leanback) "Android TV (Leanback)" else "Обычное Android")
                details.add("Target SDK" to "API ${ai.targetSdkVersion}")
                details.add("Размер APK" to apkMb)
            } catch (_: Throwable) {
                details.add("Пакет" to app.pkg)
            }
        }

        for ((k, v) in details) {
            val row = LinearLayout(this).apply {
                orientation = LinearLayout.HORIZONTAL
                setPadding(dp(4), dp(4), dp(4), dp(4))
            }
            val tk = TextView(this).apply {
                text = k
                setTextColor(Color.parseColor("#94A3B8"))
                textSize = 12f
                layoutParams = LinearLayout.LayoutParams(dp(120), ViewGroup.LayoutParams.WRAP_CONTENT)
            }
            val tv = TextView(this).apply {
                text = v
                setTextColor(Color.parseColor("#F1F5F9"))
                textSize = 12f
                typeface = Typeface.create("sans-serif-medium", Typeface.NORMAL)
                layoutParams = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f)
            }
            row.addView(tk)
            row.addView(tv)
            panel.addView(row)
        }

        val btnRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.END or Gravity.CENTER_VERTICAL
            setPadding(0, dp(14), 0, 0)
        }
        if (!app.isVirtual) {
            val btnSys = makeTextIconPill(R.drawable.ic_settings, "В системе", gold = false) {
                closeAppInfoModal()
                try {
                    startActivity(Intent(Settings.ACTION_APPLICATION_DETAILS_SETTINGS).apply {
                        data = Uri.parse("package:${app.pkg}")
                        addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
                    })
                } catch (_: Throwable) {}
            }.apply {
                layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, dp(36)).apply {
                    marginEnd = dp(8)
                }
            }
            btnRow.addView(btnSys)
        }
        val btnClose = makeTextIconPill(R.drawable.ic_play, "Закрыть", gold = true) {
            closeAppInfoModal()
        }.apply {
            layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, dp(36))
        }
        btnRow.addView(btnClose)
        panel.addView(btnRow)

        appInfoOverlay.addView(panel)
        appInfoOpen = true
        appInfoOverlay.animate().cancel()
        appInfoOverlay.visibility = View.VISIBLE
        syncLayerFocusability()
        appInfoOverlay.alpha = 0f
        panel.scaleX = 0.93f
        panel.scaleY = 0.93f
        appInfoOverlay.animate().alpha(1f).setDuration(170L).setInterpolator(easeOutCubic).start()
        panel.animate().scaleX(1f).scaleY(1f).setDuration(190L).setInterpolator(easeOutCubic).start()
        btnClose.requestFocus()
        handler.post { if (appInfoOpen) btnClose.requestFocus() }
    }

    private fun closeAppInfoModal(immediate: Boolean = false) {
        if (!::appInfoOverlay.isInitialized) return
        if (!appInfoOpen && appInfoOverlay.visibility != View.VISIBLE) return
        val prevPkg = appInfoOverlay.tag as? String
        appInfoOpen = false
        syncLayerFocusability()
        fun restoreFocusAfterInfo() {
            if (homeCustomOpen) {
                homeCustomOverlay.requestFocus(View.FOCUS_DOWN)
            } else if (prevPkg != null && (appsDrawerOpen || currentPage == 2)) {
                focusAppTileByPkg(prevPkg)
            }
        }
        if (immediate) {
            appInfoOverlay.animate().cancel()
            appInfoOverlay.visibility = View.GONE
            appInfoOverlay.alpha = 0f
            appInfoOverlay.removeAllViews()
            restoreFocusAfterInfo()
            return
        }
        restoreFocusAfterInfo()
        appInfoOverlay.animate().cancel()
        appInfoOverlay.animate()
            .alpha(0f)
            .setDuration(150L)
            .setInterpolator(easeOutCubic)
            .withEndAction {
                if (!appInfoOpen) {
                    appInfoOverlay.visibility = View.GONE
                    appInfoOverlay.removeAllViews()
                    syncLayerFocusability()
                    restoreFocusAfterInfo()
                }
            }
            .start()
    }

    private fun syncLayerFocusability() {
        val infoActive = appInfoOpen
        val ctxActive = appContextOpen
        val customActive = homeCustomOpen
        val drawerActive = appsDrawerOpen
        val anyOverlay = infoActive || ctxActive || customActive || drawerActive

        if (::shellCol.isInitialized) {
            shellCol.descendantFocusability =
                if (anyOverlay) ViewGroup.FOCUS_BLOCK_DESCENDANTS else ViewGroup.FOCUS_AFTER_DESCENDANTS
        }
        if (::bottomDockBar.isInitialized) {
            bottomDockBar.descendantFocusability =
                if (anyOverlay || currentPage == 0) ViewGroup.FOCUS_BLOCK_DESCENDANTS else ViewGroup.FOCUS_AFTER_DESCENDANTS
        }
        if (::appsDrawerOverlay.isInitialized) {
            appsDrawerOverlay.descendantFocusability =
                if (drawerActive && !infoActive && !ctxActive && !customActive) {
                    ViewGroup.FOCUS_AFTER_DESCENDANTS
                } else {
                    ViewGroup.FOCUS_BLOCK_DESCENDANTS
                }
        }
        if (::homeCustomOverlay.isInitialized) {
            homeCustomOverlay.descendantFocusability =
                if (customActive && !infoActive && !ctxActive) {
                    ViewGroup.FOCUS_AFTER_DESCENDANTS
                } else {
                    ViewGroup.FOCUS_BLOCK_DESCENDANTS
                }
        }
        if (::appContextOverlay.isInitialized) {
            appContextOverlay.descendantFocusability =
                if (ctxActive && !infoActive) {
                    ViewGroup.FOCUS_AFTER_DESCENDANTS
                } else {
                    ViewGroup.FOCUS_BLOCK_DESCENDANTS
                }
        }
        if (::appInfoOverlay.isInitialized) {
            appInfoOverlay.descendantFocusability =
                if (infoActive) {
                    ViewGroup.FOCUS_AFTER_DESCENDANTS
                } else {
                    ViewGroup.FOCUS_BLOCK_DESCENDANTS
                }
        }
    }

    private fun closeAllOverlays(immediate: Boolean = false) {
        closeAppInfoModal(immediate = immediate)
        closeAnchoredAppMenu(immediate = immediate, restoreFocus = false)
        closeHomeCustomizationMenu(immediate = immediate)
        closeAppsDrawer(immediate = immediate)
        syncLayerFocusability()
    }

    private fun handleOverlayBackPressed(): Boolean {
        if (appInfoOpen || (::appInfoOverlay.isInitialized && appInfoOverlay.visibility == View.VISIBLE)) {
            closeAppInfoModal()
            return true
        }
        if (appContextOpen) {
            closeAnchoredAppMenu()
            return true
        }
        if (homeCustomOpen) {
            closeHomeCustomizationMenu()
            return true
        }
        if (reorderingPkg != null) {
            finishReorderMode()
            return true
        }
        if (appsDrawerOpen) {
            closeAppsDrawer()
            return true
        }
        return false
    }

    private fun shouldArmOkLongPress(focused: View?): Boolean {
        if (reorderingPkg != null) return false
        if (appInfoOpen || appContextOpen || homeCustomOpen) return false
        if (appsDrawerOpen) {
            return findAppForView(focused) != null
        }
        if (currentPage == 0) {
            if (::eqWidgetController.isInitialized && eqWidgetController.isAdjusting()) return false
            return true
        }
        if (currentPage == 2 && (findAppForView(focused) != null || findPluginForView(focused) != null)) return true
        return false
    }

    private fun handleOkLongPress(anchor: View?) {
        anchor?.isPressed = false
        anchor?.refreshDrawableState()
        if (appsDrawerOpen) {
            val app = findAppForView(anchor ?: currentFocus) ?: return
            showAnchoredAppMenu(app, anchor ?: currentFocus ?: return)
            return
        }
        if (currentPage == 2) {
            val app = findAppForView(anchor ?: currentFocus)
            if (app != null) {
                showAnchoredAppMenu(app, anchor ?: currentFocus ?: return)
                return
            }
            val plugin = findPluginForView(anchor ?: currentFocus)
            if (plugin != null) {
                showPluginDetails(plugin)
                return
            }
        }
        if (currentPage == 0 && !homeCustomOpen) {
            showHomeCustomizationMenu()
        }
    }

    private fun findPluginForView(v: View?): PluginItem? {
        val id = (v?.tag as? String)?.takeIf { it.startsWith("plugin:") }?.removePrefix("plugin:") ?: return null
        return pluginItemsById[id]
    }

    private fun findAppForView(v: View?): AppEntry? {
        val pkg = v?.tag as? String ?: return null
        return activeAppEntries.firstOrNull { it.pkg == pkg }
    }

    private fun findLastFocusableIn(root: ViewGroup): View? {
        for (i in root.childCount - 1 downTo 0) {
            val child = root.getChildAt(i) ?: continue
            if (child.visibility != View.VISIBLE) continue
            if (child is ViewGroup) {
                findLastFocusableIn(child)?.let { return it }
            }
            if (child.isFocusable) return child
        }
        return null
    }

    private fun focusFirstVisibleHomeWidget(): Boolean {
        if (::eqWidgetController.isInitialized && eqWidgetController.rootCard.visibility == View.VISIBLE) {
            eqWidgetController.focusDefault()
            return true
        }
        if (::wBtCard.isInitialized && wBtCard.visibility == View.VISIBLE) {
            wBtCard.requestFocus()
            return true
        }
        if (::wWeatherCard.isInitialized && wWeatherCard.visibility == View.VISIBLE) {
            wWeatherCard.requestFocus()
            return true
        }
        if (::wRemoteCard.isInitialized && wRemoteCard.visibility == View.VISIBLE) {
            wRemoteCard.requestFocus()
            return true
        }
        return false
    }

    private fun nudgeView(v: View?, dx: Float, dy: Float) {
        if (v == null) return
        v.animate().cancel()
        v.animate()
            .translationXBy(dx)
            .translationYBy(dy)
            .setDuration(90L)
            .setInterpolator(easeOutCubic)
            .withEndAction {
                v.animate()
                    .translationXBy(-dx)
                    .translationYBy(-dy)
                    .setDuration(160L)
                    .setInterpolator(easeOutCubic)
                    .start()
            }
            .start()
    }

    private fun postAsync(url: String, jsonBody: String) {
        thread(isDaemon = true) { httpPostJson(url, jsonBody) }
    }

    private fun httpPostJson(url: String, jsonBody: String) {
        try {
            val conn = (URL(url).openConnection() as HttpURLConnection).apply {
                requestMethod = "POST"
                doOutput = true
                connectTimeout = 900
                readTimeout = 900
                setRequestProperty("Content-Type", "application/json")
            }
            conn.outputStream.use { it.write(jsonBody.toByteArray(Charsets.UTF_8)) }
            conn.responseCode
            conn.disconnect()
        } catch (_: Throwable) {}
    }
}
