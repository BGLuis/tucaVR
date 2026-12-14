package com.tucavr.browser.engine

import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.net.Uri
import android.os.Build
import com.tucavr.debug.VRLog

/**
 * Issue #114: Launches the current browser URL in Meta Quest Browser (`com.oculus.browser`),
 * enabling full immersive WebXR and Widevine L1 outside tucaVR's OpenXR session.
 */
object MetaBrowserLauncher {
    const val META_BROWSER_PACKAGE = "com.oculus.browser"
    const val VRSHELL_PACKAGE = "com.oculus.vrshell"
    const val VRSHELL_BROWSER_URI = "systemux://browser"

    fun isLaunchableUrl(url: String?): Boolean {
        val trimmed = url?.trim() ?: return false
        return trimmed.startsWith("http://", ignoreCase = true) ||
            trimmed.startsWith("https://", ignoreCase = true)
    }

    fun isMetaBrowserInstalled(context: Context): Boolean =
        try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
                context.packageManager.getPackageInfo(
                    META_BROWSER_PACKAGE,
                    PackageManager.PackageInfoFlags.of(0),
                )
            } else {
                @Suppress("DEPRECATION")
                context.packageManager.getPackageInfo(META_BROWSER_PACKAGE, 0)
            }
            true
        } catch (_: PackageManager.NameNotFoundException) {
            false
        }

    fun openInMetaBrowser(
        context: Context,
        url: String,
    ): Boolean {
        if (!isLaunchableUrl(url)) return false

        // Horizon OS preferred deep-link via vrshell opens the full Meta Quest Browser window.
        val vrshellIntent =
            context.packageManager.getLaunchIntentForPackage(VRSHELL_PACKAGE)?.apply {
                putExtra("intent_data", VRSHELL_BROWSER_URI)
                putExtra("uri", url.trim())
                addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
            }
        if (vrshellIntent != null) {
            try {
                context.startActivity(vrshellIntent)
                VRLog.i("[WEB-Browser] Opened URL in Meta Browser via vrshell")
                return true
            } catch (e: Exception) {
                VRLog.w("[WEB-Browser] vrshell browser launch failed, trying direct intent: ${e.message}")
            }
        }

        val directIntent =
            Intent(Intent.ACTION_VIEW, Uri.parse(url.trim())).apply {
                setPackage(META_BROWSER_PACKAGE)
                addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
            }
        return try {
            context.startActivity(directIntent)
            VRLog.i("[WEB-Browser] Opened URL in Meta Browser via ACTION_VIEW")
            true
        } catch (e: Exception) {
            VRLog.e("[WEB-Browser] Failed to open Meta Browser: ${e.message}")
            false
        }
    }
}
