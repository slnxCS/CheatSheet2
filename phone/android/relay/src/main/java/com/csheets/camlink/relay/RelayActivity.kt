package com.csheets.camlink.relay

import android.app.Activity
import android.content.Intent
import android.graphics.Color
import android.graphics.Typeface
import android.net.Uri
import android.os.Bundle
import android.os.PowerManager
import android.provider.Settings
import android.widget.Button
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView

class RelayActivity : Activity() {
    private lateinit var status: TextView
    private lateinit var batteryButton: Button
    private val backgroundColor = Color.rgb(16, 21, 25)
    private val primary = Color.rgb(236, 245, 241)
    private val secondary = Color.rgb(178, 196, 191)
    private val accent = Color.rgb(168, 243, 210)

    private fun dp(value: Int) = (value * resources.displayMetrics.density + .5f).toInt()

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        window.statusBarColor = backgroundColor
        window.navigationBarColor = backgroundColor
        val content = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(24), dp(28), dp(24), dp(24))
        }
        content.addView(TextView(this).apply {
            text = "CamLink AI"
            setTextColor(primary)
            textSize = 32f
            typeface = Typeface.create("sans-serif-medium", Typeface.NORMAL)
        })
        status = TextView(this).apply {
            textSize = 17f
            setPadding(0, dp(18), 0, dp(16))
        }
        content.addView(status)
        content.addView(TextView(this).apply {
            text = "В Amnezia оставьте CamLink AI в VPN, а CamLink добавьте в список приложений в обход VPN."
            setTextColor(secondary)
            textSize = 16f
            setLineSpacing(dp(4).toFloat(), 1f)
        })
        content.addView(TextView(this).apply {
            text = "Вопросы, фото и настройки API остаются в интерфейсе CamLink."
            setTextColor(secondary)
            textSize = 15f
            setPadding(0, dp(16), 0, 0)
        })
        batteryButton = Button(this).apply {
            isAllCaps = false
            setOnClickListener {
                val power = getSystemService(PowerManager::class.java)
                val action = if (power.isIgnoringBatteryOptimizations(packageName)) {
                    Settings.ACTION_APPLICATION_DETAILS_SETTINGS
                } else {
                    Settings.ACTION_REQUEST_IGNORE_BATTERY_OPTIMIZATIONS
                }
                try {
                    startActivity(Intent(action, Uri.parse("package:$packageName")))
                } catch (_: android.content.ActivityNotFoundException) {
                    status.text = "Разрешите фоновую работу CamLink AI в настройках батареи Android"
                }
            }
        }
        content.addView(batteryButton, LinearLayout.LayoutParams(-1, -2).apply { topMargin = dp(18) })
        setContentView(ScrollView(this).apply {
            setBackgroundColor(backgroundColor)
            addView(content)
        })
    }

    override fun onResume() {
        super.onResume()
        val ready = vpnNetwork() != null
        status.text = if (ready) "VPN подключён" else "CamLink AI не видит VPN"
        status.setTextColor(if (ready) accent else Color.rgb(247, 205, 151))
        val unrestricted = getSystemService(PowerManager::class.java).isIgnoringBatteryOptimizations(packageName)
        batteryButton.text = if (unrestricted) "Фоновая работа разрешена" else "Разрешить фоновую работу"
    }
}
