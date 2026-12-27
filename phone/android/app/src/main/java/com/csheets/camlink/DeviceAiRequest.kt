package com.csheets.camlink

import org.json.JSONObject

internal enum class DeviceReplyLength(val instruction: String, val utf8Limit: Int) {
    SHORT("Ответь коротко: 1–2 предложения, сразу по сути.", 340),
    MEDIUM("Дай ответ и краткое объяснение в 3–5 предложениях.", 960),
    LONG("Дай развёрнутый ответ, до 8–10 предложений. Раздели пояснение на короткие абзацы.", 1980);

    fun prompt(text: String): String =
        "$text\n\nДлина ответа: $instruction Используй обычный текст без Markdown и эмодзи."

    fun fit(text: String): String {
        val bytes = text.toByteArray(Charsets.UTF_8)
        if (bytes.size <= utf8Limit) return text
        var end = utf8Limit
        while (end > 0 && (bytes[end].toInt() and 0xc0) == 0x80) end--
        return String(bytes, 0, end, Charsets.UTF_8).trimEnd() + "…"
    }
}

internal data class DeviceAiRequest(
    val token: String,
    val photo: Boolean,
    val text: String,
    val length: DeviceReplyLength
) {
    val key: String get() = "esp:$token"

    companion object {
        fun pending(state: JSONObject): DeviceAiRequest? {
            val request = state.optJSONObject("request") ?: return null
            val boot = state.optLong("boot", 0)
            val send = request.optLong("seq", 0)
            if (!request.optBoolean("pending") || boot <= 0 || send <= 0) return null
            return DeviceAiRequest(
                "$boot:$send",
                request.optBoolean("photo"),
                request.optString("text").takeUnless { request.isNull("text") }.orEmpty(),
                DeviceReplyLength.entries.getOrNull(request.optInt("length", 1)) ?: DeviceReplyLength.MEDIUM
            )
        }
    }
}
