package com.csheets.camlink

import org.json.JSONArray
import org.json.JSONObject
import java.io.IOException

internal enum class ReplyFailure { EMPTY, TOKEN_LIMIT, REJECTED, UPSTREAM }

internal class AiReplyException(val reason: ReplyFailure, message: String) : IOException(message)

private fun visibleText(value: Any?): String =
    (value as? String)?.trim()?.takeUnless { it.equals("null", ignoreCase = true) }.orEmpty()

private fun textParts(parts: JSONArray?, pick: (JSONObject) -> String): String {
    if (parts == null) return ""
    return (0 until parts.length()).mapNotNull { i ->
        parts.optJSONObject(i)?.let(pick)?.takeIf { it.isNotBlank() }
    }.joinToString("\n")
}

private fun failFromApi(error: JSONObject?) {
    if (error == null) return
    val code = error.optInt("code", 0)
    val reason = if (code == 0 || code == 408 || code == 429 || code >= 500)
        ReplyFailure.UPSTREAM else ReplyFailure.REJECTED
    throw AiReplyException(reason, visibleText(error.opt("message")).take(300)
        .ifEmpty { "Провайдер вернул ошибку (код $code)" })
}

internal fun openAiReply(response: JSONObject, log: (String) -> Unit): String {
    failFromApi(response.optJSONObject("error"))
    val choice = response.optJSONArray("choices")?.optJSONObject(0)
    failFromApi(choice?.optJSONObject("error"))
    val message = choice?.optJSONObject("message")
    val content = message?.opt("content")
    val answer = if (content is JSONArray) {
        textParts(content) {
            val type = it.optString("type")
            if (type == "text" || type == "output_text") visibleText(it.opt("text")) else ""
        }
    } else visibleText(content)

    val finish = choice?.optString("finish_reason").orEmpty().ifBlank { "unknown" }
    val usage = response.optJSONObject("usage")
    val used = usage?.optInt("completion_tokens", -1) ?: -1
    val thinking = usage?.optJSONObject("completion_tokens_details")?.optInt("reasoning_tokens", -1) ?: -1
    val model = visibleText(response.opt("model")).take(100)
    log("ИИ: ${model.ifEmpty { "модель не указана" }}, finish=$finish" +
        if (used >= 0 && thinking >= 0) ", токенов $used, на рассуждение $thinking" else "")

    val refusal = visibleText(message?.opt("refusal"))
    if (finish == "content_filter" || refusal.isNotEmpty()) {
        throw AiReplyException(ReplyFailure.REJECTED, refusal.take(300).ifEmpty { "Модель заблокировала ответ" })
    }
    if (finish == "error") throw AiReplyException(ReplyFailure.UPSTREAM, "Провайдер прервал генерацию")
    if (answer.isNotEmpty()) return answer
    if (finish == "length") {
        throw AiReplyException(ReplyFailure.TOKEN_LIMIT, "Модель исчерпала лимит токенов до ответа")
    }
    if (finish == "tool_calls") {
        throw AiReplyException(ReplyFailure.REJECTED, "Модель вызвала инструмент вместо текстового ответа")
    }
    throw AiReplyException(ReplyFailure.EMPTY, "Модель не вернула текст (finish=$finish)")
}

internal fun geminiReply(response: JSONObject, log: (String) -> Unit): String {
    failFromApi(response.optJSONObject("error"))
    val block = visibleText(response.optJSONObject("promptFeedback")?.opt("blockReason"))
    if (block.isNotEmpty() && block != "BLOCK_REASON_UNSPECIFIED") {
        throw AiReplyException(ReplyFailure.REJECTED, "Gemini отклонил запрос ($block)")
    }
    val candidate = response.optJSONArray("candidates")?.optJSONObject(0)
    val finish = candidate?.optString("finishReason").orEmpty().ifBlank { "unknown" }
    log("ИИ: Gemini, finish=$finish")
    val answer = textParts(candidate?.optJSONObject("content")?.optJSONArray("parts")) {
        if (it.optBoolean("thought")) "" else visibleText(it.opt("text"))
    }
    if (answer.isNotEmpty()) return answer
    when (finish) {
        "MAX_TOKENS" -> throw AiReplyException(ReplyFailure.TOKEN_LIMIT, "Gemini исчерпал лимит токенов до ответа")
        "STOP", "unknown", "FINISH_REASON_UNSPECIFIED" ->
            throw AiReplyException(ReplyFailure.EMPTY, "Gemini не вернул текст (finish=$finish)")
        else -> throw AiReplyException(ReplyFailure.REJECTED, "Gemini остановил ответ ($finish)")
    }
}

internal fun isFinalAiFailure(error: IOException): Boolean {
    if (error is AiReplyException) return error.reason != ReplyFailure.UPSTREAM
    // CamLink AI relays HTTP errors as an IOException with the status in the message.
    val code = Regex("^API HTTP (\\d{3}):").find(error.message.orEmpty())
        ?.groupValues?.get(1)?.toIntOrNull()
    return code != null && code in 400..499 && code != 408 && code != 429
}
