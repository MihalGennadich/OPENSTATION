package com.openstation.launcher

import android.annotation.TargetApi
import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.Service
import android.bluetooth.BluetoothAdapter
import android.bluetooth.BluetoothClass
import android.bluetooth.BluetoothDevice
import android.bluetooth.BluetoothProfile
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.content.pm.PackageManager
import android.provider.Settings
import android.media.AudioAttributes
import android.media.AudioFocusRequest
import android.media.AudioManager
import android.media.audiofx.BassBoost
import android.media.audiofx.DynamicsProcessing
import android.media.audiofx.Equalizer
import android.media.audiofx.Visualizer
import android.os.Build
import android.os.Handler
import android.os.HandlerThread
import android.os.IBinder
import android.os.Looper
import android.os.PowerManager
import android.os.SystemClock
import android.util.Log
import android.view.KeyEvent
import android.widget.Toast
import org.json.JSONObject
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.HttpURLConnection
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.URL
import java.nio.ByteBuffer
import java.nio.ByteOrder
import kotlin.concurrent.thread
import kotlin.math.ln
import kotlin.math.max
import kotlin.math.min
import kotlin.math.sqrt

class StationAudioService : Service() {

    companion object {
        private const val TAG = "StationAudioSvc"
        private const val CHANNEL_ID = "openstation_hw_channel"
        private const val NOTIF_ID = 1001
        private const val ACTION_VOLUME_CHANGED = "android.media.VOLUME_CHANGED_ACTION"
        private const val ACTION_STREAM_MUTE_CHANGED = "android.media.STREAM_MUTE_CHANGED_ACTION"
        private const val EXTRA_VOLUME_STREAM_TYPE = "android.media.EXTRA_VOLUME_STREAM_TYPE"
        const val ACTION_SET_EQ = "com.openstation.launcher.SET_EQ"
        const val EXTRA_PRESET = "preset"
        const val ACTION_MUSIC_CMD = "com.openstation.launcher.SERVICE_MUSIC_CMD"

        @Volatile
        var instance: StationAudioService? = null
            private set

        @Volatile
        var currentPreset: String = "balanced"
            private set

        @Volatile
        var eqBackend: String = "init"
            private set

        @Volatile
        var visualizerActive: Boolean = false
            private set

        @Volatile
        var isLauncherForeground: Boolean = false
            private set

        fun setLauncherForegroundState(fg: Boolean) {
            isLauncherForeground = fg
            instance?.overlayManager?.setLauncherForeground(fg)
        }

        fun ensureStarted(context: Context) {
            try {
                val i = Intent(context, StationAudioService::class.java)
                context.startForegroundService(i)
            } catch (t: Throwable) {
                Log.w(TAG, "startForegroundService failed: ${t.message}")
            }
        }
    }

    @Volatile
    private var running = false
    @Volatile
    private var lastRemoteVolCmdMs = 0L
    @Volatile
    private var initialMusicPushed = false
    private lateinit var audioManager: AudioManager
    private val panel by lazy { PanelBridge(this) }
    private val localSpeech by lazy { LocalSpeech(this) }
    lateinit var musicPlayer: YandexMusicPlayer
        private set
    lateinit var radioPlayer: RadioPlayer
        private set
    private var udpSocket: DatagramSocket? = null
    private var specUdpSocket: DatagramSocket? = null
    private var dynProc: Any? = null
    private var dynHasFullDsp: Boolean = false
    private var legacyEq: Equalizer? = null
    private var legacyBass: BassBoost? = null
    private var visualizer: Visualizer? = null
    private val visualizerLock = Any()
    private val handler = Handler(Looper.getMainLooper())
    private var wakeLock: PowerManager.WakeLock? = null
    private var overlayManager: AliceOverlayManager? = null
    private var volumeOverlayManager: VolumeOverlayManager? = null
    var bleRemoteManager: BleRemoteManager? = null
        private set
    private var remoteVoiceCapture: RemoteVoiceCapture? = null
    @Volatile
    private var lastBtEventMs = 0L
    @Volatile
    private var lastBtEventKind = ""
    @Volatile
    private var pendingBtDiscoverableSec = 0
    @Volatile
    private var pendingBtDiscoverableUntilMs = 0L
    @Volatile
    private var a2dpSinkProxy: BluetoothProfile? = null
    @Volatile
    private var a2dpSinkRequested = false
    @Volatile
    private var a2dpModeEnabled = false
    @Volatile
    private var a2dpDeviceName = ""
    @Volatile
    private var zeroSpectrumSent = false
    @Volatile
    private var lastStationVolChangeMs = 0L
    @Volatile
    private var lastStationVolIdx = -1
    @Volatile
    private var lastBtPhoneVolMs = 0L
    @Volatile
    private var lastBtPhoneTargetIdx = -1
    @Volatile
    private var pendingPhoneVolPercent = -1
    @Volatile
    private var pendingPhoneVolMax = 100
    private val volPushLock = Any()
    private var volPushThread: HandlerThread? = null
    private var volPushHandler: Handler? = null
    private val pendingVolPush = Runnable {
        if (running) pushVolumeStateToDaemon(showOsd = true)
    }
    private val pendingPhoneVolPush = Runnable {
        if (running) {
            val pct = pendingPhoneVolPercent
            val maxV = pendingPhoneVolMax
            if (pct >= 0) {
                synchronized(volPushLock) {
                    postVolumeStateLocked(pct = pct, maxVol = maxV, showOsd = true, source = "bt_phone")
                }
            }
        }
    }

    private fun recordStationVolumeChange(idx: Int) {
        lastStationVolIdx = idx
        lastStationVolChangeMs = SystemClock.elapsedRealtime()
    }

    private fun ensureSystemStreamMatchesMusic(musicIdx: Int, musicMax: Int, muted: Boolean) {
        if (muted) return
        try {
            val sysMax = max(1, audioManager.getStreamMaxVolume(AudioManager.STREAM_SYSTEM))
            val targetSys = BtVolumeSyncPolicy.scaleStreamIndex(musicIdx, musicMax, sysMax)
            if (audioManager.getStreamVolume(AudioManager.STREAM_SYSTEM) != targetSys) {
                audioManager.setStreamVolume(AudioManager.STREAM_SYSTEM, targetSys, 0)
            }
        } catch (_: Throwable) {}
    }

    private fun syncCurrentMusicToSystemStream() {
        try {
            val cur = audioManager.getStreamVolume(AudioManager.STREAM_MUSIC)
            val maxV = max(1, audioManager.getStreamMaxVolume(AudioManager.STREAM_MUSIC))
            val muted = audioManager.isStreamMute(AudioManager.STREAM_MUSIC)
            ensureSystemStreamMatchesMusic(cur, maxV, muted)
        } catch (_: Throwable) {}
    }

    private fun applyStreamVolumeUniform(targetIdx: Int, maxV: Int, flags: Int, unmuteIfPositive: Boolean = true) {
        audioManager.setStreamVolume(AudioManager.STREAM_MUSIC, targetIdx, flags)
        if (unmuteIfPositive && targetIdx > 0 && audioManager.isStreamMute(AudioManager.STREAM_MUSIC)) {
            audioManager.adjustStreamVolume(AudioManager.STREAM_MUSIC, AudioManager.ADJUST_UNMUTE, 0)
        }
        val mutedNow = targetIdx <= 0 && audioManager.isStreamMute(AudioManager.STREAM_MUSIC)
        ensureSystemStreamMatchesMusic(targetIdx, maxV, mutedNow)
    }

    private val btVolumeReceiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context?, intent: Intent?) {
            if (intent?.action != BtVolumeSyncPolicy.ACTION_AVRCP_VOLUME_EVENT) return
            val rawVol = intent.getIntExtra(BtVolumeSyncPolicy.EXTRA_AVRCP_VOLUME, -1)
            if (rawVol !in 0..BtVolumeSyncPolicy.AVRCP_MAX_VOLUME) return
            try {
                val maxV = max(1, audioManager.getStreamMaxVolume(AudioManager.STREAM_MUSIC))
                val cur = audioManager.getStreamVolume(AudioManager.STREAM_MUSIC)
                val muted = audioManager.isStreamMute(AudioManager.STREAM_MUSIC)
                val nowMs = SystemClock.elapsedRealtime()
                val decision = BtVolumeSyncPolicy.resolveIncomingAvrcpVolume(
                    rawVol = rawVol,
                    currentIdx = cur,
                    maxVol = maxV,
                    muted = muted,
                    nowMs = nowMs,
                    lastStationChangeMs = lastStationVolChangeMs,
                    lastStationIdx = lastStationVolIdx,
                    systemMax = max(1, audioManager.getStreamMaxVolume(AudioManager.STREAM_SYSTEM))
                ) ?: return

                lastBtPhoneTargetIdx = decision.streamIndex
                lastBtPhoneVolMs = nowMs
                if (cur != decision.streamIndex || (decision.streamIndex > 0 && muted)) {
                    applyStreamVolumeUniform(decision.streamIndex, maxV, 0, unmuteIfPositive = true)
                } else {
                    ensureSystemStreamMatchesMusic(decision.streamIndex, maxV, muted = false)
                }
                volumeOverlayManager?.showVolume(decision.percent, decision.percent <= 0)
                pendingPhoneVolPercent = decision.percent
                pendingPhoneVolMax = maxV
                val h = volPushHandler
                if (h != null) {
                    h.removeCallbacks(pendingPhoneVolPush)
                    h.post(pendingPhoneVolPush)
                } else {
                    thread(name = "BtPhoneVolPush", isDaemon = true) {
                        pendingPhoneVolPush.run()
                    }
                }
                Log.d(TAG, "BT phone AVRCP vol=$rawVol/127 -> idx=${decision.streamIndex}/$maxV (${decision.percent}%)")
            } catch (t: Throwable) {
                Log.w(TAG, "BT volume sync error: ${t.message}")
            }
        }
    }

    private val bandFreqs = floatArrayOf(31f, 62f, 125f, 250f, 500f, 1000f, 2000f, 4000f, 8000f, 16000f)

    private val btEventReceiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context?, intent: Intent?) {
            if (!checkBluetoothPermission()) return
            val action = intent?.action ?: return
            if (action == BluetoothAdapter.ACTION_STATE_CHANGED || action == BluetoothAdapter.ACTION_SCAN_MODE_CHANGED) {
                if (action == BluetoothAdapter.ACTION_STATE_CHANGED) {
                    val state = intent.getIntExtra(BluetoothAdapter.EXTRA_STATE, BluetoothAdapter.ERROR)
                    if (state == BluetoothAdapter.STATE_ON) {
                        val ad = BluetoothAdapter.getDefaultAdapter()
                        if (ad != null) ensureA2dpSinkProxy(ad)
                        if (pendingBtDiscoverableSec > 0 &&
                            SystemClock.elapsedRealtime() < pendingBtDiscoverableUntilMs
                        ) {
                            val dur = pendingBtDiscoverableSec
                            pendingBtDiscoverableSec = 0
                            ad?.let {
                                applyA2dpProfileEnabled(it, true)
                                applyDiscoverableNow(it, dur)
                            }
                        }
                    }
                }
                thread(isDaemon = true) { syncBluetoothAdapterState() }
                return
            }
            val dev = intent.getParcelableExtra<BluetoothDevice>(BluetoothDevice.EXTRA_DEVICE)
            val devName = try { dev?.name ?: "Устройство" } catch (_: Throwable) { "Устройство" }
            val devType = try { dev?.type ?: BluetoothDevice.DEVICE_TYPE_UNKNOWN } catch (_: Throwable) { BluetoothDevice.DEVICE_TYPE_UNKNOWN }
            val devMajor = try { dev?.bluetoothClass?.majorDeviceClass ?: 0 } catch (_: Throwable) { 0 }
            if (bleRemoteManager?.isYandexRemoteName(devName) == true ||
                devType == BluetoothDevice.DEVICE_TYPE_LE ||
                devMajor == BluetoothClass.Device.Major.PERIPHERAL
            ) {
                return
            }

            val evKind = when (action) {
                BluetoothDevice.ACTION_ACL_CONNECTED -> "connected"
                BluetoothDevice.ACTION_ACL_DISCONNECTED -> "disconnected"
                "android.bluetooth.a2dp-sink.profile.action.CONNECTION_STATE_CHANGED" -> {
                    when (intent.getIntExtra(BluetoothProfile.EXTRA_STATE, -1)) {
                        BluetoothProfile.STATE_CONNECTED -> {
                            a2dpModeEnabled = true
                            a2dpDeviceName = devName
                            getSharedPreferences("openstation_bt", Context.MODE_PRIVATE)
                                .edit().putBoolean("a2dp_enabled", true).apply()
                            syncCurrentMusicToSystemStream()
                            "connected"
                        }
                        BluetoothProfile.STATE_DISCONNECTED -> {
                            a2dpDeviceName = ""
                            thread(isDaemon = true) { syncBluetoothAdapterState() }
                            "disconnected"
                        }
                        else -> ""
                    }
                }
                else -> ""
            }
            if (evKind.isEmpty()) return
            val nowMs = SystemClock.elapsedRealtime()
            if (evKind == lastBtEventKind && (nowMs - lastBtEventMs) < 1200L) return
            lastBtEventKind = evKind
            lastBtEventMs = nowMs

            if (evKind == "connected") {
                volumeOverlayManager?.showToastPill("BLUETOOTH ПОДКЛЮЧЁН", "$devName · Станция готова к воспроизведению", "#10D281", 3200L)
            } else {
                volumeOverlayManager?.showToastPill("BLUETOOTH ОТКЛЮЧЁН", devName, "#F87171", 2600L)
            }
            thread(isDaemon = true) {
                postJsonToDaemon("/api/bluetooth/device_event", JSONObject().put("event", evKind).put("device", devName))
            }
        }
    }

    private val screenStateReceiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context?, intent: Intent?) {
            val act = intent?.action ?: return
            val awake = when (act) {
                Intent.ACTION_SCREEN_ON -> true
                Intent.ACTION_SCREEN_OFF -> false
                else -> return
            }
            if (!awake) {
                pauseMediaForSleep()
            }
            reportScreenStateToDaemon(awake)
        }
    }

    private fun reportScreenStateToDaemon(awake: Boolean) {
        thread(isDaemon = true) {
            postJsonToDaemon("/api/system/screen_state", JSONObject().put("awake", awake))
        }
    }

    private fun pauseMediaForSleep() {
        radioPlayer.pause()
        musicPlayer.pause()
        try {
            if (audioManager.isMusicActive) {
                val now = SystemClock.uptimeMillis()
                audioManager.dispatchMediaKeyEvent(KeyEvent(now, now, KeyEvent.ACTION_DOWN, KeyEvent.KEYCODE_MEDIA_PAUSE, 0))
                audioManager.dispatchMediaKeyEvent(KeyEvent(now, now + 15L, KeyEvent.ACTION_UP, KeyEvent.KEYCODE_MEDIA_PAUSE, 0))
                val attrs = AudioAttributes.Builder()
                    .setUsage(AudioAttributes.USAGE_MEDIA)
                    .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC)
                    .build()
                val req = AudioFocusRequest.Builder(AudioManager.AUDIOFOCUS_GAIN)
                    .setAudioAttributes(attrs)
                    .setOnAudioFocusChangeListener {}
                    .build()
                audioManager.requestAudioFocus(req)
                Handler(Looper.getMainLooper()).postDelayed({
                    try {
                        audioManager.abandonAudioFocusRequest(req)
                    } catch (_: Throwable) {}
                }, 400L)
            }
        } catch (_: Throwable) {}
    }

    private val volumeReceiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context?, intent: Intent?) {
            val stream = intent?.getIntExtra(EXTRA_VOLUME_STREAM_TYPE, -1) ?: -1
            if (stream == AudioManager.STREAM_MUSIC || stream == -1) {
                val nowMs = SystemClock.elapsedRealtime()
                val fromDaemon = (nowMs - lastRemoteVolCmdMs) < 900L
                if (fromDaemon) return
                val cur = audioManager.getStreamVolume(AudioManager.STREAM_MUSIC)
                val maxV = max(1, audioManager.getStreamMaxVolume(AudioManager.STREAM_MUSIC))
                val muted = audioManager.isStreamMute(AudioManager.STREAM_MUSIC)
                if ((nowMs - lastBtPhoneVolMs) < 900L && cur == lastBtPhoneTargetIdx) return
                recordStationVolumeChange(cur)
                ensureSystemStreamMatchesMusic(cur, maxV, muted)
                showCurrentVolumeOverlay()
                val h = volPushHandler
                if (h != null) {
                    h.removeCallbacks(pendingVolPush)
                    h.postDelayed(pendingVolPush, 25L)
                } else {
                    thread(isDaemon = true) {
                        pushVolumeStateToDaemon(showOsd = true)
                    }
                }
            }
        }
    }

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onCreate() {
        super.onCreate()
        instance = this
        audioManager = getSystemService(AudioManager::class.java)
        musicPlayer = YandexMusicPlayer(this)
        radioPlayer = RadioPlayer(this) { act -> handleRadioTransport(act) }
        musicPlayer.onActivationRequested = { radioPlayer.stopSilently() }
        radioPlayer.onActivationRequested = { musicPlayer.yieldToOtherPlayer() }
        AliceOrbFrames.preloadAsync(this)
        overlayManager = AliceOverlayManager(this).apply {
            setLauncherForeground(isLauncherForeground)
            start()
        }
        volumeOverlayManager = VolumeOverlayManager(this).apply { start() }
        bleRemoteManager = BleRemoteManager(this)
        remoteVoiceCapture = RemoteVoiceCapture(this) { bleRemoteManager?.findTargetDevice() }
        a2dpModeEnabled = try {
            getSharedPreferences("openstation_bt", Context.MODE_PRIVATE).getBoolean("a2dp_enabled", false)
        } catch (_: Throwable) { false }
        try {
            BluetoothAdapter.getDefaultAdapter()?.let { ensureA2dpSinkProxy(it) }
        } catch (_: Throwable) {}
        bleRemoteManager?.startReconnect()
        startForegroundNotification()
        running = true
        volPushThread = HandlerThread("StationVolPush").apply { start() }.also {
            volPushHandler = Handler(it.looper)
        }
        try {
            val vf = IntentFilter().apply {
                addAction(ACTION_VOLUME_CHANGED)
                addAction(ACTION_STREAM_MUTE_CHANGED)
            }
            registerReceiverCompat(volumeReceiver, vf, exported = true)
        } catch (t: Throwable) {
            Log.w(TAG, "register volumeReceiver failed: ${t.message}")
        }
        try {
            val bf = IntentFilter().apply {
                addAction(BluetoothDevice.ACTION_ACL_CONNECTED)
                addAction(BluetoothDevice.ACTION_ACL_DISCONNECTED)
                addAction("android.bluetooth.a2dp-sink.profile.action.CONNECTION_STATE_CHANGED")
                addAction(BluetoothAdapter.ACTION_STATE_CHANGED)
                addAction(BluetoothAdapter.ACTION_SCAN_MODE_CHANGED)
            }
            registerReceiverCompat(btEventReceiver, bf, exported = true)
        } catch (t: Throwable) {
            Log.w(TAG, "register btEventReceiver failed: ${t.message}")
        }
        try {
            registerReceiverCompat(
                btVolumeReceiver, IntentFilter(BtVolumeSyncPolicy.ACTION_AVRCP_VOLUME_EVENT), exported = false
            )
        } catch (t: Throwable) {
            Log.w(TAG, "register btVolumeReceiver failed: ${t.message}")
        }
        try {
            val sf = IntentFilter().apply {
                addAction(Intent.ACTION_SCREEN_ON)
                addAction(Intent.ACTION_SCREEN_OFF)
            }
            registerReceiverCompat(screenStateReceiver, sf, exported = true)
            val pm = getSystemService(PowerManager::class.java)
            if (pm != null) reportScreenStateToDaemon(pm.isInteractive)
        } catch (t: Throwable) {
            Log.w(TAG, "register screenStateReceiver failed: ${t.message}")
        }
        initEqualizer()
        applyEqPreset(currentPreset)
        startUdpCommandLoop()
        startVisualizerLoop()
        startVolumeSyncLoop()
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        when (intent?.action) {
            ACTION_SET_EQ -> {
                val preset = intent.getStringExtra(EXTRA_PRESET) ?: "balanced"
                applyEqPreset(preset)
            }
            ACTION_MUSIC_CMD -> {
                val cmd = intent.getStringExtra("cmd") ?: ""
                when (cmd) {
                    "play_my_wave" -> musicPlayer.playMyWave(
                        intent.getStringExtra("mood") ?: "any",
                        intent.getStringExtra("seed") ?: "",
                        openUiOnAuthNeeded = true
                    )
                    "play_query" -> musicPlayer.playQuery(intent.getStringExtra("query") ?: "")
                    "action" -> handleMusicAction(intent.getStringExtra("action") ?: "")
                    "oauth" -> musicPlayer.setOAuthToken(
                        intent.getStringExtra("token") ?: "",
                        intent.getBooleanExtra("autoPlay", false)
                    )
                }
            }
        }
        return START_STICKY
    }

    override fun onDestroy() {
        running = false
        panel.close()
        localSpeech.close()
        dspHandler.removeCallbacksAndMessages(null)
        dspThread.quitSafely()
        bleRemoteManager?.stopReconnect()
        if (instance === this) instance = null
        try { overlayManager?.stop() } catch (_: Throwable) {}
        overlayManager = null
        try { volumeOverlayManager?.stop() } catch (_: Throwable) {}
        volumeOverlayManager = null
        try { remoteVoiceCapture?.close() } catch (_: Throwable) {}
        remoteVoiceCapture = null
        try { bleRemoteManager?.release() } catch (_: Throwable) {}
        bleRemoteManager = null
        try { unregisterReceiver(volumeReceiver) } catch (_: Throwable) {}
        try { unregisterReceiver(btEventReceiver) } catch (_: Throwable) {}
        try { unregisterReceiver(btVolumeReceiver) } catch (_: Throwable) {}
        try { unregisterReceiver(screenStateReceiver) } catch (_: Throwable) {}
        try { volPushHandler?.removeCallbacks(pendingVolPush) } catch (_: Throwable) {}
        try { volPushHandler?.removeCallbacks(pendingPhoneVolPush) } catch (_: Throwable) {}
        try { volPushThread?.quitSafely() } catch (_: Throwable) {}
        volPushHandler = null
        volPushThread = null
        try { udpSocket?.close() } catch (_: Throwable) {}
        try { specUdpSocket?.close() } catch (_: Throwable) {}
        specUdpSocket = null
        try { musicPlayer.release() } catch (_: Throwable) {}
        try { radioPlayer.release() } catch (_: Throwable) {}
        synchronized(dspGuard) { releaseEffects() }
        synchronized(visualizerLock) {
            try { visualizer?.release() } catch (_: Throwable) {}
            visualizer = null
            visualizerActive = false
        }
        super.onDestroy()
    }

    private fun startForegroundNotification() {
        val nm = getSystemService(NotificationManager::class.java)
        val ch = NotificationChannel(
            CHANNEL_ID,
            getString(R.string.service_notif_channel),
            NotificationManager.IMPORTANCE_LOW
        )
        nm.createNotificationChannel(ch)
        val notif = Notification.Builder(this, CHANNEL_ID)
            .setContentTitle(getString(R.string.service_notif_title))
            .setContentText(getString(R.string.service_notif_text))
            .setSmallIcon(R.drawable.ic_launcher_open)
            .setOngoing(true)
            .build()
        startForeground(NOTIF_ID, notif)
    }

    private fun initEqualizer() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P && initDynamicsProcessing()) {
            return
        }

        try {
            val eq = Equalizer(0, 0)
            eq.enabled = true
            legacyEq = eq
            val bb = BassBoost(0, 0)
            bb.enabled = true
            legacyBass = bb
            eqBackend = "Equalizer+BassBoost"
            Log.i(TAG, "Initialized legacy Equalizer + BassBoost on session 0")
        } catch (t: Throwable) {
            eqBackend = "disabled"
            Log.e(TAG, "Failed to init any global audio EQ effect: ${t.message}")
        }
    }

    @TargetApi(Build.VERSION_CODES.P)
    private fun initDynamicsProcessing(): Boolean {
        try {
            val cfg = DynamicsProcessing.Config.Builder(
                DynamicsProcessing.VARIANT_FAVOR_FREQUENCY_RESOLUTION,
                2,
                true, bandFreqs.size,
                true, DspEffectMapper.DEFAULT_MBC_CUTOFFS.size,
                true, DspEffectMapper.DEFAULT_POST_EQ_FREQS.size,
                true
            ).build()
            val dp = DynamicsProcessing(0, 0, cfg)
            dp.enabled = true
            dynProc = dp
            dynHasFullDsp = true
            eqBackend = "DynamicsProcessing(API28+MBC)"
            Log.i(TAG, "Initialized global multi-stage DynamicsProcessing (PreEq+MBC+PostEq+Limiter) on session 0")
            return true
        } catch (t: Throwable) {
            Log.w(TAG, "Full multi-stage DynamicsProcessing unavailable (${t.message}), trying PreEq+Limiter")
        }

        try {
            val cfg = DynamicsProcessing.Config.Builder(
                DynamicsProcessing.VARIANT_FAVOR_FREQUENCY_RESOLUTION,
                2,
                true, bandFreqs.size,
                false, 0,
                false, 0,
                true
            ).build()
            val dp = DynamicsProcessing(0, 0, cfg)
            dp.enabled = true
            dynProc = dp
            dynHasFullDsp = false
            eqBackend = "DynamicsProcessing(API28)"
            Log.i(TAG, "Initialized global DynamicsProcessing (PreEq+Limiter) on session 0")
            return true
        } catch (t: Throwable) {
            Log.w(TAG, "DynamicsProcessing session 0 unavailable (${t.message}), trying Equalizer+BassBoost")
        }
        return false
    }

    private fun releaseEffects() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
            try { (dynProc as? DynamicsProcessing)?.release() } catch (_: Throwable) {}
        }
        dynProc = null
        try { legacyEq?.release() } catch (_: Throwable) {}
        legacyEq = null
        try { legacyBass?.release() } catch (_: Throwable) {}
        legacyBass = null
    }

    fun applyEqPreset(preset: String) {
        applyEq(preset, null, 20)
    }

    @TargetApi(Build.VERSION_CODES.P)
    private fun applyPreEqToDynamicsProcessing(effectiveBands: FloatArray): Boolean {
        val dp = dynProc as? DynamicsProcessing ?: return false
        val eq = DynamicsProcessing.Eq(true, true, bandFreqs.size)
        for (i in bandFreqs.indices) {
            eq.setBand(i, DynamicsProcessing.EqBand(true, bandFreqs[i], effectiveBands[i]))
        }
        dp.setPreEqAllChannelsTo(eq)
        return true
    }

    fun applyEq(preset: String, customBands: FloatArray? = null, bassBoostPct: Int = 20) {
        currentPreset = preset
        val gainsDb = EqBandSelection.resolve(customBands) { when (preset) {
            "flat" -> floatArrayOf(0f, 0f, 0f, 0f, 0f, 0f, 0f, 0f, 0f, 0f)
            "bass_boost" -> floatArrayOf(4.5f, 4.0f, 3.0f, 1.5f, 0.0f, -0.5f, 0.0f, 0.5f, 1.0f, 1.0f)
            "vocal" -> floatArrayOf(-2.0f, -1.0f, 0.0f, 1.5f, 3.0f, 3.5f, 2.0f, 1.0f, 0.5f, -0.5f)
            "night" -> floatArrayOf(-3.0f, -2.5f, -1.5f, 0.0f, 1.0f, 1.0f, 0.5f, -0.5f, -2.0f, -3.0f)
            "rock" -> floatArrayOf(3.5f, 2.5f, 1.0f, -0.5f, -1.0f, 0.0f, 1.5f, 2.5f, 3.5f, 3.5f)
            "electronic" -> floatArrayOf(4.0f, 3.5f, 2.0f, 0.5f, -0.5f, 0.0f, 1.0f, 2.0f, 3.5f, 4.0f)
            "custom" -> floatArrayOf(0f, 0f, 0f, 0f, 0f, 0f, 0f, 0f, 0f, 0f)
            else -> floatArrayOf(1.0f, 1.5f, 1.0f, 0.5f, 0.0f, 0.0f, 0.5f, 1.0f, 1.5f, 1.5f) // "balanced"
        } }

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P && dynProc != null) {
            try {
                val effectiveBands = DspEffectMapper.resolvePreEqWithBassBoost(gainsDb, bassBoostPct)
                if (applyPreEqToDynamicsProcessing(effectiveBands)) return
            } catch (t: Throwable) {
                Log.w(TAG, "DynamicsProcessing apply error: ${t.message}")
            }
        }

        try {
            legacyEq?.let { eq ->
                val num = eq.numberOfBands.toInt()
                val range = eq.bandLevelRange
                for (b in 0 until num) {
                    val hz = eq.getCenterFreq(b.toShort()) / 1000f
                    val gain = EqBandSelection.gainAtFrequency(bandFreqs, gainsDb, hz)
                    val mb = (gain * 100f).toInt().coerceIn(range[0].toInt(), range[1].toInt())
                    eq.setBandLevel(b.toShort(), mb.toShort())
                }
            }
            legacyBass?.let { bb ->
                if (bb.strengthSupported) {
                    val str = (bassBoostPct * 10).coerceIn(0, 1000)
                    bb.setStrength(str.toShort())
                }
            }
        } catch (t: Throwable) {
            Log.w(TAG, "Legacy EQ apply error: ${t.message}")
        }
    }

    private fun startUdpCommandLoop() {
        thread(name = "LauncherUdpCmd", isDaemon = true) {
            while (running) {
                var sock: DatagramSocket? = null
                try {
                    sock = DatagramSocket(null).apply {
                        reuseAddress = true
                        bind(InetSocketAddress(InetAddress.getByName("127.0.0.1"), 8086))
                    }
                    udpSocket = sock
                    val buf = ByteArray(32768)
                    while (running) {
                        val pkt = DatagramPacket(buf, buf.size)
                        sock.receive(pkt)
                        val msg = String(pkt.data, 0, pkt.length, Charsets.UTF_8)
                        handleUdpJson(msg,sock,pkt)
                    }
                } catch (t: Throwable) {
                    if (running) {
                        Log.w(TAG, "UDP 8086 listener restarting: ${t.message}")
                        try { Thread.sleep(1000) } catch (_: InterruptedException) {}
                    }
                } finally {
                    try { sock?.close() } catch (_: Throwable) {}
                    if (udpSocket === sock) udpSocket = null
                }
            }
        }
    }

    private fun handleUdpJson(raw: String, socket: DatagramSocket, packet: DatagramPacket) {
        try {
            val obj = JSONObject(raw)
            when (obj.optString("cmd")) {
                "panel" -> panel.request(obj,socket,packet.address,packet.port)
                "local_library" -> musicPlayer.playLocalLibrary(obj.optString("query", ""))
                "local_say" -> handler.post {
                    if (running) localSpeech.say(obj.optLong("id"),obj.optString("text"),obj.optBoolean("pc"))
                }
                "local_silence" -> handler.post { if (running) localSpeech.stop() }
                "remote_voice_start" -> remoteVoiceCapture?.start()
                "remote_voice_stop" -> remoteVoiceCapture?.stop()
                "eq" -> {
                    val preset = obj.optString("preset", "balanced")
                    val bb = obj.optInt("bassBoost", 20)
                    var customBands: FloatArray? = null
                    val arr = obj.optJSONArray("bands")
                    if (arr != null && arr.length() >= 10) {
                        customBands = FloatArray(10) { i -> arr.optDouble(i, 0.0).toFloat() }
                    }
                    applyEq(preset, customBands, bb)
                    Log.i(TAG, "Applied EQ via daemon -> $preset, bassBoost=$bb")
                }
                "dsp" -> {
                    applyDspCommand(obj)
                }
                "style_sync" -> {
                    val clk = obj.optString("clockStyle", "")
                    val vis = obj.optString("visualizerStyle", "")
                    val autoVis = if (obj.has("autoMusicVisualizer")) obj.optBoolean("autoMusicVisualizer") else null
                    LiveOrbState.updateStyles(clk, vis, autoVis)
                    val aName = obj.optString("assistantName", "")
                    val aVoice = obj.optString("voiceName", "")
                    val aGender = if (obj.has("voiceGender")) obj.optString("voiceGender", "") else null
                    LiveOrbState.updateAssistantPersona(aName, aVoice, aGender)
                    Log.i(TAG, "Synced styles: clock=$clk, vis=$vis, autoVis=$autoVis, name=$aName")
                }
                "weather_event" -> {
                    val valid = obj.optBoolean("valid", false)
                    val temp = obj.optInt("temp", 0)
                    val cond = obj.optString("condition", "sunny")
                    val text = obj.optString("conditionText", "")
                    val city = obj.optString("city", "")
                    LiveOrbState.updateWeather(valid, temp, cond, text, city)
                    if (valid) {
                        MainActivity.showWeatherOverlay(temp, cond, text, city)
                    }
                }
                "launch" -> {
                    val pkg = obj.optString("package")
                    if (pkg.isNotEmpty()) launchPackage(pkg)
                }
                "launch_market" -> {
                    openMarketActivity()
                }
                "cec" -> {
                    val act = obj.optString("action")
                    Log.i(TAG, "CEC command notice: $act")
                    if (act == "wake" || act == "wakeup") {
                        wakeScreen()
                    }
                }
                "volume_step" -> {
                    val dir = obj.optInt("dir", 1)
                    val steps = obj.optInt("steps", 1).coerceIn(1, 5)
                    val showUi = obj.optBoolean("showUi", false)
                    val showOsd = obj.optBoolean("showOsd", true)
                    lastRemoteVolCmdMs = SystemClock.elapsedRealtime()
                    val flags = if (showUi) AudioManager.FLAG_SHOW_UI else 0
                    val maxV = max(1, audioManager.getStreamMaxVolume(AudioManager.STREAM_MUSIC))
                    val cur = audioManager.getStreamVolume(AudioManager.STREAM_MUSIC)
                    val targetIdx = if (obj.has("percent")) {
                        BtVolumeSyncPolicy.percentToStreamIndex(obj.optInt("percent", 50), maxV)
                    } else {
                        val delta = if (dir >= 0) steps else -steps
                        (cur + delta).coerceIn(0, maxV)
                    }
                    recordStationVolumeChange(targetIdx)
                    applyStreamVolumeUniform(targetIdx, maxV, flags, unmuteIfPositive = targetIdx > 0)
                    lastRemoteVolCmdMs = SystemClock.elapsedRealtime()
                    if (showOsd) showCurrentVolumeOverlay()
                }
                "audio_route" -> {
                    val route = obj.optString("route", "auto")
                    val params = when (route) {
                        "hdmi" -> "Audio hdmi-out mute=0;speaker_mute=1"
                        "headphones" -> "Audio hdmi-out mute=1;speaker_mute=1"
                        else -> "Audio hdmi-out mute=1;speaker_mute=0"
                    }
                    try {
                        audioManager.setParameters(params)
                    } catch (t: Throwable) {
                        Log.w(TAG, "Audio route parameters failed: ${t.message}")
                    }
                    Log.i(TAG, "Synced Android audio HAL parameters for route=$route")
                }
                "volume_set" -> {
                    val pct = obj.optInt("percent", 50).coerceIn(0, 100)
                    val showUi = obj.optBoolean("showUi", false)
                    val showOsd = obj.optBoolean("showOsd", true)
                    lastRemoteVolCmdMs = SystemClock.elapsedRealtime()
                    val maxV = max(1, audioManager.getStreamMaxVolume(AudioManager.STREAM_MUSIC))
                    val idx = BtVolumeSyncPolicy.percentToStreamIndex(pct, maxV)
                    val flags = if (showUi) AudioManager.FLAG_SHOW_UI else 0
                    recordStationVolumeChange(idx)
                    applyStreamVolumeUniform(idx, maxV, flags, unmuteIfPositive = pct > 0)
                    lastRemoteVolCmdMs = SystemClock.elapsedRealtime()
                    if (showOsd) {
                        val muted = audioManager.isStreamMute(AudioManager.STREAM_MUSIC)
                        volumeOverlayManager?.showVolume(pct, muted)
                    }
                }
                "go_home" -> {
                    handler.post { bringLauncherHome() }
                }
                "find_remote" -> {
                    volumeOverlayManager?.showToastPill("ПОИСК ПУЛЬТА", "Отправляю BLE-сигнал зуммера на пульт...", "#E8C686", 2400L)
                    bleRemoteManager?.triggerBuzzer { ok, msg ->
                        volumeOverlayManager?.showToastPill(
                            if (ok) "ПУЛЬТ ОТКЛИКНУЛСЯ" else "ПУЛЬТ НЕ НАЙДЕН",
                            msg,
                            if (ok) "#E8C686" else "#F87171",
                            3500L
                        )
                    }
                }
                "pair_remote" -> {
                    val force = obj.optBoolean("force", true)
                    bleRemoteManager?.startAutoScanAndPair(60000L, forceScan = force) { st, detail ->
                        val col = when (st) {
                            "connected" -> "#10D281"
                            "error", "not_found" -> "#F87171"
                            else -> "#00D4FF"
                        }
                        volumeOverlayManager?.showToastPill("BLE ПУЛЬТ YANDEX", detail, col, 3200L)
                    }
                }
                "forget_remote" -> {
                    bleRemoteManager?.forgetBondedRemotes { _, msg ->
                        volumeOverlayManager?.showToastPill("BLE ПУЛЬТ YANDEX", msg, "#38BDF8", 3000L)
                        bleRemoteManager?.startAutoScanAndPair(60000L, forceScan = true) { st, detail ->
                            val col = when (st) {
                                "connected" -> "#10D281"
                                "error", "not_found" -> "#F87171"
                                else -> "#00D4FF"
                            }
                            volumeOverlayManager?.showToastPill("BLE ПУЛЬТ YANDEX", detail, col, 3200L)
                        }
                    }
                }
                "setup_remote" -> {
                    handler.post {
                        try {
                            startActivity(Intent(this, RemoteSetupActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_SINGLE_TOP))
                        } catch (t: Throwable) {
                            Log.w(TAG, "Cannot open remote setup: ${t.message}")
                        }
                    }
                }
                "refresh_apps" -> {
                    handler.post { MainActivity.refreshAppsFromService() }
                }
                "startup_show" -> {
                    handler.post { MainActivity.triggerStartupShow() }
                }
                "bluetooth" -> {
                    val act = obj.optString("action", "discoverable")
                    val duration = obj.optInt("duration", 300)
                    handleBluetoothCommand(act, duration)
                }
                "launch_youtube" -> {
                    val query = obj.optString("query").take(240)
                    val play = obj.optBoolean("play", false)
                    handler.post { openYouTube(query, play) }
                }
                "launch_music" -> {
                    openYandexMusicActivity(obj.optString("tab", ""), obj.optBoolean("openLogin", false))
                }
                "launch_radio" -> {
                    openRadioActivity()
                }
                "radio_play" -> {
                    val st = RadioPlayer.Station(
                        id = obj.optString("id", ""),
                        name = obj.optString("name", "Интернет-радио"),
                        genre = obj.optString("genre", "Эфир"),
                        url = obj.optString("url", ""),
                        codec = obj.optString("codec", "STREAM"),
                        bitrate = obj.optInt("bitrate", 0),
                        favorite = obj.optBoolean("favorite", false)
                    )
                    if (st.url.isNotBlank()) {
                        radioPlayer.playStation(st)
                    }
                    if (obj.optBoolean("openUi", false)) {
                        openRadioActivity()
                    }
                }
                "radio_action" -> {
                    val act = obj.optString("action", "")
                    if (act.isNotEmpty()) handleRadioTransport(act)
                }
                "play_my_wave" -> {
                    val mood = obj.optString("mood", "any")
                    val seed = obj.optString("seed", "")
                    val openUi = obj.optBoolean("openUi", false)
                    musicPlayer.playMyWave(mood, seed, openUiOnAuthNeeded = true)
                    if (openUi) openYandexMusicActivity("wave")
                }
                "play_query" -> {
                    val q = obj.optString("query", "")
                    val trackTitle = obj.optString("trackTitle", "")
                    val artist = obj.optString("artist", "")
                    val openUi = obj.optBoolean("openUi", false)
                    musicPlayer.playQuery(q, openUiOnAuthNeeded = true, trackTitle = trackTitle, artist = artist)
                    if (openUi) openYandexMusicActivity("search")
                }
                "music_oauth" -> {
                    val tok = obj.optString("token", "").trim()
                    val autoPlay = obj.optBoolean("autoPlay", false)
                    if (tok.isNotEmpty()) {
                        musicPlayer.setOAuthToken(tok, autoResumeMyWave = autoPlay)
                    }
                }
                "music_duck" -> {
                    val duck = obj.optBoolean("duck", false)
                    musicPlayer.setDuck(duck)
                    radioPlayer.setDuck(duck)
                }
                "music_action" -> {
                    val act = obj.optString("action", "")
                    if (act == "SEEK_BY") {
                        val seconds = obj.optInt("seconds", 0)
                        if (seconds in -600..600 && seconds != 0) musicPlayer.seekBy(seconds * 1000L)
                    } else if (act == "SEEK_TO") {
                        val seconds = obj.optInt("seconds", -1)
                        if (seconds in 0..36000) musicPlayer.seekTo(seconds * 1000L)
                    } else if (act.isNotEmpty()) {
                        handleMusicAction(act, obj.optString("service", ""))
                    }
                }
                "assistant_event" -> {
                    val st = obj.optString("state", "idle")
                    val lu = obj.optString("liveUser", "")
                    val lm = obj.optString("liveModel", "")
                    val lastM = obj.optString("lastModel", "")
                    val err = obj.optString("lastError", "")
                    LiveOrbState.updateAssistantEvent(st, lu, lm, lastM, err)
                }
                "voice_level" -> {
                    val st = obj.optString("state", "")
                    val tts = obj.optDouble("ttsRms", 0.0).toFloat()
                    val mic = obj.optDouble("micRms", 0.0).toFloat()
                    LiveOrbState.updateVoiceLevel(st, tts, mic)
                }
                "sleep_state" -> {
                    val asleep = obj.optBoolean("asleep", false)
                    if (asleep) {
                        pauseMediaForSleep()
                    }
                }
            }
        } catch (t: Throwable) {
            Log.w(TAG, "Bad UDP command: ${t.message}")
        }
    }

    private fun applyDiscoverableNow(adapter: BluetoothAdapter, durationSec: Int) {
        if (!checkBluetoothPermission()) return
        try {
            if (adapter.name != "OpenStation Max") {
                adapter.name = "OpenStation Max"
            }
        } catch (e: Throwable) {
            Log.w(TAG, "Failed to set BT adapter name: ${e.message}")
        }
        try {
            val setScanMode = adapter.javaClass.getMethod(
                "setScanMode",
                Int::class.javaPrimitiveType,
                Int::class.javaPrimitiveType
            )
            val ok = setScanMode.invoke(adapter, BluetoothAdapter.SCAN_MODE_CONNECTABLE_DISCOVERABLE, durationSec)
            Log.i(TAG, "Bluetooth set to DISCOVERABLE for $durationSec sec (res=$ok)")
        } catch (e: Throwable) {
            Log.w(TAG, "Reflection setScanMode failed: ${e.message}")
        }
    }

    private fun ensureA2dpSinkProxy(adapter: BluetoothAdapter?) {
        if (adapter == null || !adapter.isEnabled || a2dpSinkProxy != null || a2dpSinkRequested) return
        a2dpSinkRequested = true
        try {
            val ok = adapter.getProfileProxy(this, object : BluetoothProfile.ServiceListener {
                override fun onServiceConnected(profile: Int, proxy: BluetoothProfile) {
                    if (!checkBluetoothPermission()) return
                    a2dpSinkProxy = proxy
                    val connected = try { proxy.connectedDevices ?: emptyList() } catch (_: Throwable) { emptyList() }
                    val audioConnected = connected.firstOrNull { isAudioClassicDevice(it) }
                    if (audioConnected != null) {
                        a2dpModeEnabled = true
                        a2dpDeviceName = try { audioConnected.name.orEmpty() } catch (_: Throwable) { "" }
                        syncCurrentMusicToSystemStream()
                    }
                    thread(isDaemon = true) { syncBluetoothAdapterState() }
                }

                override fun onServiceDisconnected(profile: Int) {
                    a2dpSinkProxy = null
                    a2dpSinkRequested = false
                }
            }, 11 /* BluetoothProfile.A2DP_SINK */)
            if (!ok) a2dpSinkRequested = false
        } catch (t: Throwable) {
            a2dpSinkRequested = false
            Log.w(TAG, "getProfileProxy(A2DP_SINK) failed: ${t.message}")
        }
    }

    private fun isAudioClassicDevice(dev: BluetoothDevice?): Boolean {
        if (!checkBluetoothPermission()) return false
        if (dev == null) return false
        val devName = try { dev.name.orEmpty() } catch (_: Throwable) { "" }
        if (bleRemoteManager?.isYandexRemoteName(devName) == true) return false
        val devType = try { dev.type } catch (_: Throwable) { BluetoothDevice.DEVICE_TYPE_UNKNOWN }
        if (devType == BluetoothDevice.DEVICE_TYPE_LE) return false
        val major = try { dev.bluetoothClass?.majorDeviceClass ?: 0 } catch (_: Throwable) { 0 }
        if (major == BluetoothClass.Device.Major.PERIPHERAL) return false
        return true
    }

    private fun applyA2dpProfileEnabled(adapter: BluetoothAdapter, enableA2dp: Boolean) {
        if (!checkBluetoothPermission()) return
        ensureA2dpSinkProxy(adapter)
        val proxy = a2dpSinkProxy
        val prio = if (enableA2dp) 100 else 0 // BluetoothProfile.PRIORITY_ON / PRIORITY_OFF
        val targets = LinkedHashMap<String, BluetoothDevice>()
        try {
            proxy?.connectedDevices?.forEach { if (isAudioClassicDevice(it)) targets[it.address] = it }
        } catch (_: Throwable) {}
        try {
            adapter.bondedDevices?.forEach { if (isAudioClassicDevice(it)) targets[it.address] = it }
        } catch (_: Throwable) {}

        if (proxy != null && targets.isNotEmpty()) {
            val setPrio = try {
                proxy.javaClass.getMethod("setPriority", BluetoothDevice::class.java, Int::class.javaPrimitiveType)
            } catch (_: Throwable) { null }
            val disconnect = try {
                proxy.javaClass.getMethod("disconnect", BluetoothDevice::class.java)
            } catch (_: Throwable) { null }
            for (dev in targets.values) {
                try { setPrio?.invoke(proxy, dev, prio) } catch (t: Throwable) {
                    Log.w(TAG, "A2DP setPriority(${dev.address}, $prio) failed: ${t.message}")
                }
                if (!enableA2dp) {
                    try { disconnect?.invoke(proxy, dev) } catch (t: Throwable) {
                        Log.w(TAG, "A2DP disconnect(${dev.address}) failed: ${t.message}")
                    }
                }
            }
        }
    }

    private fun handleBluetoothCommand(action: String, durationSec: Int) {
        if (!checkBluetoothPermission()) return
        try {
            val adapter = BluetoothAdapter.getDefaultAdapter()
            if (adapter == null) {
                Log.w(TAG, "BluetoothAdapter is null on this device")
                return
            }
            val btPrefs = getSharedPreferences("openstation_bt", Context.MODE_PRIVATE)

            when (action.lowercase()) {
                "enable", "discoverable", "on" -> {
                    val dur = durationSec.coerceIn(30, 3600)
                    a2dpModeEnabled = true
                    btPrefs.edit().putBoolean("a2dp_enabled", true).apply()
                    if (!adapter.isEnabled) {
                        pendingBtDiscoverableSec = dur
                        pendingBtDiscoverableUntilMs = SystemClock.elapsedRealtime() + 25000L
                        if (!adapter.enable()) {
                            pendingBtDiscoverableSec = 0
                            a2dpModeEnabled = false
                            btPrefs.edit().putBoolean("a2dp_enabled", false).apply()
                            Log.w(TAG, "Bluetooth adapter rejected enable request")
                            syncBluetoothAdapterState()
                            return
                        }
                        Log.i(TAG, "Bluetooth adapter enabling (queued A2DP DISCOVERABLE $dur sec)...")
                    } else {
                        pendingBtDiscoverableSec = 0
                        applyA2dpProfileEnabled(adapter, true)
                        applyDiscoverableNow(adapter, dur)
                    }
                    thread(isDaemon = true) { syncBluetoothAdapterState() }

                    handler.post {
                        volumeOverlayManager?.showToastPill(
                            "BLUETOOTH КОЛОНКА",
                            "Видима как OpenStation Max ($dur сек)",
                            "#00D4FF",
                            3500L
                        )
                    }
                }
                "disable", "off", "a2dp_off" -> {
                    // Disable ONLY A2DP Sink audio streaming + discoverability; keep BT/BLE adapter up so BLE remote never disconnects
                    pendingBtDiscoverableSec = 0
                    a2dpModeEnabled = false
                    a2dpDeviceName = ""
                    btPrefs.edit().putBoolean("a2dp_enabled", false).apply()
                    if (adapter.isEnabled) {
                        applyA2dpProfileEnabled(adapter, false)
                        try {
                            val setScanMode = adapter.javaClass.getMethod(
                                "setScanMode",
                                Int::class.javaPrimitiveType,
                                Int::class.javaPrimitiveType
                            )
                            setScanMode.invoke(adapter, BluetoothAdapter.SCAN_MODE_CONNECTABLE, 0)
                        } catch (_: Throwable) {}
                    }
                    Log.i(TAG, "Bluetooth A2DP Sink disabled (BT/BLE adapter kept active for remote)")
                    thread(isDaemon = true) { syncBluetoothAdapterState() }
                    handler.post {
                        volumeOverlayManager?.showToastPill(
                            "BT-КОЛОНКА ОТКЛЮЧЕНА",
                            "A2DP отключён · BLE-пульт активен",
                            "#F87171",
                            2600L
                        )
                    }
                }
                "disable_adapter" -> {
                    pendingBtDiscoverableSec = 0
                    a2dpModeEnabled = false
                    a2dpDeviceName = ""
                    btPrefs.edit().putBoolean("a2dp_enabled", false).apply()
                    try {
                        val setScanMode = adapter.javaClass.getMethod(
                            "setScanMode",
                            Int::class.javaPrimitiveType,
                            Int::class.javaPrimitiveType
                        )
                        setScanMode.invoke(adapter, BluetoothAdapter.SCAN_MODE_NONE, 0)
                    } catch (_: Throwable) {}
                    adapter.disable()
                    Log.i(TAG, "Bluetooth adapter fully disabled on explicit request")
                    thread(isDaemon = true) { syncBluetoothAdapterState() }
                }
            }
        } catch (t: Throwable) {
            Log.e(TAG, "handleBluetoothCommand error", t)
        }
    }

    private fun openMarketActivity() {
        handler.post {
            try {
                val i = Intent(this, MarketActivity::class.java).apply {
                    addFlags(Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_SINGLE_TOP)
                }
                startActivity(i)
            } catch (t: Throwable) {
                Log.w(TAG, "Cannot launch MarketActivity: ${t.message}")
            }
        }
    }

    private fun openYandexMusicActivity(tab: String = "", openLogin: Boolean = false) {
        try {
            val i = Intent(this, YandexMusicActivity::class.java).apply {
                addFlags(Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_SINGLE_TOP)
                if (tab.isNotBlank()) putExtra("tab", tab)
                if (openLogin) putExtra("open_login", true)
            }
            startActivity(i)
        } catch (t: Throwable) {
            Log.w(TAG, "Cannot launch YandexMusicActivity: ${t.message}")
        }
    }

    private fun openRadioActivity() {
        handler.post {
            try {
                val i = Intent(this, RadioActivity::class.java).apply {
                    addFlags(Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_SINGLE_TOP)
                }
                startActivity(i)
            } catch (t: Throwable) {
                Log.w(TAG, "Cannot launch RadioActivity: ${t.message}")
            }
        }
    }

    private fun openYouTube(query: String, play: Boolean) {
        val packages = listOf("org.smarttube.stable", "org.smarttube.beta", "com.liskovsoft.smartyoutubetv2.tv")
        for (pkg in packages) {
            val launcher = packageManager.getLeanbackLaunchIntentForPackage(pkg)
                ?: packageManager.getLaunchIntentForPackage(pkg) ?: continue
            val intent = if (query.isBlank()) launcher else {
                val uri = android.net.Uri.Builder().scheme("youtube").authority("search")
                    .appendQueryParameter("query", query)
                if (play) uri.appendQueryParameter("method", "play")
                Intent(Intent.ACTION_VIEW, uri.build()).setComponent(launcher.component)
            }
            try {
                startActivity(intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK))
                return
            } catch (e: RuntimeException) {
                Log.w(TAG, "Cannot open SmartTube: ${e.message}")
            }
        }
        if (query.isBlank()) {
            packageManager.getLeanbackLaunchIntentForPackage("com.google.android.youtube.tv")?.let {
                runCatching { startActivity(it.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)) }
            }
        }
    }

    private fun handleRadioTransport(rawAction: String) {
        val act = rawAction.trim().uppercase()
        when (act) {
            "PLAY", "PLAY_PAUSE", "TOGGLE" -> radioPlayer.togglePlayPause()
            "RESUME", "PLAY_ONLY" -> radioPlayer.resume()
            "PAUSE" -> radioPlayer.pause()
            "STOP" -> radioPlayer.stop()
            "MOVE_FORWARD", "NEXT" -> {
                thread(name = "RadioNext", isDaemon = true) {
                    postJsonToDaemon("/api/radio/command", JSONObject().put("action", "next"))
                }
            }
            "MOVE_BACKWARD", "PREV", "PREVIOUS" -> {
                thread(name = "RadioPrev", isDaemon = true) {
                    postJsonToDaemon("/api/radio/command", JSONObject().put("action", "prev"))
                }
            }
            "LIKE" -> {
                val sid = radioPlayer.currentStationId()
                if (sid.isNotBlank()) {
                    val wasFav = radioPlayer.getSnapshot().currentTrack?.liked ?: false
                    val nextFav = !wasFav
                    radioPlayer.updateFavoriteState(sid, nextFav)
                    thread(name = "RadioFav", isDaemon = true) {
                        postJsonToDaemon(
                            "/api/radio/stations",
                            JSONObject().put("action", "favorite").put("id", sid).put("favorite", nextFav)
                        )
                    }
                }
            }
            else -> Log.w(TAG, "Unknown radio_action: $rawAction")
        }
    }

    fun activeMusicSnapshot(): YmPlayerSnapshot =
        if (radioPlayer.isActiveOwner()) radioPlayer.getSnapshot() else musicPlayer.getSnapshot()

    fun dispatchMusicAction(rawAction: String) = handleMusicAction(rawAction)

    private fun handleMusicAction(rawAction: String, service: String = "") {
        val act = rawAction.trim().uppercase()
        if (act == "PAUSE_ALL") {
            musicPlayer.pause()
            radioPlayer.pause()
            return
        }
        if (MusicActionRouting.shouldForwardToRadio(act, service, radioPlayer.isActiveOwner())) {
            handleRadioTransport(act)
            return
        }
        when (act) {
            "PLAY", "PLAY_PAUSE", "TOGGLE" -> musicPlayer.togglePlayPause()
            "RESUME", "PLAY_ONLY" -> musicPlayer.play()
            "PAUSE" -> musicPlayer.pause()
            "STOP" -> musicPlayer.stop()
            "MOVE_FORWARD", "NEXT" -> musicPlayer.next()
            "MOVE_BACKWARD", "PREV", "PREVIOUS" -> musicPlayer.prev()
            "LIKE" -> musicPlayer.toggleLikeCurrent()
            "DISLIKE" -> musicPlayer.dislikeCurrent()
            "SHUFFLE", "SHUFFLE_TOGGLE" -> musicPlayer.toggleShuffle()
            "SHUFFLE_ON" -> musicPlayer.setShuffle(true)
            "SHUFFLE_OFF" -> musicPlayer.setShuffle(false)
            "PLAY_LIKED", "LIKED" -> musicPlayer.playLikedTracks(openUiOnAuthNeeded = true)
            "PLAY_CHART", "CHART" -> musicPlayer.playChartTracks()
            "MY_WAVE", "PLAY_MY_WAVE", "WAVE" -> musicPlayer.playMyWave("any", "", openUiOnAuthNeeded = true)
            else -> Log.w(TAG, "Unknown music_action: $rawAction")
        }
    }

    fun setLauncherForeground(fg: Boolean) {
        overlayManager?.setLauncherForeground(fg)
    }

    private fun startVolumeSyncLoop() {
        thread(name = "VolumeStateSync", isDaemon = true) {
            while (running) {
                val ok = pushVolumeStateToDaemon(showOsd = false)
                if (ok) syncBluetoothAdapterState()
                if (ok && !initialMusicPushed) {
                    initialMusicPushed = true
                    musicPlayer.emitSnapshot(forceDaemon = true)
                    syncInitialAssistantState()
                }
                try {
                    Thread.sleep(if (ok) 15000L else 2000L)
                } catch (_: InterruptedException) {}
            }
        }
    }

    private fun showCurrentVolumeOverlay() {
        try {
            val cur = audioManager.getStreamVolume(AudioManager.STREAM_MUSIC)
            val maxV = max(1, audioManager.getStreamMaxVolume(AudioManager.STREAM_MUSIC))
            val muted = audioManager.isStreamMute(AudioManager.STREAM_MUSIC)
            val pct = BtVolumeSyncPolicy.streamIndexToPercent(cur, maxV, muted)
            volumeOverlayManager?.showVolume(pct, muted)
        } catch (_: Throwable) {}
    }

    private fun bringLauncherHome() {
        try {
            val i = Intent(this, MainActivity::class.java).apply {
                action = Intent.ACTION_MAIN
                addCategory(Intent.CATEGORY_HOME)
                addFlags(
                    Intent.FLAG_ACTIVITY_NEW_TASK or
                        Intent.FLAG_ACTIVITY_SINGLE_TOP or
                        Intent.FLAG_ACTIVITY_REORDER_TO_FRONT
                )
                putExtra("go_home", true)
            }
            startActivity(i)
        } catch (t: Throwable) {
            Log.w(TAG, "bringLauncherHome failed: ${t.message}")
        }
    }

    private fun postJsonToDaemon(path: String, body: JSONObject) {
        try {
            val bytes = body.toString().toByteArray(Charsets.UTF_8)
            val conn = (URL("http://127.0.0.1:8080$path").openConnection() as HttpURLConnection).apply {
                requestMethod = "POST"
                doOutput = true
                connectTimeout = 800
                readTimeout = 800
                setRequestProperty("Content-Type", "application/json")
            }
            conn.outputStream.use { it.write(bytes) }
            conn.responseCode
            conn.disconnect()
        } catch (_: Throwable) {}
    }

    private fun syncBluetoothAdapterState() {
        if (!checkBluetoothPermission(scan = true)) return
        try {
            val adapter = BluetoothAdapter.getDefaultAdapter() ?: return
            val state = adapter.state
            if (state != BluetoothAdapter.STATE_ON && state != BluetoothAdapter.STATE_OFF) return
            val adapterOn = state == BluetoothAdapter.STATE_ON
            if (adapterOn) ensureA2dpSinkProxy(adapter)
            val discoverable = adapterOn && adapter.scanMode == BluetoothAdapter.SCAN_MODE_CONNECTABLE_DISCOVERABLE
            val connectedAudio = if (adapterOn) {
                try { a2dpSinkProxy?.connectedDevices?.firstOrNull { isAudioClassicDevice(it) } } catch (_: Throwable) { null }
            } else null
            val a2dpConn = connectedAudio != null
            if (a2dpConn) {
                a2dpModeEnabled = true
                a2dpDeviceName = try { connectedAudio?.name.orEmpty() } catch (_: Throwable) { "" }
            } else if (!discoverable) {
                a2dpDeviceName = ""
            }
            val a2dpOn = adapterOn && (a2dpModeEnabled || discoverable || a2dpConn)
            postJsonToDaemon("/api/bluetooth/adapter_state", JSONObject()
                .put("enabled", a2dpOn)
                .put("adapterEnabled", adapterOn)
                .put("discoverable", discoverable)
                .put("a2dpConnected", a2dpConn)
                .put("a2dpDevice", a2dpDeviceName))
        } catch (t: Throwable) {
            Log.w(TAG, "Unable to read Bluetooth adapter state: ${t.message}")
        }
    }

    private fun syncInitialAssistantState() {
        try {
            val conn = (URL("http://127.0.0.1:8080/api/status").openConnection() as HttpURLConnection).apply {
                connectTimeout = 600
                readTimeout = 600
            }
            if (conn.responseCode == 200) {
                val txt = conn.inputStream.bufferedReader().use { it.readText() }
                val ast = JSONObject(txt).optJSONObject("assistant")
                if (ast != null) {
                    LiveOrbState.updateAssistantEvent(
                        state = ast.optString("state", "idle"),
                        liveUser = ast.optString("liveUserText", ""),
                        liveModel = ast.optString("liveModelText", ""),
                        lastModel = ast.optString("lastModelText", ""),
                        error = ast.optString("lastError", "")
                    )
                }
            }
            conn.disconnect()
        } catch (_: Throwable) {}

        try {
            val pConn = (URL("http://127.0.0.1:8080/api/plugins").openConnection() as HttpURLConnection).apply {
                connectTimeout = 600
                readTimeout = 600
            }
            if (pConn.responseCode == 200) {
                val pTxt = pConn.inputStream.bufferedReader().use { it.readText() }
                val arr = JSONObject(pTxt).optJSONArray("plugins")
                if (arr != null) {
                    for (i in 0 until arr.length()) {
                        val pl = arr.optJSONObject(i) ?: continue
                        if (pl.optString("id") == "dsp") {
                            val payload = pl.optJSONObject("runtime")?.optJSONObject("androidPayload")
                            if (payload != null) applyDspCommand(payload)
                            break
                        }
                    }
                }
            }
            pConn.disconnect()
        } catch (_: Throwable) {}
    }

    private val dspThread = HandlerThread("StationDSP").apply { start() }
    private val dspHandler = Handler(dspThread.looper)
    private val dspGuard = Any()
    private val adaptive = AdaptiveDsp()
    private var dspBase: DspCommand? = null
    private var dspSent: DspCommand? = null
    @Volatile private var meterReductionQuarterDb = -1
    private var autoBass = false
    private var normalizeMix = false
    private var rampStart: DspCommand? = null
    private var rampTarget: DspCommand? = null
    private var rampStep = 0

    private fun mediaRms(): Int? = try {
        synchronized(visualizerLock) {
            val v = visualizer
            if (v == null || !v.enabled || v.measurementMode != Visualizer.MEASUREMENT_MODE_PEAK_RMS) null
            else {
                val m = Visualizer.MeasurementPeakRms()
                if (v.getMeasurementPeakRms(m) == Visualizer.SUCCESS && m.mPeak >= m.mRms &&
                    m.mRms < 0 && m.mPeak <= 0) m.mRms else null
            }
        }
    } catch (_: Throwable) { null }

    private val rampFrame = object : Runnable {
        @TargetApi(Build.VERSION_CODES.P)
        override fun run() {
            if (!running || Build.VERSION.SDK_INT < Build.VERSION_CODES.P) return
            val start = rampStart ?: return
            val target = rampTarget ?: return
            val next = adaptive.blend(start, target, ++rampStep / 10f)
            try {
                synchronized(dspGuard) {
                    if (!running) return
                    val dp = dynProc as? DynamicsProcessing ?: return
                    DspEffectMapper.applyToDynamicsProcessing(dp, next, dynHasFullDsp)
                    dspSent = next
                }
                if (rampStep < 10) dspHandler.postDelayed(this, 24)
            } catch (e: Throwable) {
                rampTarget = null
                Log.w(TAG, "DSP transition: " + e.message)
            }
        }
    }

    private val refreshDsp = object : Runnable {
        override fun run() {
            if (!running) return
            val base = dspBase ?: return
            val normalize = base.enabled && normalizeMix
            val rms = if (normalize) mediaRms() else null
            val level = adaptive.meter(SystemClock.elapsedRealtime(), rms, normalize)
            meterReductionQuarterDb = if (rms != null) (level * 4f).toInt() else -1
            val volume = try {
                100 * audioManager.getStreamVolume(AudioManager.STREAM_MUSIC) /
                    max(1, audioManager.getStreamMaxVolume(AudioManager.STREAM_MUSIC))
            } catch (_: Throwable) { 100 }
            val target = adaptive.target(base, volume, autoBass && dynHasFullDsp, level)
            if (target != rampTarget) {
                dspHandler.removeCallbacks(rampFrame)
                rampStart = dspSent ?: target
                rampTarget = target
                rampStep = if (rampStart == target) 9 else 0
                dspHandler.post(rampFrame)
            }
            if (base.enabled && (autoBass || normalizeMix)) dspHandler.postDelayed(this, 350)
        }
    }

    private fun applyDspCommand(obj: JSONObject) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.P || !running) return
        val cmd = DspEffectMapper.parseDspCommand(obj)
        val bass = obj.optBoolean("autoBass", false)
        val normalize = obj.optBoolean("normalizeMix", false)
        dspHandler.post {
            if (cmd == dspBase && autoBass == bass && normalizeMix == normalize && rampTarget != null) return@post
            dspBase = cmd
            autoBass = bass
            normalizeMix = normalize
            dspHandler.removeCallbacks(refreshDsp)
            refreshDsp.run()
        }
    }

    private fun postVolumeStateLocked(pct: Int, maxVol: Int, showOsd: Boolean, source: String? = null): Boolean {
        return try {
            val bodyObj = JSONObject()
                .put("percent", pct.coerceIn(0, 100))
                .put("max", max(1, maxVol))
                .put("showOsd", showOsd)
            if (!source.isNullOrEmpty()) {
                bodyObj.put("source", source)
            }
            val payload = bodyObj.toString().toByteArray(Charsets.UTF_8)
            val url = URL("http://127.0.0.1:8080/api/audio/volume_state")
            val conn = (url.openConnection() as HttpURLConnection).apply {
                requestMethod = "POST"
                doOutput = true
                connectTimeout = 500
                readTimeout = 500
                setRequestProperty("Content-Type", "application/json")
            }
            if (source == null) {
                val now = SystemClock.elapsedRealtime()
                if ((now - lastRemoteVolCmdMs) < 900L) {
                    conn.disconnect()
                    return true
                }
            }
            conn.outputStream.use { it.write(payload) }
            val code = conn.responseCode
            conn.disconnect()
            code == 200
        } catch (_: Throwable) {
            false
        }
    }

    private fun pushVolumeStateToDaemon(showOsd: Boolean): Boolean {
        synchronized(volPushLock) {
            return try {
                val t0 = lastRemoteVolCmdMs
                if ((SystemClock.elapsedRealtime() - t0) < 900L) return true
                val cur = audioManager.getStreamVolume(AudioManager.STREAM_MUSIC)
                val maxV = max(1, audioManager.getStreamMaxVolume(AudioManager.STREAM_MUSIC))
                val muted = audioManager.isStreamMute(AudioManager.STREAM_MUSIC)
                if (lastRemoteVolCmdMs != t0 || (SystemClock.elapsedRealtime() - t0) < 900L) return true
                val pct = BtVolumeSyncPolicy.streamIndexToPercent(cur, maxV, muted)
                postVolumeStateLocked(pct = pct, maxVol = maxV, showOsd = showOsd, source = null)
            } catch (_: Throwable) {
                false
            }
        }
    }

    @Suppress("DEPRECATION")
    private fun wakeScreen() {
        try {
            val pm = getSystemService(PowerManager::class.java)
            val wl = pm.newWakeLock(
                PowerManager.SCREEN_BRIGHT_WAKE_LOCK or PowerManager.ACQUIRE_CAUSES_WAKEUP,
                "openstation:cec_wake"
            )
            wl.acquire(2500L)
        } catch (_: Throwable) {}
    }

    private fun launchPackage(pkg: String) {
        if (StationAppsPolicy.isMarketPackage(pkg)) {
            openMarketActivity()
            return
        }
        if (StationAppsPolicy.isRadioPackage(pkg)) {
            openRadioActivity()
            return
        }
        if (pkg == StationAppsPolicy.PKG_VIRTUAL_MUSIC_API || pkg == StationAppsPolicy.PKG_YANDEX_MUSIC) {
            openYandexMusicActivity()
            return
        }
        try {
            val intent = packageManager.appLaunchIntent(pkg)
            if (intent != null) {
                intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
                startActivity(intent)
            }
        } catch (t: Throwable) {
            Log.w(TAG, "Cannot launch $pkg: ${t.message}")
        }
    }

    private fun startVisualizerLoop() {
        thread(name = "VisualizerSpectrum", isDaemon = true) {
            val smooth = FloatArray(24)
            val bands = FloatArray(24)
            val zeroBands = FloatArray(24)
            val binStarts = IntArray(24)
            val binEnds = IntArray(24)
            val specBytes = ByteArray(24 * 4)
            val specBuf = ByteBuffer.wrap(specBytes).order(ByteOrder.LITTLE_ENDIAN)
            val specAddr = InetAddress.getByName("127.0.0.1")
            val specPkt = DatagramPacket(specBytes, specBytes.size, specAddr, 8087)

            var silentTicks = 100
            var visEnabled = false
            var fftBuf: ByteArray? = null

            var lastMixReport = -1000L
            var lastReportedPlaying: Boolean? = null
            fun sendUdpMusicState(playing: Boolean) {
                if (lastReportedPlaying == playing) return
                lastReportedPlaying = playing
                try {
                    val payload = JSONObject().put("cmd", "music_active").put("playing", playing).toString().toByteArray(Charsets.UTF_8)
                    val sock = specUdpSocket?.takeUnless { it.isClosed } ?: DatagramSocket().also { specUdpSocket = it }
                    val pkt = DatagramPacket(payload, payload.size, InetAddress.getByName("127.0.0.1"), 8087)
                    sock.send(pkt)
                } catch (_: Throwable) {}
            }

            fun sendUdpBands(arr: FloatArray) {
                try {
                    val sock = specUdpSocket?.takeUnless { it.isClosed } ?: DatagramSocket().also { specUdpSocket = it }
                    specBuf.clear()
                    for (b in 0 until 24) specBuf.putFloat(arr[b])
                    specPkt.length = specBytes.size
                    sock.send(specPkt)
                } catch (_: Throwable) {
                    // openstationd or loopback socket not ready yet
                }
            }

            try {
                while (running) {
                    // Report every app, including HDMI players and radio, even if FFT capture fails.
                    val nowMs = SystemClock.elapsedRealtime()
                    if (nowMs - lastMixReport >= 500) {
                        lastMixReport = nowMs
                        try {
                            val msg = JSONObject().put("cmd", "mix_active").put("say", true)
                                .put("playing", audioManager.isMusicActive)
                                .put("dp", if (dynProc == null) 0 else if (dynHasFullDsp) 2 else 1)
                                .put("cut", meterReductionQuarterDb).toString().toByteArray(Charsets.UTF_8)
                            val sock = specUdpSocket?.takeUnless { it.isClosed } ?: DatagramSocket().also { specUdpSocket = it }
                            sock.send(DatagramPacket(msg, msg.size, specAddr, 8087))
                        } catch (_: Throwable) {}
                    }
                    var curVis: Visualizer? = synchronized(visualizerLock) { visualizer }
                    if (curVis == null && running) {
                        var createdVis: Visualizer? = null
                        try {
                            val v = Visualizer(0)
                            createdVis = v
                            val cap = min(1024, Visualizer.getCaptureSizeRange()[1])
                            v.captureSize = cap
                            v.scalingMode = Visualizer.SCALING_MODE_NORMALIZED
                            // Optional on vendor ROMs. A missing meter must not disable the LED spectrum.
                            try { v.measurementMode = Visualizer.MEASUREMENT_MODE_PEAK_RMS } catch (_: Throwable) {}
                            val startActive = musicPlayer.getSnapshot().playing ||
                                audioManager.isMusicActive ||
                                LiveOrbState.assistantState != "idle"
                            v.enabled = startActive
                            visEnabled = startActive

                            val halfBins = cap / 2
                            for (b in 0 until 24) {
                                val t0 = b / 24.0
                                val t1 = (b + 1) / 24.0
                                val b0 = max(1, Math.pow(halfBins.toDouble(), t0).toInt())
                                val b1 = max(b0 + 1, min(halfBins - 1, Math.pow(halfBins.toDouble(), t1).toInt()))
                                binStarts[b] = b0
                                binEnds[b] = b1
                            }

                            var attached = false
                            synchronized(visualizerLock) {
                                if (running) {
                                    visualizer = v
                                    fftBuf = ByteArray(cap)
                                    visualizerActive = true
                                    curVis = v
                                    attached = true
                                } else {
                                    try { v.release() } catch (_: Throwable) {}
                                    visualizerActive = false
                                }
                            }
                            if (!attached) break
                            Log.i(TAG, "Audio Visualizer attached to session 0 (cap=$cap, enabled=$startActive)")
                        } catch (t: Throwable) {
                            try { createdVis?.release() } catch (_: Throwable) {}
                            visualizerActive = false
                            try { Thread.sleep(3000) } catch (_: InterruptedException) {}
                            continue
                        }
                    }

                    val v = curVis
                    val fft = fftBuf
                    if (v != null && fft != null && running) {
                        val audioLikelyActive = musicPlayer.getSnapshot().playing ||
                            audioManager.isMusicActive ||
                            LiveOrbState.assistantState != "idle"

                        if (!visEnabled) {
                            if (audioLikelyActive) {
                                try {
                                    v.enabled = true
                                    visEnabled = true
                                    silentTicks = 0
                                } catch (t: Throwable) {
                                    Log.w(TAG, "Visualizer resume error: ${t.message}")
                                    synchronized(visualizerLock) {
                                        if (visualizer === v) {
                                            try { v.release() } catch (_: Throwable) {}
                                            visualizer = null
                                        }
                                        visualizerActive = false
                                    }
                                    visEnabled = false
                                }
                            } else {
                                try { Thread.sleep(250) } catch (_: InterruptedException) {}
                                continue
                            }
                        }

                        try {
                            val rc = v.getFft(fft)
                            if (rc == Visualizer.SUCCESS) {
                                var peak = 0f
                                for (b in 0 until 24) {
                                    val b0 = binStarts[b]
                                    val b1 = binEnds[b]
                                    var sum = 0f
                                    for (k in b0..b1) {
                                        val re = fft[2 * k].toFloat()
                                        val im = fft[2 * k + 1].toFloat()
                                        sum += sqrt(re * re + im * im)
                                    }
                                    val mag = sum / max(1, b1 - b0 + 1)
                                    val norm = (ln(1f + mag * 0.45f) / 3.4f).coerceIn(0f, 1f)
                                    val prev = smooth[b]
                                    val sm = if (norm > prev) {
                                        prev * 0.35f + norm * 0.65f
                                    } else {
                                        prev * 0.72f + norm * 0.28f
                                    }
                                    smooth[b] = sm
                                    bands[b] = sm
                                    if (sm > peak) peak = sm
                                }

                                val isPlaying = musicPlayer.getSnapshot().playing
                                sendUdpMusicState(isPlaying)
                                if (peak > 0.025f) {
                                    silentTicks = 0
                                    zeroSpectrumSent = false
                                    LiveOrbState.updateMusicSpectrum(bands, isPlaying)
                                    sendUdpBands(bands)
                                } else if (silentTicks < 6) {
                                    silentTicks++
                                    LiveOrbState.updateMusicSpectrum(bands, isPlaying)
                                    sendUdpBands(bands)
                                } else {
                                    silentTicks++
                                    if (!zeroSpectrumSent) {
                                        zeroSpectrumSent = true
                                        smooth.fill(0f)
                                        LiveOrbState.updateMusicSpectrum(zeroBands, isPlaying)
                                        sendUdpBands(zeroBands)
                                    } else if (isPlaying != LiveOrbState.musicPlaying) {
                                        LiveOrbState.musicPlaying = isPlaying
                                    }
                                    if (silentTicks >= 45 && !audioLikelyActive && visEnabled) {
                                        try {
                                            v.enabled = false
                                            visEnabled = false
                                        } catch (_: Throwable) {}
                                        try { Thread.sleep(250) } catch (_: InterruptedException) {}
                                        continue
                                    }
                                }
                            }
                        } catch (t: Throwable) {
                            Log.w(TAG, "Visualizer capture error: ${t.message}")
                            synchronized(visualizerLock) {
                                if (visualizer === v) {
                                    try { v.release() } catch (_: Throwable) {}
                                    visualizer = null
                                }
                                visualizerActive = false
                            }
                            visEnabled = false
                        }
                    }
                    try { Thread.sleep(45) } catch (_: InterruptedException) {}
                }
            } finally {
                try { specUdpSocket?.close() } catch (_: Throwable) {}
                specUdpSocket = null
            }
        }
    }
}

internal fun PackageManager.appLaunchIntent(pkg: String): Intent? {
    getLeanbackLaunchIntentForPackage(pkg)?.let { return it }
    getLaunchIntentForPackage(pkg)?.let { return it }
    val settingsIntent = Intent(Settings.ACTION_SETTINGS).setPackage(pkg)
    return settingsIntent.takeIf { resolveActivity(it, 0) != null }
}
