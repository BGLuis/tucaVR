package com.tucavr.network

import android.content.Context
import com.tucavr.history.AppDatabase
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.runBlocking
import java.util.UUID

/**
 * Um servidor SFTP salvo (T6.4/T6.2) — mesmo desenho de [FtpServer], com
 * [privateKey] a mais: conteudo PEM da chave privada (NAO um caminho de
 * arquivo — ver `rust/protocols/src/sftp/uri.rs`), `null` quando a
 * autenticacao usada e por senha.
 */
data class SftpServer(
    val id: String,
    val name: String,
    val host: String,
    val port: Int,
    val username: String,
    val password: String,
    val privateKey: String?,
    val hostKeyFingerprint: String? = null,
) {
    val usesKeyAuth: Boolean get() = !privateKey.isNullOrEmpty()

    override fun toString(): String {
        val passRedacted = if (password.isEmpty()) "" else "[REDACTED]"
        val keyRedacted =
            when {
                privateKey == null -> "null"
                privateKey.isEmpty() -> ""
                else -> "[REDACTED]"
            }
        return "SftpServer(id=$id, name=$name, host=$host, port=$port, " +
            "username=$username, password=$passRedacted, privateKey=$keyRedacted)"
    }
}

/**
 * T11.1 / T6.4: Adaptador de persistencia SFTP respaldado pelo Room (`saved_servers`)
 * e [ServerCredentialStore] (AES256-GCM via Android Keystore).
 */
class SftpCredentialStore(
    private val dao: SavedServerDao,
    private val credentials: ServerCredentialStore,
) {
    constructor(context: Context) : this(
        daoFactory(context.applicationContext ?: context),
        ServerCredentialStore.getInstance(context),
    )

    companion object {
        @Volatile
        private var instance: SftpCredentialStore? = null

        internal var daoFactory: (Context) -> SavedServerDao = { ctx ->
            AppDatabase.getInstance(ctx).savedServerDao()
        }

        fun getInstance(context: Context): SftpCredentialStore {
            instance?.let { return it }
            val appContext = context.applicationContext ?: context
            return synchronized(this) {
                instance ?: SftpCredentialStore(appContext).also { instance = it }
            }
        }

        internal fun resetForTesting() {
            synchronized(this) {
                instance = null
                daoFactory = { ctx -> AppDatabase.getInstance(ctx).savedServerDao() }
            }
        }
    }

    fun list(): List<SftpServer> =
        runBlocking(Dispatchers.IO) {
            try {
                dao.getByProtocol(ServerProtocol.SFTP).map { saved ->
                    val password = credentials.getPassword(saved.id)
                    val privateKey = credentials.getPrivateKey(saved.id)
                    val hostKeyFingerprint = credentials.getHostKeyFingerprint(saved.id)
                    saved.toSftpServer(
                        password = password,
                        privateKey = privateKey,
                        hostKeyFingerprint = hostKeyFingerprint,
                    )
                }
            } catch (e: Exception) {
                emptyList()
            }
        }

    fun newId(): String = UUID.randomUUID().toString()

    fun save(server: SftpServer) {
        runBlocking(Dispatchers.IO) {
            try {
                dao.insert(server.toSavedServer())
                credentials.saveCredentials(
                    server.id,
                    password = server.password,
                    privateKey = server.privateKey,
                    hostKeyFingerprint = server.hostKeyFingerprint,
                )
            } catch (e: Exception) {
                // Log / ignore
            }
        }
    }

    /**
     * Pins [fingerprint] for a saved server, or forgets the pinned one when null so the next
     * connection asks the user to trust the server again (#223). Password and key are kept.
     */
    fun setHostKeyFingerprint(
        id: String,
        fingerprint: String?,
    ) {
        credentials.saveCredentials(
            id,
            password = credentials.getPassword(id),
            privateKey = credentials.getPrivateKey(id),
            hostKeyFingerprint = fingerprint,
        )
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
