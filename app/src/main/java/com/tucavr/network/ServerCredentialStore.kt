package com.tucavr.network

import android.content.Context
import android.content.SharedPreferences
import androidx.security.crypto.EncryptedSharedPreferences
import androidx.security.crypto.MasterKey
import org.json.JSONObject
import java.util.concurrent.ConcurrentHashMap

/**
 * T11.1 / T6.4: Encrypted storage for server passwords and private keys indexed by `serverId`
 * using AES256-GCM via Android Keystore (Jetpack Security).
 *
 * Uses a shared singleton instance and an in-memory decrypted cache invalidated on save/delete
 * so repeated lookups never re-initialize Tink or hit Android Keystore IPC on every row.
 */
class ServerCredentialStore internal constructor(
    private val prefs: SharedPreferences,
) {
    constructor(context: Context) : this(getOrCreatePrefs(context))

    private data class DecryptedCredentials(
        val password: String = "",
        val privateKey: String? = null,
        val hostKeyFingerprint: String? = null,
    )

    private val cacheLock = Any()
    private val decryptedCache = ConcurrentHashMap<String, DecryptedCredentials>()

    /**
     * Saves the password, PEM private key, and/or SFTP host key fingerprint for [serverId].
     */
    fun saveCredentials(
        serverId: String,
        password: String = "",
        privateKey: String? = null,
        hostKeyFingerprint: String? = null,
    ) {
        val json =
            JSONObject().apply {
                put("password", password)
                if (!privateKey.isNullOrEmpty()) {
                    put("privateKey", privateKey)
                }
                if (!hostKeyFingerprint.isNullOrEmpty()) {
                    put("hostKeyFingerprint", hostKeyFingerprint)
                }
            }
        synchronized(cacheLock) {
            prefs.edit().putString(serverId, json.toString()).apply()
            decryptedCache.remove(serverId)
        }
    }

    fun getPassword(serverId: String): String = readCached(serverId).password

    fun getPrivateKey(serverId: String): String? = readCached(serverId).privateKey

    fun getHostKeyFingerprint(serverId: String): String? = readCached(serverId).hostKeyFingerprint

    fun removeCredentials(serverId: String) {
        synchronized(cacheLock) {
            prefs.edit().remove(serverId).apply()
            decryptedCache.remove(serverId)
        }
    }

    private fun readCached(serverId: String): DecryptedCredentials {
        decryptedCache[serverId]?.let { return it }
        synchronized(cacheLock) {
            decryptedCache[serverId]?.let { return it }
            val raw = prefs.getString(serverId, null)
            val parsed =
                if (raw == null) {
                    EMPTY_CREDENTIALS
                } else {
                    try {
                        val json = JSONObject(raw)
                        DecryptedCredentials(
                            password = json.optString("password", ""),
                            privateKey = json.optString("privateKey", "").ifEmpty { null },
                            hostKeyFingerprint = json.optString("hostKeyFingerprint", "").ifEmpty { null },
                        )
                    } catch (_: Exception) {
                        EMPTY_CREDENTIALS
                    }
                }
            decryptedCache[serverId] = parsed
            return parsed
        }
    }

    companion object {
        private const val PREFS_FILE_NAME = "server_credentials_encrypted"
        private val EMPTY_CREDENTIALS = DecryptedCredentials()

        @Volatile
        private var sharedPrefs: SharedPreferences? = null

        @Volatile
        private var instance: ServerCredentialStore? = null

        internal var prefsFactory: (Context) -> SharedPreferences = ::createEncryptedPrefs

        fun getInstance(context: Context): ServerCredentialStore {
            instance?.let { return it }
            val appContext = context.applicationContext ?: context
            return synchronized(this) {
                instance ?: ServerCredentialStore(getOrCreatePrefs(appContext)).also {
                    instance = it
                }
            }
        }

        internal fun resetForTesting() {
            synchronized(this) {
                instance = null
                sharedPrefs = null
                prefsFactory = ::createEncryptedPrefs
            }
        }

        private fun getOrCreatePrefs(context: Context): SharedPreferences {
            sharedPrefs?.let { return it }
            val appContext = context.applicationContext ?: context
            return synchronized(this) {
                sharedPrefs ?: prefsFactory(appContext).also { sharedPrefs = it }
            }
        }

        private fun createEncryptedPrefs(context: Context): SharedPreferences {
            val masterKey =
                MasterKey.Builder(context)
                    .setKeyScheme(MasterKey.KeyScheme.AES256_GCM)
                    .build()
            return EncryptedSharedPreferences.create(
                context,
                PREFS_FILE_NAME,
                masterKey,
                EncryptedSharedPreferences.PrefKeyEncryptionScheme.AES256_SIV,
                EncryptedSharedPreferences.PrefValueEncryptionScheme.AES256_GCM,
            )
        }
    }
}
