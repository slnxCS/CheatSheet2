package com.csheets.camlink.relay

import android.app.Service
import android.content.Context
import android.content.Intent
import android.net.ConnectivityManager
import android.net.Network
import android.net.NetworkCapabilities
import android.os.Bundle
import android.os.Handler
import android.os.HandlerThread
import android.os.IBinder
import android.os.Message
import android.os.Messenger
import android.os.ParcelFileDescriptor
import android.os.RemoteException
import com.csheets.camlink.transport.RelayProtocol
import com.csheets.camlink.transport.isAiEndpoint
import com.csheets.camlink.transport.postAi
import com.csheets.camlink.transport.readLimited
import java.io.IOException
import java.net.HttpURLConnection
import java.net.Proxy
import java.net.URL

internal fun Context.vpnNetwork(): Network? {
    val cm = getSystemService(ConnectivityManager::class.java)
    val network = cm.activeNetwork ?: return null
    return network.takeIf {
        cm.getNetworkCapabilities(it)?.hasTransport(NetworkCapabilities.TRANSPORT_VPN) == true
    }
}

class RelayService : Service() {
    private lateinit var worker: HandlerThread
    private lateinit var messenger: Messenger

    override fun onCreate() {
        super.onCreate()
        worker = HandlerThread("CamLinkAI").apply { start() }
        messenger = Messenger(Handler(worker.looper, ::handleRequest))
    }

    override fun onBind(intent: Intent?): IBinder = messenger.binder

    override fun onDestroy() {
        worker.quitSafely()
        super.onDestroy()
    }

    private fun handleRequest(request: Message): Boolean {
        if (request.what != RelayProtocol.POST) return false
        val reply = request.replyTo ?: return true
        val response = Message.obtain()
        try {
            @Suppress("DEPRECATION")
            val body = request.data.getParcelable<ParcelFileDescriptor>("body")
                ?: throw IOException("Нет данных запроса")
            val result = ParcelFileDescriptor.AutoCloseInputStream(body).use { input ->
                val url = URL(request.data.getString("url") ?: throw IOException("Нет адреса API"))
                if (!isAiEndpoint(url)) throw IOException("Этот адрес ИИ не поддерживается")
                val network = vpnNetwork()
                    ?: throw IOException("CamLink AI не видит VPN. Включите Amnezia и оставьте CamLink AI в туннеле.")
                val payload = input.readLimited(RelayProtocol.REQUEST_LIMIT)
                val connection = network.openConnection(url, Proxy.NO_PROXY) as HttpURLConnection
                postAi(connection, payload, request.data.getString("auth"))
            }
            response.what = RelayProtocol.RESULT
            response.data = Bundle().apply { putString("text", result) }
        } catch (e: Exception) {
            response.what = RelayProtocol.ERROR
            response.data = Bundle().apply {
                putString("text", e.message?.take(500) ?: "Ошибка запроса ИИ")
            }
        }
        try {
            reply.send(response)
        } catch (_: RemoteException) {
            // CamLink мог закрыться во время запроса.
        }
        return true
    }
}
