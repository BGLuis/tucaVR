package com.tucavr.network

import android.content.Context
import com.tucavr.history.AppDatabase
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.runBlocking
import java.util.UUID

/**
 * Um servidor FTP salvo (T6.4/T6.1) — mesmo desenho de [SmbServer], sem os
 * campos que so fazem sentido pra SMB (`share`/`domain`).
 */
data class FtpServer(
    val id: String,
    val name: String,
    val host: String,
    val port: Int,
    /** Vazio = login anonimo (T6.1). */
    val username: String,
    val password: String,
) {
    val isAnonymous: Boolean get() = username.isEmpty()

    override fun toString(): String {
        val passRedacted = if (password.isEmpty()) "" else "[REDACTED]"
        return "FtpServer(id=$id, name=$name, host=$host, port=$port, username=$username, password=$passRedacted)"
    }
}

/**
 * T11.1 / T6.4: Adaptador de persistencia FTP respaldado pelo Room (`saved_servers`)
 * e [ServerCredentialStore] (AES256-GCM via Android Keystore).
 */
class FtpCredentialStore(
    private val dao: SavedServerDao,
    private val credentials: ServerCredentialStore,
) {
    constructor(context: Context) : this(
        daoFactory(context.applicationContext ?: context),
        ServerCredentialStore.getInstance(context),
    )

    companion object {
        @Volatile
        private var instance: FtpCredentialStore? = null

        internal var daoFactory: (Context) -> SavedServerDao = { ctx ->
            AppDatabase.getInstance(ctx).savedServerDao()
        }

        fun getInstance(context: Context): FtpCredentialStore {
            instance?.let { return it }
            val appContext = context.applicationContext ?: context
            return synchronized(this) {
                instance ?: FtpCredentialStore(appContext).also { instance = it }
            }
        }

        internal fun resetForTesting() {
            synchronized(this) {
                instance = null
                daoFactory = { ctx -> AppDatabase.getInstance(ctx).savedServerDao() }
            }
        }
    }

    fun list(): List<FtpServer> =
        runBlocking(Dispatchers.IO) {
            try {
                dao.getByProtocol(ServerProtocol.FTP).map { saved ->
                    val password = credentials.getPassword(saved.id)
                    saved.toFtpServer(password = password)
                }
            } catch (e: Exception) {
                emptyList()
            }
        }

    fun newId(): String = UUID.randomUUID().toString()

    fun save(server: FtpServer) {
        runBlocking(Dispatchers.IO) {
            try {
                dao.insert(server.toSavedServer())
                credentials.saveCredentials(server.id, password = server.password)
            } catch (e: Exception) {
                // Log / ignore
            }
        }
    }

    fun remove(id: String) {
        runBlocking(Dispatchers.IO) {
            try {
                dao.delete(id)
                credentials.removeCredentials(id)
            } catch (e: Exception) {
                // Log / ignore
            }
        }
    }
}
