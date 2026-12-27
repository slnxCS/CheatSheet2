package com.csheets.camlink

// ============ CamLink: фоновый мост «устройство ⇄ ИИ» ============
//
// Раньше вся логика жила в MainActivity и умирала вместе с экраном:
// при уходе в фон/погашении экрана Android усыпал сеть и опрос.
// Теперь:
//   * BridgeService — foreground-сервис (уведомление «мост активен»),
//     владеет WifiNetworkSpecifier-запросом, WifiLock + WakeLock —
//     связь и опрос /api/state живут с выключенным экраном;
//   * BridgeBus — журнал + события для UI (Activity только рисует);
//   * espRequest/espNetwork — общий транспорт (его же использует FileActivity).

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.graphics.Bitmap
import android.graphics.ImageDecoder
import android.net.ConnectivityManager
import android.net.Network
import android.net.NetworkCapabilities
import android.net.NetworkRequest
import android.net.wifi.WifiManager
import android.net.wifi.WifiNetworkSpecifier
import android.os.Build
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.os.PowerManager
import android.os.SystemClock
import android.util.Base64
import com.csheets.camlink.transport.postAi
import org.json.JSONArray
import org.json.JSONObject
import java.io.ByteArrayOutputStream
import java.io.IOException
import java.net.HttpURLConnection
import java.net.InetSocketAddress
import java.net.NoRouteToHostException
import java.net.Proxy
import java.net.URL
import java.net.URLEncoder
import java.nio.ByteBuffer
import java.util.TimeZone
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit

const val ANSWER_MAX = 3800           // буфер ответа на устройстве — 4096
const val DEFAULT_PROMPT =
    "Ты помогаешь на контрольной. Распознай вопрос на фото и дай краткий " +
    "правильный ответ: если тест с вариантами — укажи букву и одно предложение " +
    "почему; если развёрнутый вопрос — 2-3 предложения. Отвечай только по делу."

private const val ESP_IP = "192.168.4.1"

// Handle сети ESP — принадлежит сервису (живёт, пока живёт сервис)
@Volatile private var espNetwork: Network? = null
@Volatile private var espAndroidRoute: Network? = null

// Момент последнего УСПЕШНОГО запроса — «линк работал» (для шторм-капа EPERM)
@Volatile private var lastReqOkAt = 0L

// espRequest сбрасывает сюда при смерти линка (invalidateEsp сервиса)
private var espDeadHandler: ((Network, IOException) -> Unit)? = null

// Фото, прикреплённое в Activity (📎), — для doSend читает сервис
@Volatile var pendingPhoto: ByteArray? = null

private class EspRouteException(cause: IOException) :
    IOException("маршрут Android к $ESP_IP недоступен: ${cause.message}", cause)

private fun IOException.isEspBindingError(): Boolean =
    generateSequence<Throwable>(this) { it.cause }.mapNotNull { it.message }.any {
        it.contains("Binding socket") || it.contains("EPERM") || it.contains("EACCES")
    }

private fun readEspResponse(conn: HttpURLConnection): Pair<Int, ByteArray> {
    val code = conn.responseCode
    val stream = if (code in 200..299) conn.inputStream else conn.errorStream
    return code to (stream?.use { it.readBytes() } ?: ByteArray(0))
}

private fun verifyEspAndroidRoute(net: Network) {
    val conn = URL("http://$ESP_IP/api/state").openConnection(Proxy.NO_PROXY) as HttpURLConnection
    try {
        conn.connectTimeout = 3_000
        conn.readTimeout = 3_000
        conn.instanceFollowRedirects = false
        val (code, data) = readEspResponse(conn)
        val state = if (code == 200) runCatching { JSONObject(String(data, Charsets.UTF_8)) }.getOrNull()
            else null
        if (state == null || !state.has("state") || !state.has("id") || !state.has("seq")) {
            throw IOException("устройство не ответило на /api/state (HTTP $code)")
        }
        if (espNetwork != net) throw IOException("Wi-Fi устройства изменился")
    } finally {
        conn.disconnect()
    }
}

fun espRequest(path: String, method: String = "GET",
               headers: Map<String, String>? = null,
               body: ByteArray? = null): Pair<Int, ByteArray> {
    val net = espNetwork ?: throw IOException("нет связи с устройством")
    val url = URL("http://$ESP_IP$path")

    fun connect(useAndroidRoute: Boolean): HttpURLConnection {
        val conn = (if (useAndroidRoute) url.openConnection(Proxy.NO_PROXY)
                    else net.openConnection(url, Proxy.NO_PROXY)) as HttpURLConnection
        try {
            conn.connectTimeout = 5_000
            conn.readTimeout = if (path.startsWith("/api/photo") || path.startsWith("/api/file"))
                30_000 else 8_000
            conn.instanceFollowRedirects = false
            conn.requestMethod = method
            headers?.forEach { (k, v) -> conn.setRequestProperty(k, v) }
            val now = System.currentTimeMillis()
            conn.setRequestProperty("X-Time", (now / 1000).toString())
            conn.setRequestProperty("X-Tz", (TimeZone.getDefault().getOffset(now) / 1000).toString())
            conn.doOutput = body != null
            if (body != null) conn.setFixedLengthStreamingMode(body.size)
            conn.connect()
            return conn
        } catch (e: IOException) {
            conn.disconnect()
            throw e
        }
    }

    try {
        val conn = if (espAndroidRoute == net) {
            try {
                connect(useAndroidRoute = true)
            } catch (e: IOException) {
                throw EspRouteException(e)
            }
        } else {
            try {
                connect(useAndroidRoute = false)
            } catch (binding: IOException) {
                if (!binding.isEspBindingError() || espNetwork != net) throw binding

                // Android may reject an explicit Wi-Fi bind while still routing
                // this destination correctly via the VPN's IP exclusion.
                try {
                    verifyEspAndroidRoute(net)
                    connect(useAndroidRoute = true).also {
                        espAndroidRoute = net
                        BridgeBus.log("✔ ESP32 доступна по маршруту Android к $ESP_IP")
                    }
                } catch (e: IOException) {
                    throw EspRouteException(e).apply { addSuppressed(binding) }
                }
            }
        }

        try {
            // Route selection is complete before writing any request body.
            if (body != null) conn.outputStream.use { it.write(body) }
            val response = readEspResponse(conn)
            lastReqOkAt = System.currentTimeMillis()
            return response
        } finally {
            conn.disconnect()
        }
    } catch (e: IOException) {
        // A failed request is also a connectivity signal. Android can keep the
        // NetworkCallback alive while the ESP AP has disappeared, so relying
        // only on onLost/ENONET leaves the service polling a dead route forever.
        espDeadHandler?.invoke(net, e)
        throw e
    }
}

// ---------- Шина событий «сервис → UI» ----------
// Сервис пишет сюда; Activity при открытии подписывается и получает
// живой лог/статус, а после ухода в фон записи копятся в истории.

object BridgeBus {
    private const val HISTORY_MAX = 500
    private val history = ArrayList<String>()

    @Volatile var onLog: ((String) -> Unit)? = null
    @Volatile var onStatus: ((String) -> Unit)? = null
    @Volatile var onLink: ((Boolean) -> Unit)? = null
    @Volatile var onSendDone: (() -> Unit)? = null
    @Volatile var onAskDone: (() -> Unit)? = null
    @Volatile var lastStatus: String = ""
    @Volatile var linked: Boolean = false

    fun log(line: String) {
        synchronized(history) {
            history.add(line)
            while (history.size > HISTORY_MAX) history.removeAt(0)
        }
        onLog?.invoke(line)
    }

    fun replay(): List<String> = synchronized(history) { history.toList() }

    fun status(s: String) {
        lastStatus = s
        onStatus?.invoke(s)
    }

    fun link(connected: Boolean) {
        linked = connected
        onLink?.invoke(connected)
    }
}

class BridgeService : Service() {

    companion object {
        @Volatile var instance: BridgeService? = null

        // Вопрос с клавиатуры телефона → устройство → ИИ → ответ обратно
        fun submitQuestion(text: String, photo: ByteArray?): Boolean {
            val s = instance ?: return false
            s.exec.execute { s.doSend(text, photo) }
            return true
        }

        // Фото с устройства → ИИ → ответ (кнопка «📷» и «Отправить» с устройства)
        fun photoAsk(): Boolean {
            val s = instance ?: return false
            s.exec.execute { s.doPhotoAsk() }
            return true
        }

        fun reconnect() {
            val s = instance ?: return
            s.mainHandler.post {
                s.resetReconnect()
                s.reconnectEsp()
            }
        }
    }

    private lateinit var cm: ConnectivityManager
    private val mainHandler = Handler(Looper.getMainLooper())
    private val exec = Executors.newSingleThreadScheduledExecutor()
    private val prefs by lazy { getSharedPreferences("camlink", Context.MODE_PRIVATE) }

    private var netCallback: ConnectivityManager.NetworkCallback? = null
    private var connectFailed = false
    private var reconnectDelay = 2_000L
    private var reconnectPending = false
    private val reconnectTask = Runnable {
        reconnectPending = false
        if (espNetwork == null) reconnectEsp()
    }

    private var lastPollErrAt = 0L
    private var retryKey: String? = null
    private var retryAt = 0L
    private var retryDelay = 10_000L

    private lateinit var wifiLock: WifiManager.WifiLock
    private lateinit var wakeLock: PowerManager.WakeLock

    @Suppress("DEPRECATION")
    override fun onCreate() {
        super.onCreate()
        instance = this
        cm = getSystemService(Context.CONNECTIVITY_SERVICE) as ConnectivityManager
        startAsForeground()

        // Радио и CPU не засыпают с выключенным экраном — иначе
        // система урежет Wi-Fi и оборвёт опрос/сокеты в фоне.
        val wm = applicationContext.getSystemService(Context.WIFI_SERVICE) as WifiManager
        // Since Android 14 HIGH_PERF behaves as a screen-on LOW_LATENCY lock.
        // The active network request and Doze exemption handle background use.
        if (Build.VERSION.SDK_INT < 34) {
            wifiLock = wm.createWifiLock(WifiManager.WIFI_MODE_FULL_HIGH_PERF, "camlink:wifi")
            wifiLock.acquire()
        }
        val pm = getSystemService(Context.POWER_SERVICE) as PowerManager
        wakeLock = pm.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "camlink:bridge")
        wakeLock.acquire()

        espDeadHandler = { network, error -> invalidateEsp(network, error) }
        connectEsp()
        exec.scheduleWithFixedDelay({
            if (espNetwork != null) pollSend()
        }, 0, 2, TimeUnit.SECONDS)
        prefs.edit().putBoolean("bridge_active", true).apply()
        BridgeBus.log("Мост запущен в фоне (уведомление «CamLink»)")
        if (!pm.isIgnoringBatteryOptimizations(packageName)) {
            BridgeBus.log("Для работы в режиме сна разрешите CamLink фоновый доступ к батарее.")
        }
    }

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        // На каждый startForegroundService — подтверждаем foreground-состояние
        // (иначе система убьёт сервис за 5 с без вызова startForeground)
        startAsForeground()
        return START_STICKY
    }

    // Вызывает Activity при открытии: если прошлая попытка подключения
    // не удалась (диалог не показывался в фоне) — повторяем при ней.
    fun ensureConnected() {
        if (connectFailed && espNetwork == null) {
            resetReconnect()
            reconnectEsp()
        }
    }

    override fun onDestroy() {
        resetReconnect()
        releaseNetworkRequest()
        espNetwork = null
        espAndroidRoute = null
        espDeadHandler = null
        if (::wifiLock.isInitialized && wifiLock.isHeld) wifiLock.release()
        if (wakeLock.isHeld) wakeLock.release()
        instance = null
        exec.shutdownNow()
        super.onDestroy()
    }

    private fun startAsForeground() {
        val nm = getSystemService(NotificationManager::class.java)
        val channel = NotificationChannel("bridge", "Фоновый мост",
            NotificationManager.IMPORTANCE_LOW)
        channel.setShowBadge(false)
        nm.createNotificationChannel(channel)
        val notification = Notification.Builder(this, "bridge")
            .setSmallIcon(android.R.drawable.ic_dialog_info)
            .setContentTitle("CamLink — мост активен")
            .setContentText("Опрос ESP32 в фоне")
            .setContentIntent(PendingIntent.getActivity(this, 0,
                Intent(this, MainActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP),
                PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT))
            .setOngoing(true)
            .build()
        startForeground(1, notification,
            ServiceInfo.FOREGROUND_SERVICE_TYPE_CONNECTED_DEVICE)
    }

    // ---------- Подключение к SoftAP устройства ----------

    private fun connectEsp() {
        if (netCallback != null) return
        connectFailed = false

        val wifi = applicationContext.getSystemService(WifiManager::class.java)
        if (!wifi.isWifiEnabled) {
            connectFailed = true
            BridgeBus.status("Жду включения Wi-Fi")
            scheduleAutoReconnect()
            return
        }

        val ssid = prefs.getString("ssid", "CSCAM")!!
        val pass = prefs.getString("pass", "cscam1234")!!
        val specifier = try {
            WifiNetworkSpecifier.Builder().setSsid(ssid).setWpa2Passphrase(pass).build()
        } catch (e: IllegalArgumentException) {
            BridgeBus.status("Проверьте пароль в настройках CamLink")
            BridgeBus.log("Ошибка сети: ${e.message}")
            return
        }

        val request = NetworkRequest.Builder()
            .addTransportType(NetworkCapabilities.TRANSPORT_WIFI)
            .removeCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)
            .setNetworkSpecifier(specifier)
            .build()

        val cb = object : ConnectivityManager.NetworkCallback() {
            override fun onAvailable(network: Network) {
                if (netCallback !== this) return
                if (espNetwork != network) espAndroidRoute = null
                espNetwork = network
                connectFailed = false
                resetReconnect()
                BridgeBus.log("✔ Подключено к устройству ($ssid)")
                BridgeBus.status("Подключено — чат на устройстве")
                BridgeBus.link(true)
            }

            override fun onLost(network: Network) {
                if (netCallback !== this || espNetwork != network) return
                beginReconnect("Нет связи — переподключаюсь")
            }

            override fun onUnavailable() {
                if (netCallback !== this) return
                // Android has released this request after the timeout or denial.
                netCallback = null
                beginReconnect("Жду Wi-Fi устройства или подтверждение Android")
            }
        }
        netCallback = cb
        BridgeBus.status("Подключение к $ssid…")
        try {
            cm.requestNetwork(request, cb, mainHandler, 30_000)
        } catch (e: RuntimeException) {
            netCallback = null
            BridgeBus.log("Запрос Wi-Fi: ${e.message}")
            beginReconnect("Android пока не подключил Wi-Fi устройства")
        }
    }

    private fun releaseNetworkRequest() {
        val callback = netCallback ?: return
        netCallback = null
        try {
            cm.unregisterNetworkCallback(callback)
        } catch (_: IllegalArgumentException) {
            // A timed-out request may already have been released by Android.
        }
    }

    private fun reconnectEsp() {
        releaseNetworkRequest()
        espNetwork = null
        espAndroidRoute = null
        BridgeBus.link(false)
        connectEsp()
    }

    private fun resetReconnect() {
        mainHandler.removeCallbacks(reconnectTask)
        reconnectPending = false
        reconnectDelay = 2_000
    }

    private fun scheduleAutoReconnect() {
        if (reconnectPending) return
        reconnectPending = true
        mainHandler.postDelayed(reconnectTask, reconnectDelay)
        reconnectDelay = (reconnectDelay * 2).coerceAtMost(60_000)
    }

    private fun beginReconnect(status: String) {
        espNetwork = null
        espAndroidRoute = null
        connectFailed = true
        BridgeBus.link(false)
        BridgeBus.status(status)
        scheduleAutoReconnect()
    }

    private fun invalidateEsp(network: Network, error: IOException) {
        mainHandler.post {
            if (espNetwork != network) return@post
            BridgeBus.log("! Связь прервана: ${error.message}")
            beginReconnect("Нет маршрута к ESP32 — переподключаюсь")
        }
    }

    // ---------- Отправка (вызывается из Activity через companion) ----------

    // Текст (± фото) → вопрос сразу на устройство → ИИ → ответ на устройство
    private fun doSend(text: String, photo: ByteArray?) {
        val headers = mutableMapOf("X-Id" to "chat")
        if (text.isNotEmpty()) {
            headers["X-Question"] = URLEncoder.encode(text, "UTF-8")
            BridgeBus.log("вопрос: ${text.length} симв → устройство")
        }
        try {
            if (text.isNotEmpty()) {
                val (code, _) = espRequest("/api/question", "POST",
                    mapOf("X-Question" to headers["X-Question"]!!), ByteArray(0))
                if (code != 200) throw IOException("Устройство не приняло вопрос (HTTP $code)")
            } else {
                val (code, _) = espRequest("/api/state")
                if (code != 200) throw IOException("Устройство недоступно (HTTP $code)")
            }

            // 2) ИИ через мобильный интернет, 3) ответ обратно
            BridgeBus.status("ИИ думает…")
            val answer = callAi(photo, text).trim()
            BridgeBus.log("ответ ИИ: ${answer.length} симв")
            val (code, _) = espRequest("/api/answer", "POST",
                headers + ("Content-Type" to "text/plain; charset=utf-8"),
                answer.take(ANSWER_MAX).toByteArray(Charsets.UTF_8))
            if (code == 200) {
                pendingPhoto = null
                BridgeBus.status("Готово — ответ на экране устройства")
            } else {
                BridgeBus.log("устройство: ответ не принят (HTTP $code)")
                BridgeBus.status("ИИ ответил, устройство недоступно")
            }
        } catch (e: Exception) {
            BridgeBus.log("ОШИБКА: ${e.message}")
            BridgeBus.status("Ошибка: ${e.message}")
            // сорванный вопрос не должен остаться «…» навсегда
            try {
                if (text.isNotEmpty())
                    espRequest("/api/answer", "POST",
                        headers + ("Content-Type" to "text/plain; charset=utf-8"),
                        "⚠ ${e.message}".toByteArray(Charsets.UTF_8))
            } catch (_: Exception) {}
        } finally {
            BridgeBus.onSendDone?.invoke()
        }
    }

    private fun doPhotoAsk() {
        try {
            runPhotoAsk()
        } catch (e: Exception) {
            BridgeBus.log("ОШИБКА: ${e.message}")
            BridgeBus.status("Ошибка: ${e.message}")
        } finally {
            BridgeBus.onAskDone?.invoke()
        }
    }

    private fun observeSend(state: JSONObject): String? {
        val send = state.optLong("send")
        val photo = state.optLong("id")
        val filename = state.optString("name")
        val previous = DeviceSendCursor(
            prefs.getLong("send_epoch", 0),
            prefs.getLong("send_seq", 0),
            prefs.getLong("send_photo", 0),
            prefs.getString("send_filename", "").orEmpty()
        )
        val current = previous.observe(send, photo, filename)
        val first = !prefs.contains("send_seq")
        if (first || current != previous) {
            val edit = prefs.edit()
                .putLong("send_epoch", current.epoch)
                .putLong("send_seq", send)
                .putLong("send_photo", photo)
                .putString("send_filename", filename)
            // An answer already on the ESP when upgrading belongs to the old bridge.
            if (first && send > 0 && state.optInt("state") == 3) {
                edit.putString("send_completed", current.key)
            }
            edit.apply()
        }
        return current.key.takeIf { send > 0 && photo > 0 }
    }

    private data class PhotoReply(val answer: String, val question: String, val failed: Boolean = false)

    private fun pendingSendKey(state: JSONObject): String? =
        if (state.has("boot")) DeviceAiRequest.pending(state)?.key else observeSend(state)

    private fun pollSend() {
        var key: String? = null
        try {
            val (code, data) = espRequest("/api/state")
            if (code != 200) return
            val state = JSONObject(String(data, Charsets.UTF_8))
            val request = DeviceAiRequest.pending(state)
            key = pendingSendKey(state) ?: return
            if (key == prefs.getString("send_completed", null)) return

            if (retryKey != key) {
                retryKey = key
                retryAt = 0
                retryDelay = 10_000
                val kind = if (request?.photo == false) "текст" else "фото"
                BridgeBus.log("Запрос с ESP32: $kind (#${request?.token?.substringAfter(':') ?: state.optLong("send")})")
            }
            if (SystemClock.elapsedRealtime() < retryAt) return

            val cached = prefs.getString("send_reply", null)
            val cachedQuestion = prefs.getString("send_question", "").orEmpty()
            val reply = if (prefs.getString("send_reply_key", null) == key && cached != null) {
                PhotoReply(cached, cachedQuestion, prefs.getBoolean("send_reply_failed", false))
            } else {
                val generated = if (request != null) requestDeviceAnswer(request) else requestPhotoAnswer()
                // Keep the response across reconnects, including a final provider error.
                if (!prefs.edit()
                        .putString("send_reply_key", key)
                        .putString("send_reply", generated.answer)
                        .putString("send_question", generated.question)
                        .putBoolean("send_reply_failed", generated.failed)
                        .commit()) {
                    throw IOException("Не удалось сохранить ответ на телефоне")
                }
                generated
            }

            val (currentCode, currentData) = espRequest("/api/state")
            if (currentCode != 200) throw IOException("Устройство недоступно (HTTP $currentCode)")
            if (pendingSendKey(JSONObject(String(currentData, Charsets.UTF_8))) != key) return

            deliverPhotoAnswer(reply, request?.token)
            prefs.edit().putString("send_completed", key)
                .remove("send_reply_key").remove("send_reply").remove("send_question")
                .remove("send_reply_failed").apply()
            retryKey = null
            retryAt = 0
        } catch (e: Exception) {
            if (e is InterruptedException) {
                Thread.currentThread().interrupt()
                return
            }
            if (key != null) {
                retryAt = SystemClock.elapsedRealtime() + retryDelay
                retryDelay = (retryDelay * 2).coerceAtMost(120_000)
                BridgeBus.status("Запрос ожидает повтора")
                BridgeBus.log("! Запрос в фоне: ${e.message}")
            } else if (SystemClock.elapsedRealtime() - lastPollErrAt > 30_000) {
                lastPollErrAt = SystemClock.elapsedRealtime()
                BridgeBus.log("! фон-опрос /api/state: ${e.message?.take(100)}")
            }
        }
    }

    private fun runPhotoAsk() {
        val (code, data) = espRequest("/api/state")
        if (code != 200) throw IOException("Устройство недоступно (HTTP $code)")
        if (JSONObject(String(data, Charsets.UTF_8)).optLong("id") == 0L) {
            BridgeBus.status("Фото нет — снимите его на устройстве")
            return
        }
        deliverPhotoAnswer(requestPhotoAnswer())
    }

    private fun requestPhotoAnswer(): PhotoReply {
        BridgeBus.status("Качаю фото с устройства…")
        val (code, photo) = espRequest("/api/photo")
        if (code != 200 || photo.isEmpty()) throw IOException("Фото недоступно (HTTP $code)")
        BridgeBus.log("Фото: ${photo.size / 1024} КБ")

        val question = detectPendingQuestion()
        BridgeBus.status("ИИ думает…")
        return try {
            val answer = callAi(photo, question).take(ANSWER_MAX)
            BridgeBus.log("Ответ ИИ: ${answer.length} симв")
            PhotoReply(answer, question)
        } catch (e: IOException) {
            if (!isFinalAiFailure(e)) throw e
            val text = "Ошибка ИИ: ${e.message}"
            BridgeBus.log(text)
            PhotoReply(text, question, failed = true)
        }
    }

    private fun requestDeviceAnswer(request: DeviceAiRequest): PhotoReply {
        return try {
            val photo = if (request.photo) {
                BridgeBus.status("Качаю фото с устройства…")
                val encoded = URLEncoder.encode(request.token, "UTF-8")
                val (code, bytes) = espRequest("/api/photo?request=$encoded")
                if (code == 404) throw AiReplyException(ReplyFailure.REJECTED, "Фото запроса недоступно")
                if (code != 200 || bytes.isEmpty()) throw IOException("Фото недоступно (HTTP $code)")
                BridgeBus.log("Фото: ${bytes.size / 1024} КБ")
                bytes
            } else null
            BridgeBus.status("ИИ думает…")
            val answer = request.length.fit(callAi(photo, request.text, request.length))
            BridgeBus.log("Ответ ИИ: ${answer.length} симв")
            PhotoReply(answer, request.text)
        } catch (e: IOException) {
            if (!isFinalAiFailure(e)) throw e
            val error = "Ошибка ИИ: ${e.message}"
            BridgeBus.log(error)
            PhotoReply(error, request.text, failed = true)
        }
    }

    private fun deliverPhotoAnswer(reply: PhotoReply, token: String? = null) {
        val headers = mutableMapOf(
            "X-Id" to "auto",
            "Content-Type" to "text/plain; charset=utf-8")
        if (token != null) headers["X-Request-Id"] = token
        else if (reply.question.isNotEmpty()) headers["X-Question"] = URLEncoder.encode(reply.question, "UTF-8")
        val (code, _) = espRequest("/api/answer", "POST", headers, reply.answer.toByteArray(Charsets.UTF_8))
        if (code != 200) throw IOException("Устройство не приняло ответ (HTTP $code)")
        BridgeBus.status(if (reply.failed) reply.answer else "Готово — ответ на экране устройства")
    }

    // Последняя «висящая» вопрос-запись (t=2), набранная на телефоне
    private fun detectPendingQuestion(): String {
        return try {
            val (c, d) = espRequest("/api/history")
            if (c != 200) return ""
            val arr = JSONArray(String(d, Charsets.UTF_8))
            if (arr.length() == 0) return ""
            val last = arr.getJSONObject(arr.length() - 1)
            if (last.getInt("t") == 2) last.optString("q", "") else ""
        } catch (_: Exception) {
            ""
        }
    }

    // ---------- Изображение ----------

    private fun preparePhoto(jpeg: ByteArray): ByteArray {
        val bmp = ImageDecoder.decodeBitmap(ImageDecoder.createSource(ByteBuffer.wrap(jpeg))) { decoder, info, _ ->
            // ImageDecoder applies Exif orientation before returning the bitmap.
            decoder.allocator = ImageDecoder.ALLOCATOR_SOFTWARE
            val width = info.size.width
            val height = info.size.height
            val scale = 1600f / maxOf(width, height)
            if (scale < 1f) {
                decoder.setTargetSize(
                    (width * scale).toInt().coerceAtLeast(1),
                    (height * scale).toInt().coerceAtLeast(1)
                )
            }
        }
        try {
            val output = ByteArrayOutputStream()
            if (!bmp.compress(Bitmap.CompressFormat.JPEG, 92, output)) {
                throw IOException("Не удалось подготовить снимок")
            }
            return output.toByteArray()
        } finally {
            bmp.recycle()
        }
    }

    // ---------- Вызов API ИИ (через мобильный интернет) ----------

    private fun callAi(photo: ByteArray?, userText: String, length: DeviceReplyLength? = null): String {
        val key = prefs.getString("key", "")!!
        if (key.isBlank()) throw AiReplyException(ReplyFailure.REJECTED, "Нет API-ключа (Настройки)")
        val provider = prefs.getString("provider", "gemini")!!
        val model = prefs.getString("model", "")!!.ifBlank {
            when (provider) {
                "openai"     -> "gpt-4o-mini"
                "openrouter" -> "openrouter/free"   // роутер: сам выберет free-модель с vision
                else         -> "gemini-3.6-flash"        // бесплатный тариф AI Studio
            }
        }

        val openAiUrl =
            if (provider == "openrouter") "https://openrouter.ai/api/v1/chat/completions"
            else "https://api.openai.com/v1/chat/completions"

        if (photo == null) {
            val text = length?.prompt(userText) ?: userText
            return if (provider == "gemini") geminiText(key, text, model)
            else openAiText(key, text, openAiUrl, model)
        }

        val prompt = prefs.getString("prompt", DEFAULT_PROMPT)!!
        val instructions = if (userText.isEmpty()) prompt else "$prompt\n\nВопрос: $userText"
        val visionPrompt = length?.prompt(instructions) ?: instructions
        val b64 = try {
            Base64.encodeToString(preparePhoto(photo), Base64.NO_WRAP)
        } catch (e: IOException) {
            throw AiReplyException(ReplyFailure.REJECTED, "Не удалось прочитать фото")
        }
        if (provider == "gemini") return callGemini(key, visionPrompt, b64, model)

        val isOpenRouter = provider == "openrouter"
        // DeepSeek Flash can spend its entire output allowance on reasoning.
        val lowEffort = isOpenRouter && model.startsWith("deepseek/deepseek-v4.1-flash")
        val budget = if (isOpenRouter) 4096 else 1200
        return try {
            callOpenAi(key, visionPrompt, b64, openAiUrl, model, budget, lowEffort)
        } catch (e: AiReplyException) {
            val nextBudget = when {
                e.reason == ReplyFailure.TOKEN_LIMIT && isOpenRouter -> 6144
                e.reason == ReplyFailure.EMPTY -> budget
                else -> throw e
            }
            BridgeBus.log("ИИ: ${e.message}; один повтор (лимит $nextBudget)")
            callOpenAi(key, visionPrompt, b64, openAiUrl, model, nextBudget, lowEffort)
        }
    }

    // Прокси для запросов к ИИ (например, локальный порт Happ:
    // в Happ включить «Разрешить LAN-подключения» → вписать порт сюда).
    // Формат: host:port (HTTP) | http://host:port | socks5://host:port.
    // Локальные запросы к устройству (espRequest) прокси НЕ используют.
    private fun aiProxy(): Proxy? {
        val raw = prefs.getString("ai_proxy", "")!!.trim()
        if (raw.isEmpty()) return null
        var s = raw
        val type = when {
            s.startsWith("socks5://") -> { s = s.removePrefix("socks5://"); Proxy.Type.SOCKS }
            s.startsWith("socks://")  -> { s = s.removePrefix("socks://");  Proxy.Type.SOCKS }
            s.startsWith("http://")  -> { s = s.removePrefix("http://");  Proxy.Type.HTTP }
            s.startsWith("https://") -> { s = s.removePrefix("https://"); Proxy.Type.HTTP }
            else -> Proxy.Type.HTTP
        }
        val i = s.lastIndexOf(':')
        if (i <= 0 || i == s.length - 1)
            throw IOException("прокси для ИИ: нужен формат host:port")
        val port = s.substring(i + 1).toIntOrNull()
            ?: throw IOException("прокси для ИИ: порт должен быть числом")
        return Proxy(type, InetSocketAddress(s.substring(0, i), port))
    }

    private fun postJson(urlStr: String, json: JSONObject,
                         headers: Map<String, String> = emptyMap()): JSONObject {
        val rawBody = json.toString().toByteArray(Charsets.UTF_8)
        val auth = headers["Authorization"]
        if (prefs.getBoolean("ai_relay", AiRelay.installed(this))) {
            BridgeBus.log("ИИ → CamLink AI через VPN")
            return JSONObject(AiRelay.post(this, urlStr, rawBody, auth))
        }

        val url = URL(urlStr)
        val proxy = aiProxy()
        val conn = (if (proxy != null) url.openConnection(proxy)
                    else url.openConnection()) as HttpURLConnection
        if (proxy != null) BridgeBus.log("ИИ: ${url.host} → прокси ${proxy.address()}")
        return JSONObject(postAi(conn, rawBody, auth))
    }

    private fun openAiText(key: String, text: String,
                           url: String, model: String): String {
        val body = JSONObject()
            .put("model", model)
            .put("max_tokens", 1200)
            .put("messages", JSONArray().put(
                JSONObject().put("role", "user").put("content", text)))
        val resp = postJson(url, body,
            mapOf("Authorization" to "Bearer $key"))
        return openAiReply(resp, BridgeBus::log)
    }

    private fun geminiText(key: String, text: String, model: String): String {
        val body = JSONObject().put("contents", JSONArray().put(
            JSONObject().put("role", "user")
                .put("parts", JSONArray().put(JSONObject().put("text", text)))))
        val resp = postJson(
            "https://generativelanguage.googleapis.com/v1beta/models/" +
            "$model:generateContent?key=$key", body)
        return geminiReply(resp, BridgeBus::log)
    }

    private fun callOpenAi(key: String, prompt: String, b64: String,
                           url: String, model: String, budget: Int, lowEffort: Boolean): String {
        val content = JSONArray()
            .put(JSONObject().put("type", "text").put("text", prompt))
            .put(JSONObject().put("type", "image_url")
                .put("image_url", JSONObject().put("url", "data:image/jpeg;base64,$b64")))
        val body = JSONObject()
            .put("model", model)
            .put("max_tokens", budget)
            .put("messages", JSONArray().put(
                JSONObject().put("role", "user").put("content", content)))
        if (lowEffort) body.put("reasoning", JSONObject().put("effort", "low"))
        val resp = postJson(url, body,
            mapOf("Authorization" to "Bearer $key"))
        return openAiReply(resp, BridgeBus::log)
    }

    private fun callGemini(key: String, prompt: String, b64: String,
                           model: String): String {
        val parts = JSONArray()
            .put(JSONObject().put("text", prompt))
            .put(JSONObject().put("inline_data",
                JSONObject().put("mime_type", "image/jpeg").put("data", b64)))
        val body = JSONObject().put("contents", JSONArray().put(
            JSONObject().put("role", "user").put("parts", parts)))
        val resp = postJson(
            "https://generativelanguage.googleapis.com/v1beta/models/" +
            "$model:generateContent?key=$key", body)
        return geminiReply(resp, BridgeBus::log)
    }
}
