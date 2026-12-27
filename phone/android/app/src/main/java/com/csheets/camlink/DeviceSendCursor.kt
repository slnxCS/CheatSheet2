package com.csheets.camlink

internal data class DeviceSendCursor(
    val epoch: Long,
    val send: Long,
    val photo: Long,
    val filename: String
) {
    fun observe(send: Long, photo: Long, filename: String): DeviceSendCursor {
        // The legacy ESP protocol resets both counters at boot. If both counters
        // happen to match the previous session, an identical ID with another
        // filename also signals that it is a different device session.
        val reset = send < this.send || photo < this.photo ||
            (photo > 0 && photo == this.photo && this.filename.isNotEmpty() &&
             filename.isNotEmpty() && filename != this.filename)
        return DeviceSendCursor(if (reset) epoch + 1 else epoch, send, photo, filename)
    }

    val key: String get() = "$epoch:$send"
}
