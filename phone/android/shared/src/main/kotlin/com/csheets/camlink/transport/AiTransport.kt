package com.csheets.camlink.transport

import org.json.JSONObject
import java.io.IOException
import java.io.InputStream
import java.io.ByteArrayOutputStream
import java.net.HttpURLConnection
import java.net.URL

object RelayProtocol {
    const val PACKAGE = "com.csheets.camlink.relay"
    const val SERVICE = "$PACKAGE.RelayService"
    const val POST = 1
    const val RESULT = 2
    const val ERROR = 3
    const val REQUEST_LIMIT = 12 * 1024 * 1024
    const val RESPONSE_LIMIT = 196 * 1024
}

fun isAiEndpoint(url: URL): Boolean {
    if (url.protocol != "https" || url.port !in listOf(-1, 443) ||
        url.userInfo != null || url.ref != null) return false
    return when (url.host) {
        "openrouter.ai" -> url.path == "/api/v1/chat/completions"
        "api.openai.com" -> url.path == "/v1/chat/completions"
        "generativelanguage.googleapis.com" ->
            url.path.startsWith("/v1beta/models/") && url.path.endsWith(":generateContent")
        else -> false
    }
}

fun InputStream.readLimited(limit: Int): ByteArray {
    val bytes = ByteArrayOutputStream()
    val buffer = ByteArray(16 * 1024)
    while (true) {
        val count = read(buffer)
        if (count < 0) return bytes.toByteArray()
        if (count > limit - bytes.size()) throw IOException("Превышен допустимый размер данных")
        bytes.write(buffer, 0, count)
    }
}

fun postAi(
    connection: HttpURLConnection,
    body: ByteArray,
    auth: String?
): String {
    try {
        connection.requestMethod = "POST"
        connection.connectTimeout = 10_000
        connection.readTimeout = 60_000
        connection.instanceFollowRedirects = false
        connection.setRequestProperty("Content-Type", "application/json; charset=utf-8")
        if (auth != null) connection.setRequestProperty("Authorization", auth)
        connection.doOutput = true
        connection.setFixedLengthStreamingMode(body.size)
        connection.outputStream.use { it.write(body) }
        val status = connection.responseCode
        val stream = if (status in 200..299) connection.inputStream else connection.errorStream
        val response = stream?.use { String(it.readLimited(RelayProtocol.RESPONSE_LIMIT), Charsets.UTF_8) }.orEmpty()
        if (status !in 200..299) {
            val detail = runCatching { JSONObject(response).optJSONObject("error")?.optString("message") }
                .getOrNull()?.takeIf { it.isNotBlank() } ?: response.take(200)
            throw IOException("API HTTP $status: $detail")
        }
        return response
    } finally {
        connection.disconnect()
    }
}
