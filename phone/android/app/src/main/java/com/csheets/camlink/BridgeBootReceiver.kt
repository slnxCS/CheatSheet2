package com.csheets.camlink

import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.util.Log

class BridgeBootReceiver : BroadcastReceiver() {
    override fun onReceive(context: Context, intent: Intent) {
        if (intent.action != Intent.ACTION_BOOT_COMPLETED) return
        val prefs = context.getSharedPreferences("camlink", Context.MODE_PRIVATE)
        // Only resume a bridge the user has already started at least once.
        if (!prefs.getBoolean("bridge_active", false) || !prefs.getBoolean("bridge_boot", true)) return
        try {
            context.startForegroundService(Intent(context, BridgeService::class.java))
        } catch (e: IllegalStateException) {
            Log.w("CamLink", "Android deferred the bridge at boot", e)
        } catch (e: SecurityException) {
            Log.w("CamLink", "Cannot start the bridge at boot", e)
        }
    }
}
