package com.csheets.camlink

import android.app.Activity
import android.app.AlertDialog
import android.content.ContentValues
import android.content.Context
import android.content.Intent
import android.net.Uri
import android.net.wifi.WifiManager
import android.os.Build
import android.os.Bundle
import android.os.Environment
import android.os.Handler
import android.os.Looper
import android.os.PowerManager
import android.provider.OpenableColumns
import android.provider.Settings
import android.provider.MediaStore
import android.text.InputType
import android.view.View
import android.widget.Button
import android.widget.EditText
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.Spinner
import android.widget.Switch
import android.widget.ArrayAdapter
import android.widget.ListView
import android.widget.TextView
import org.json.JSONArray
import java.io.IOException
import java.net.URLEncoder
import java.util.UUID
import java.util.concurrent.Executors
import kotlin.concurrent.thread

/*
 * CamLink — посредник «телефон ⇄ устройство CheatSheet2 ⇄ ИИ».
 *
 * Сам чат живёт на УСТРОЙСТВЕ (экран «ИИ»). Телефон только:
 *   1) принимает текст с клавиатуры и фото (устройство / галерея),
 *   2) немедленно шлёт вопрос на устройство (POST /api/question),
 *   3) спрашивает ИИ через мобильный интернет,
 *   4) доставляет ответ (POST /api/answer) — он дописывается в вопрос.
 *
 * Подключение: WifiNetworkSpecifier (Android 10+) — локальная сеть к SoftAP
 * «CSCAM», мобильный интернет остаётся для API ИИ.
 *
 * Вся рабочая логика (сеть, опрос /api/state, вызовы ИИ) живёт в
 * BridgeService — foreground-сервисе, который переживает уход приложения
 * в фон и погашение экрана. Activity здесь только рисует и подписывается
 * на журнал через BridgeBus.
 */
class MainActivity : Activity() {

    private lateinit var tvStatus: TextView
    private lateinit var tvLink: TextView
    private lateinit var tvRelay: TextView
    private lateinit var tvLog: TextView
    private lateinit var etInput: EditText
    private lateinit var btnSend: Button
    private lateinit var btnQuick: Button
    private val mainHandler = Handler(Looper.getMainLooper())
    private val exec = Executors.newSingleThreadExecutor()

    private val prefs by lazy { getSharedPreferences("camlink", Context.MODE_PRIVATE) }

    // ---------- Жизненный цикл ----------

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        buildUi()
        attachBus()
        startForegroundService(Intent(this, BridgeService::class.java))
        maybePromptWifi()
        maybeAskBattery()
        // Если прошлый старт сервиса не смог показать системный диалог
        // подключения (приложение было в фоне) — повторяем, пока мы на виду.
        BridgeService.instance?.ensureConnected()
    }

    override fun onResume() {
        super.onResume()
        updateRelayLabel()
    }

    override fun onDestroy() {
        BridgeBus.onLog = null
        BridgeBus.onStatus = null
        BridgeBus.onLink = null
        BridgeBus.onSendDone = null
        BridgeBus.onAskDone = null
        exec.shutdownNow()
        super.onDestroy()
    }

    // Подписка на журнал моста: реплей истории + живые обновления
    private fun attachBus() {
        BridgeBus.onLog = { line -> mainHandler.post { appendLog(line) } }
        BridgeBus.onStatus = { s -> mainHandler.post { tvStatus.text = s } }
        BridgeBus.onLink = { linked -> mainHandler.post { showLink(linked) } }
        BridgeBus.onSendDone = { mainHandler.post { btnSend.isEnabled = true } }
        BridgeBus.onAskDone = { mainHandler.post { btnQuick.isEnabled = BridgeBus.linked } }
        BridgeBus.replay().forEach { appendLog(it) }
        if (BridgeBus.lastStatus.isNotEmpty()) tvStatus.text = BridgeBus.lastStatus
        showLink(BridgeBus.linked)
    }

    private fun showLink(linked: Boolean) {
        btnQuick.isEnabled = linked
        tvLink.text = if (linked) "●  ESP32 подключена" else "○  ESP32 недоступна"
        tvLink.setTextColor(if (linked) CamTheme.accent else CamTheme.warning)
    }

    private fun updateRelayLabel() {
        val enabled = prefs.getBoolean("ai_relay", AiRelay.installed(this))
        tvRelay.text = when {
            !enabled -> "ИИ через CamLink"
            AiRelay.installed(this) -> "ИИ через CamLink AI"
            else -> "Нужен второй APK CamLink AI"
        }
        tvRelay.setTextColor(if (enabled && !AiRelay.installed(this)) CamTheme.warning else CamTheme.muted)
    }

    private fun appendLog(msg: String) {
        tvLog.append(msg + "\n")
        (tvLog.parent as? ScrollView)?.post {
            (tvLog.parent as ScrollView).fullScroll(View.FOCUS_DOWN)
        }
    }

    @Suppress("DEPRECATION")
    private fun maybePromptWifi() {
        val wifi = applicationContext.getSystemService(Context.WIFI_SERVICE) as WifiManager
        if (!wifi.isWifiEnabled) {
            status("WiFi выключен — включаю настройки")
            try { startActivity(Intent(Settings.ACTION_WIFI_SETTINGS)) } catch (_: Exception) {}
            log("! Включите WiFi и вернитесь в приложение (кнопка ↻)")
        }
    }

    // Android режет сеть фоновым приложениям (Doze) — просим исключение,
    // иначе с выключенным экраном связь с устройством будет обрываться.
    private fun maybeAskBattery() {
        if (prefs.getBoolean("battAsked", false)) return
        val pm = getSystemService(PowerManager::class.java)
        if (pm.isIgnoringBatteryOptimizations(packageName)) return
        prefs.edit().putBoolean("battAsked", true).apply()
        openBatteryAccess()
    }

    private fun openBatteryAccess() {
        val pm = getSystemService(PowerManager::class.java)
        val intent = if (pm.isIgnoringBatteryOptimizations(packageName)) {
            Intent(Settings.ACTION_APPLICATION_DETAILS_SETTINGS, Uri.parse("package:$packageName"))
        } else {
            Intent(Settings.ACTION_REQUEST_IGNORE_BATTERY_OPTIMIZATIONS, Uri.parse("package:$packageName"))
        }
        try {
            startActivity(intent)
        } catch (_: android.content.ActivityNotFoundException) {
            log("Откройте настройки батареи Android и разрешите фоновую работу CamLink.")
        }
    }

    private fun openNotificationAccess() {
        if (Build.VERSION.SDK_INT >= 33 &&
            checkSelfPermission(android.Manifest.permission.POST_NOTIFICATIONS) !=
            android.content.pm.PackageManager.PERMISSION_GRANTED) {
            requestPermissions(arrayOf(android.Manifest.permission.POST_NOTIFICATIONS), 300)
        } else {
            startActivity(Intent(Settings.ACTION_APP_NOTIFICATION_SETTINGS)
                .putExtra(Settings.EXTRA_APP_PACKAGE, packageName))
        }
    }

    // ---------- Интерфейс (программный, без XML) ----------

    private fun buildUi() {
        val root = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setBackgroundColor(CamTheme.page)
            setPadding(dp(20), dp(14), dp(20), dp(12))
        }
        val bar = LinearLayout(this).apply {
            gravity = android.view.Gravity.CENTER_VERTICAL
            addView(TextView(this@MainActivity).apply {
                text = "CamLink"
                heading(30f)
            }, LinearLayout.LayoutParams(0, -2, 1f))
            addView(action("Файлы") {
                startActivity(Intent(this@MainActivity, FileActivity::class.java))
            })
            addView(action("⚙") { openSettings() }.apply { contentDescription = "Настройки" },
                LinearLayout.LayoutParams(dp(48), -2).apply { marginStart = dp(6) })
        }
        root.addView(bar, LinearLayout.LayoutParams(-1, -2).apply { bottomMargin = dp(12) })

        val connection = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            background = surface(CamTheme.panel, 22, CamTheme.line)
            setPadding(dp(16), dp(10), dp(12), dp(14))
        }
        val linkRow = LinearLayout(this).apply { gravity = android.view.Gravity.CENTER_VERTICAL }
        tvLink = TextView(this).apply { heading(17f) }
        linkRow.addView(tvLink, LinearLayout.LayoutParams(0, -2, 1f))
        linkRow.addView(action("↻") { BridgeService.reconnect() }.apply {
            contentDescription = "Переподключить ESP32"
        }, LinearLayout.LayoutParams(dp(48), -2))
        connection.addView(linkRow)
        tvRelay = TextView(this).apply { textSize = 13f }
        connection.addView(tvRelay)
        tvStatus = TextView(this).apply {
            text = "Подключение к CSCAM…"
            textSize = 14f
            setTextColor(CamTheme.text)
            setPadding(0, dp(5), 0, 0)
        }
        connection.addView(tvStatus)
        root.addView(connection, LinearLayout.LayoutParams(-1, -2))

        val journal = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            background = surface(CamTheme.panel, 20, CamTheme.line)
            setPadding(dp(15), dp(12), dp(15), dp(12))
        }
        journal.addView(TextView(this).apply {
            text = "Журнал"
            heading(15f)
            setPadding(0, 0, 0, dp(7))
        })
        val scroll = ScrollView(this).apply { isFillViewport = true }
        tvLog = TextView(this).apply {
            textSize = 12f
            setTextColor(CamTheme.muted)
            typeface = android.graphics.Typeface.MONOSPACE
            setLineSpacing(dp(3).toFloat(), 1f)
            setTextIsSelectable(true)
        }
        scroll.addView(tvLog)
        journal.addView(scroll, LinearLayout.LayoutParams(-1, 0, 1f))
        root.addView(journal, LinearLayout.LayoutParams(-1, 0, 1f).apply {
            topMargin = dp(12)
            bottomMargin = dp(12)
        })

        val composer = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            background = surface(CamTheme.panel, 22, CamTheme.line)
            setPadding(dp(10), dp(10), dp(10), dp(10))
        }
        etInput = EditText(this).apply {
            hint = "Вопрос для ИИ"
            maxLines = 3
            minHeight = dp(52)
            textSize = 16f
            inputType = InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_FLAG_MULTI_LINE
            setTextColor(CamTheme.text)
            setHintTextColor(CamTheme.muted)
            setPadding(dp(12), dp(9), dp(12), dp(9))
            background = surface(CamTheme.page, 14)
        }
        composer.addView(etInput, LinearLayout.LayoutParams(-1, -2).apply { bottomMargin = dp(8) })
        val controls = LinearLayout(this)
        controls.addView(action("＋") { attachMenu() }.apply {
            contentDescription = "Прикрепить фото"
        }, LinearLayout.LayoutParams(dp(48), -2))
        btnQuick = action("Спросить о фото") { quickAsk() }
        controls.addView(btnQuick, LinearLayout.LayoutParams(0, -2, 1f).apply {
            marginStart = dp(6)
            marginEnd = dp(6)
        })
        btnSend = action("Отправить", primary = true) { send() }
        controls.addView(btnSend)
        composer.addView(controls)
        root.addView(composer)
        setContentView(root)
        updateRelayLabel()
    }

    private fun log(msg: String) = BridgeBus.log(msg)

    private fun status(msg: String) = BridgeBus.status(msg)

    // ---------- Отправка (работа выполняется в BridgeService) ----------

    // Текст (± фото) → вопрос сразу на устройство → ИИ → ответ на устройство
    private fun send() {
        val text = etInput.text.toString().trim()
        val photo = pendingPhoto
        if (text.isEmpty() && photo == null) return
        etInput.setText("")
        btnSend.isEnabled = false
        if (!BridgeService.submitQuestion(text, photo)) {
            log("! Мост ещё не запущен — попробуйте через секунду")
            btnSend.isEnabled = true
        }
    }

    private fun quickAsk() {
        btnQuick.isEnabled = false
        if (!BridgeService.photoAsk()) {
            log("! Мост ещё не запущен — попробуйте через секунду")
            btnQuick.isEnabled = BridgeBus.linked
        }
    }

    // ---------- Прикрепление фото ----------

    private fun attachMenu() {
        AlertDialog.Builder(this)
            .setTitle("Прикрепить фото")
            .setItems(arrayOf("Фото с устройства", "Фото из галереи")) { _, which ->
                if (which == 0) attachFromDevice() else pickFromGallery()
            }
            .setNegativeButton("Отмена", null)
            .show()
    }

    private fun attachFromDevice() {
        exec.execute {
            try {
                val (pcode, photo) = espRequest("/api/photo")
                if (pcode != 200 || photo.isEmpty())
                    throw IOException("нет фото на устройстве (HTTP $pcode)")
                pendingPhoto = photo
                log("📎 Фото с устройства прикреплено (${photo.size / 1024} КБ)")
                status("Фото прикреплено — введите вопрос")
            } catch (e: Exception) {
                status(e.message ?: "Ошибка")
            }
        }
    }

    private fun pickFromGallery() {
        val intent = Intent(Intent.ACTION_GET_CONTENT)
            .addCategory(Intent.CATEGORY_OPENABLE)
            .setType("image/*")
        startActivityForResult(intent, 100)
    }

    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        super.onActivityResult(requestCode, resultCode, data)
        if (requestCode != 100 || resultCode != RESULT_OK) return
        val uri = data?.data ?: return
        thread {
            try {
                val bytes = contentResolver.openInputStream(uri)?.use { it.readBytes() }
                    ?: throw IOException("не удалось прочитать фото")
                pendingPhoto = bytes
                log("📎 Фото из галереи прикреплено (${bytes.size / 1024} КБ)")
                status("Фото прикреплено — введите вопрос")
            } catch (e: Exception) {
                status(e.message ?: "Ошибка")
            }
        }.start()
    }

    // ---------- Настройки ----------

    private fun openSettings() {
        val layout = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(24), dp(8), dp(24), 0)
        }

        layout.addView(TextView(this).apply { text = "Провайдер ИИ" })
        val spinner = Spinner(this).apply {
            adapter = ArrayAdapter(context,
                android.R.layout.simple_spinner_dropdown_item,
                listOf("Google Gemini Flash (бесплатный)",
                       "OpenAI GPT-4o-mini",
                       "OpenRouter (бесплатные модели)"))
            setSelection(when (prefs.getString("provider", "gemini")) {
                "openai" -> 1
                "openrouter" -> 2
                else -> 0
            })
        }
        layout.addView(spinner)

        val keyEdit = EditText(this).apply {
            hint = "API-ключ"
            inputType = InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_VARIATION_PASSWORD
            setText(prefs.getString("key", ""))
        }
        layout.addView(keyEdit)

        layout.addView(TextView(this).apply {
            text = "Модель"; setPadding(0, dp(12), 0, 0)
        })
        val modelEdit = EditText(this).apply {
            hint = "пусто = по умолчанию (gemini-3.6-flash / " +
                   "gpt-4o-mini / openrouter/free)"
            setText(prefs.getString("model", ""))
        }
        layout.addView(modelEdit)

        val relaySwitch = Switch(this).apply {
            text = "Отправлять запросы через CamLink AI"
            setTextColor(CamTheme.text)
            isChecked = prefs.getBoolean("ai_relay", AiRelay.installed(this@MainActivity))
            setPadding(0, dp(12), 0, dp(8))
        }
        layout.addView(relaySwitch)
        layout.addView(TextView(this).apply {
            text = "В Amnezia: CamLink — в обход, CamLink AI — через VPN."
            setTextColor(CamTheme.muted)
        })
        layout.addView(TextView(this).apply {
            text = "Прокси для прямого режима"
            setPadding(0, dp(12), 0, 0)
        })
        val proxyEdit = EditText(this).apply {
            hint = "HTTP или SOCKS5, необязательно"
            setText(prefs.getString("ai_proxy", ""))
        }
        layout.addView(proxyEdit)
        proxyEdit.isEnabled = !relaySwitch.isChecked
        relaySwitch.setOnCheckedChangeListener { _, checked -> proxyEdit.isEnabled = !checked }

        layout.addView(TextView(this).apply {
            text = "Промпт (для фото)"
            setPadding(0, dp(12), 0, 0)
        })
        val promptEdit = EditText(this).apply {
            hint = "Что спрашивать у ИИ по фото"
            inputType = InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_FLAG_MULTI_LINE
            minLines = 3
            setText(prefs.getString("prompt", DEFAULT_PROMPT))
        }
        layout.addView(promptEdit)

        layout.addView(TextView(this).apply {
            text = "Сеть устройства (SSID / пароль)"; setPadding(0, dp(12), 0, 0)
        })
        val ssidEdit = EditText(this).apply {
            hint = "SSID"
            setText(prefs.getString("ssid", "CSCAM"))
        }
        layout.addView(ssidEdit)
        val passEdit = EditText(this).apply {
            hint = "Пароль"
            inputType = InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_VARIATION_PASSWORD
            setText(prefs.getString("pass", "cscam1234"))
        }
        layout.addView(passEdit)

        val bootSwitch = Switch(this).apply {
            text = "Запускать мост после перезагрузки телефона"
            isChecked = prefs.getBoolean("bridge_boot", true)
            setPadding(0, dp(12), 0, dp(8))
        }
        layout.addView(bootSwitch)
        layout.addView(action("Фоновая работа CamLink") { openBatteryAccess() })
        layout.addView(action("Уведомление моста") { openNotificationAccess() },
            LinearLayout.LayoutParams(-1, -2).apply { topMargin = dp(5) })

        val scroll = ScrollView(this).apply { addView(layout) }

        AlertDialog.Builder(this)
            .setTitle("Настройки CamLink")
            .setView(scroll)
            .setPositiveButton("Сохранить") { _, _ ->
                prefs.edit()
                    .putString("provider", when (spinner.selectedItemPosition) {
                        1 -> "openai"
                        2 -> "openrouter"
                        else -> "gemini"
                    })
                    .putString("key", keyEdit.text.toString().trim())
                    .putString("model", modelEdit.text.toString().trim())
                    .putString("ai_proxy", proxyEdit.text.toString().trim())
                    .putBoolean("ai_relay", relaySwitch.isChecked)
                    .putBoolean("bridge_boot", bootSwitch.isChecked)
                    .putString("prompt", promptEdit.text.toString().trim())
                    .putString("ssid", ssidEdit.text.toString().trim())
                    .putString("pass", passEdit.text.toString().trim())
                    .apply()
                updateRelayLabel()
                log("Настройки сохранены")
            }
            .setNegativeButton("Отмена", null)
            .show()
    }
}

// ---------- Файлы устройства (📁): флэш LittleFS и SD-карта ----------
// API: GET /api/fs — список, GET /api/file — скачать,
// POST /api/file — загрузить (потоково), DELETE — удалить.
// Виртуальные пути устройства: "/flash/..." → LittleFS, "/sd/..." → SD.
private data class FsEntry(val name: String, val dir: Boolean, val size: Long)

class FileActivity : Activity() {
    private lateinit var tvPath: TextView
    private lateinit var tvStatus: TextView
    private lateinit var list: ListView
    private val exec = Executors.newSingleThreadExecutor()
    private var cwd = "/"
    private var entries: List<FsEntry> = emptyList()
    private var selected = -1

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        buildUi()
        load()
    }

    override fun onDestroy() {
        exec.shutdownNow()
        super.onDestroy()
    }

    private fun buildUi() {
        val root = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setBackgroundColor(CamTheme.page)
            setPadding(dp(20), dp(14), dp(20), dp(12))
        }
        root.addView(TextView(this).apply {
            text = "Файлы ESP32"
            heading(27f)
            setPadding(0, 0, 0, dp(12))
        })

        val head = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL }
        tvPath = TextView(this).apply {
            heading(16f)
            gravity = android.view.Gravity.CENTER_VERTICAL
            setPadding(dp(12), 0, 0, 0)
        }
        head.addView(tvPath, LinearLayout.LayoutParams(0,
            LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
        head.background = surface(CamTheme.panel, 16, CamTheme.line)
        head.gravity = android.view.Gravity.CENTER_VERTICAL
        head.addView(action("↻") { load() }.apply { contentDescription = "Обновить файлы" },
            LinearLayout.LayoutParams(dp(48), -2).apply { setMargins(0, dp(4), dp(4), dp(4)) })
        root.addView(head, LinearLayout.LayoutParams(-1, -2))

        list = ListView(this).apply {
            choiceMode = ListView.CHOICE_MODE_SINGLE
            background = surface(CamTheme.panel, 18, CamTheme.line)
            setPadding(dp(6), dp(5), dp(6), dp(5))
            divider = android.graphics.drawable.ColorDrawable(CamTheme.line)
            dividerHeight = dp(1)
        }
        root.addView(list, LinearLayout.LayoutParams(-1, 0, 1f).apply {
            topMargin = dp(10)
            bottomMargin = dp(10)
        })

        fun row(left: Button, right: Button) = LinearLayout(this).apply {
            addView(left, LinearLayout.LayoutParams(0, -2, 1f).apply { marginEnd = dp(4) })
            addView(right, LinearLayout.LayoutParams(0, -2, 1f).apply { marginStart = dp(4) })
        }
        root.addView(row(action("Наверх") { goUp() }, action("Загрузить", primary = true) { pickUpload() }),
            LinearLayout.LayoutParams(-1, -2).apply { bottomMargin = dp(6) })
        root.addView(row(action("Скачать") { downloadSelected() }, action("Удалить") { deleteSelected() }))

        tvStatus = TextView(this).apply {
            textSize = 13f
            setTextColor(CamTheme.muted)
            setPadding(0, dp(8), 0, 0)
        }
        root.addView(tvStatus)

        // По нажатию: папка — войти, файл — выбрать/снять выбор
        list.setOnItemClickListener { _, _, pos, _ ->
            val e = entries.getOrNull(pos) ?: return@setOnItemClickListener
            if (e.dir) {
                cwd = (if (cwd.endsWith("/")) cwd else "$cwd/") + e.name
                selected = -1
                load()
            } else {
                selected = if (selected == pos) -1 else pos
                render()
            }
        }

        setContentView(root)
    }

    private fun status(msg: String) = runOnUiThread { tvStatus.text = msg }

    private fun full(name: String) =
        if (cwd.endsWith("/")) cwd + name else "$cwd/$name"

    private fun humanSize(n: Long): String = when {
        n >= 1_048_576L -> "%.1f МБ".format(n / 1_048_576.0)
        n >= 1024L      -> "%d КБ".format(n / 1024)
        else            -> "$n Б"
    }

    private fun render() {
        runOnUiThread {
            val rows = entries.mapIndexed { i, e ->
                val icon = if (e.dir) "📁" else "📄"
                val size = if (e.dir) "" else "   ${humanSize(e.size)}"
                (if (i == selected) "✔ " else " ") + "$icon ${e.name}$size"
            }
            list.adapter = ArrayAdapter(this,
                android.R.layout.simple_list_item_1, rows)
            tvPath.text = cwd
        }
    }

    private fun load() {
        val path = cwd
        status("Читаю $path…")
        exec.execute {
            try {
                val (code, data) = espRequest("/api/fs?path=" +
                    URLEncoder.encode(path, "UTF-8"))
                if (code != 200) throw fileError(code, data)
                val arr = JSONArray(String(data, Charsets.UTF_8))
                val items = ArrayList<FsEntry>(arr.length())
                for (i in 0 until arr.length()) {
                    val o = arr.getJSONObject(i)
                    items.add(FsEntry(o.getString("n"),
                        o.optInt("d") == 1, o.optLong("s")))
                }
                val sorted = items.sortedWith(compareBy({ !it.dir }, { it.name.lowercase() }))
                runOnUiThread {
                    if (cwd != path) return@runOnUiThread
                    entries = sorted
                    selected = -1
                    render()
                    tvStatus.text = if (sorted.isEmpty()) "Папка пуста" else "Элементов: ${sorted.size}"
                }
            } catch (e: Exception) {
                runOnUiThread {
                    if (cwd != path) return@runOnUiThread
                    tvStatus.text = e.message ?: "Не удалось открыть папку"
                    entries = emptyList()
                    selected = -1
                    render()
                }
            }
        }
    }

    private fun fileError(code: Int, data: ByteArray): IOException {
        val body = String(data, Charsets.UTF_8).take(200)
        val detail = runCatching { org.json.JSONObject(body).optString("err") }.getOrDefault(body)
        val message = when {
            code == 404 -> "Файл или папка не найдены. Обновите список."
            detail == "write failed" -> "ESP32 не смогла записать файл"
            detail.isNotBlank() -> "$detail (HTTP $code)"
            else -> "HTTP $code"
        }
        return IOException(message)
    }

    private fun goUp() {
        if (cwd == "/") return
        cwd = if (cwd == "/flash" || cwd == "/sd") "/"
              else cwd.substringBeforeLast('/', "/")
        selected = -1
        load()
    }

    // ---- загрузка файла с телефона на устройство ----

    private fun pickUpload() {
        if (cwd == "/") { status("Войдите в папку: flash или sd"); return }
        val intent = Intent(Intent.ACTION_OPEN_DOCUMENT)
            .addCategory(Intent.CATEGORY_OPENABLE)
            .setType("*/*")
        startActivityForResult(intent, 200)
    }

    private fun displayName(uri: Uri): String {
        contentResolver.query(uri, arrayOf(OpenableColumns.DISPLAY_NAME),
            null, null, null)?.use { c ->
            if (c.moveToFirst()) {
                val i = c.getColumnIndex(OpenableColumns.DISPLAY_NAME)
                if (i >= 0) return c.getString(i) ?: "file"
            }
        }
        return uri.lastPathSegment ?: "file"
    }

    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        super.onActivityResult(requestCode, resultCode, data)
        if (requestCode != 200 || resultCode != RESULT_OK) return
        val uri = data?.data ?: return
        val name = displayName(uri)
        val target = full(name)
        exec.execute {
            try {
                val bytes = contentResolver.openInputStream(uri)?.use { it.readBytes() }
                    ?: throw IOException("Не удалось прочитать файл")
                val boundary = "camlink-${UUID.randomUUID()}"
                val start = ("--$boundary\r\n" +
                    "Content-Disposition: form-data; name=\"file\"; filename=\"upload\"\r\n" +
                    "Content-Type: application/octet-stream\r\n\r\n").toByteArray()
                val end = "\r\n--$boundary--\r\n".toByteArray()
                status("Загрузка $name (${bytes.size / 1024} КБ)…")
                val (code, response) = espRequest("/api/file?path=" +
                    URLEncoder.encode(target, "UTF-8"), "POST",
                    mapOf("Content-Type" to "multipart/form-data; boundary=$boundary"),
                    start + bytes + end)
                if (code != 200) throw fileError(code, response)
                status("Загружено: $name")
                runOnUiThread { load() }
            } catch (e: Exception) {
                status("Ошибка: ${e.message}")
            }
        }
    }

    // ---- скачивание файла с устройства в «Загрузки» телефона ----

    private fun downloadSelected() {
        val e = entries.getOrNull(selected)
        if (e == null) { status("Выберите файл (нажмите на строку)"); return }
        if (e.dir) { status("Это папка — войдите в неё"); return }
        val target = full(e.name)
        exec.execute {
            try {
                status("Скачиваю ${e.name}…")
                val (code, data) = espRequest("/api/file?path=" +
                    URLEncoder.encode(target, "UTF-8"))
                if (code != 200) throw fileError(code, data)
                val values = ContentValues().apply {
                    put(MediaStore.MediaColumns.DISPLAY_NAME, e.name)
                    put(MediaStore.MediaColumns.MIME_TYPE, "application/octet-stream")
                    put(MediaStore.MediaColumns.RELATIVE_PATH,
                        Environment.DIRECTORY_DOWNLOADS)
                }
                val uri = contentResolver.insert(
                    MediaStore.Downloads.EXTERNAL_CONTENT_URI, values)
                    ?: throw IOException("MediaStore недоступен")
                contentResolver.openOutputStream(uri)?.use { it.write(data) }
                    ?: throw IOException("нет потока записи")
                status("Сохранено в Загрузки: ${e.name}")
            } catch (ex: Exception) {
                status("Ошибка: ${ex.message}")
            }
        }
    }

    // ---- удаление ----

    private fun deleteSelected() {
        val e = entries.getOrNull(selected)
        if (e == null) { status("Выберите элемент"); return }
        val target = full(e.name)
        AlertDialog.Builder(this)
            .setTitle("Удалить?")
            .setMessage(target + if (e.dir) "\n(папка должна быть пустой)" else "")
            .setPositiveButton("Удалить") { _, _ ->
                exec.execute {
                    try {
                        status("Удаляю ${e.name}…")
                        val (code, data) = espRequest("/api/file?path=" +
                            URLEncoder.encode(target, "UTF-8"), "DELETE")
                        if (code != 200) throw fileError(code, data)
                        status("Удалено: ${e.name}")
                        runOnUiThread { load() }
                    } catch (ex: Exception) {
                        status("Ошибка: ${ex.message}")
                    }
                }
            }
            .setNegativeButton("Отмена", null)
            .show()
    }
}
