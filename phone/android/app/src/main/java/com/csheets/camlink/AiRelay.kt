package com.csheets.camlink

import android.content.ComponentName
import android.content.Context
import android.content.Intent
import android.content.ServiceConnection
import android.os.Bundle
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.os.Message
import android.os.Messenger
import android.os.ParcelFileDescriptor
import com.csheets.camlink.transport.RelayProtocol
import java.io.File
import java.io.IOException
import java.util.concurrent.CompletableFuture
import java.util.concurrent.ExecutionException
import java.util.concurrent.TimeUnit
import java.util.concurrent.TimeoutException

internal object AiRelay {
    private val component = ComponentName(RelayProtocol.PACKAGE, RelayProtocol.SERVICE)

    fun installed(context: Context): Boolean {
        @Suppress("DEPRECATION")
        return context.packageManager.resolveService(Intent().setComponent(component), 0) != null
    }

    fun post(context: Context, url: String, body: ByteArray, auth: String?): String {
        if (body.size > RelayProtocol.REQUEST_LIMIT) throw IOException("Фото слишком большое для запроса")
        val binder = CompletableFuture<IBinder>()
        val result = CompletableFuture<String>()
        val connection = object : ServiceConnection {
            override fun onServiceConnected(name: ComponentName, service: IBinder) {
                binder.complete(service)
            }

            override fun onServiceDisconnected(name: ComponentName) = disconnected()
            override fun onBindingDied(name: ComponentName) = disconnected()
            override fun onNullBinding(name: ComponentName) = disconnected()

            private fun disconnected() {
                val failure = IOException("Связь с CamLink AI прервалась")
                binder.completeExceptionally(failure)
                result.completeExceptionally(failure)
            }
        }
        val replies = Messenger(Handler(Looper.getMainLooper()) { reply ->
            val text = reply.data.getString("text").orEmpty()
            when (reply.what) {
                RelayProtocol.RESULT -> result.complete(text)
                RelayProtocol.ERROR -> result.completeExceptionally(IOException(text))
                else -> return@Handler false
            }
            true
        })

        val bound = try {
            context.bindService(Intent().setComponent(component), connection, Context.BIND_AUTO_CREATE)
        } catch (e: SecurityException) {
            throw IOException("Установите CamLink AI из той же сборки, что и CamLink", e)
        }
        if (!bound) throw IOException("Установите второй APK CamLink AI")
        try {
            val relay = Messenger(binder.get(8, TimeUnit.SECONDS))
            val file = File.createTempFile("ai-request-", ".json", context.cacheDir)
            try {
                file.writeBytes(body)
                ParcelFileDescriptor.open(file, ParcelFileDescriptor.MODE_READ_ONLY).use { fd ->
                    relay.send(Message.obtain(null, RelayProtocol.POST).apply {
                        replyTo = replies
                        data = Bundle().apply {
                            putString("url", url)
                            putString("auth", auth)
                            putParcelable("body", fd)
                        }
                    })
                }
            } finally {
                file.delete()
            }
            return result.get(80, TimeUnit.SECONDS)
        } catch (e: ExecutionException) {
            throw IOException(e.cause?.message ?: "Ошибка CamLink AI", e.cause)
        } catch (e: TimeoutException) {
            throw IOException("CamLink AI не ответил вовремя", e)
        } finally {
            context.unbindService(connection)
        }
    }
}
