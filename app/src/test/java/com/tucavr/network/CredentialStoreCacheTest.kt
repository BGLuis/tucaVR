package com.tucavr.network

import android.content.ContextWrapper
import android.content.SharedPreferences
import com.tucavr.FakeSharedPreferences
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertSame
import org.junit.Before
import org.junit.Test

class CredentialStoreCacheTest {
    private class CountingSharedPreferences(
        private val delegate: FakeSharedPreferences = FakeSharedPreferences(),
    ) : SharedPreferences by delegate {
        var getStringCalls = 0

        override fun getString(
            key: String?,
            defValue: String?,
        ): String? {
            getStringCalls++
            return delegate.getString(key, defValue)
        }
    }

    private class FakeSavedServerDao : SavedServerDao {
        override suspend fun getAll(): List<SavedServer> = emptyList()

        override suspend fun getByProtocol(protocol: ServerProtocol): List<SavedServer> = emptyList()

        override suspend fun getById(id: String): SavedServer? = null

        override suspend fun insert(server: SavedServer) {}

        override suspend fun update(server: SavedServer) {}

        override suspend fun delete(id: String) {}

        override suspend fun updateLastConnected(
            id: String,
            timestamp: Long,
        ) {}
    }

    @Before
    fun resetSingletons() {
        ServerCredentialStore.resetForTesting()
        SmbCredentialStore.resetForTesting()
        FtpCredentialStore.resetForTesting()
        SftpCredentialStore.resetForTesting()
    }

    @After
    fun cleanupSingletons() {
        ServerCredentialStore.resetForTesting()
        SmbCredentialStore.resetForTesting()
        FtpCredentialStore.resetForTesting()
        SftpCredentialStore.resetForTesting()
    }

    @Test
    fun credentialStoresReuseSingletonInstanceAcrossRepeatedCalls() {
        var prefsInitCalls = 0
        ServerCredentialStore.prefsFactory = {
            prefsInitCalls++
            FakeSharedPreferences()
        }
        val dao = FakeSavedServerDao()
        SmbCredentialStore.daoFactory = { dao }
        FtpCredentialStore.daoFactory = { dao }
        SftpCredentialStore.daoFactory = { dao }

        val ctx = ContextWrapper(null)

        val cred1 = ServerCredentialStore.getInstance(ctx)
        val cred2 = ServerCredentialStore.getInstance(ctx)
        assertSame(cred1, cred2)
        assertEquals(1, prefsInitCalls)

        assertSame(SmbCredentialStore.getInstance(ctx), SmbCredentialStore.getInstance(ctx))
        assertSame(FtpCredentialStore.getInstance(ctx), FtpCredentialStore.getInstance(ctx))
        assertSame(SftpCredentialStore.getInstance(ctx), SftpCredentialStore.getInstance(ctx))
        assertEquals(1, prefsInitCalls)
    }

    @Test
    fun serverCredentialStoreCachesDecryptedValuesAndInvalidatesOnSaveAndRemove() {
        val countingPrefs = CountingSharedPreferences()
        val store = ServerCredentialStore(countingPrefs)

        store.saveCredentials("srv-1", password = "secret", privateKey = "pem-1", hostKeyFingerprint = "fp-1")
        assertEquals("secret", store.getPassword("srv-1"))
        assertEquals("pem-1", store.getPrivateKey("srv-1"))
        assertEquals("fp-1", store.getHostKeyFingerprint("srv-1"))
        assertEquals(1, countingPrefs.getStringCalls)

        // Repeated lookups are served from memory without touching EncryptedSharedPreferences.
        assertEquals("secret", store.getPassword("srv-1"))
        assertEquals("pem-1", store.getPrivateKey("srv-1"))
        assertEquals("fp-1", store.getHostKeyFingerprint("srv-1"))
        assertEquals(1, countingPrefs.getStringCalls)

        // Updating invalidates the cache so the new password is observed.
        store.saveCredentials("srv-1", password = "updated", privateKey = null, hostKeyFingerprint = null)
        assertEquals("updated", store.getPassword("srv-1"))
        assertNull(store.getPrivateKey("srv-1"))
        assertEquals(2, countingPrefs.getStringCalls)

        // Removing invalidates the cache and returns defaults.
        store.removeCredentials("srv-1")
        assertEquals("", store.getPassword("srv-1"))
        assertNull(store.getPrivateKey("srv-1"))
        assertEquals(3, countingPrefs.getStringCalls)

        // Repeated read after removal hits the cached empty sentinel without re-reading prefs.
        assertEquals("", store.getPassword("srv-1"))
        assertEquals(3, countingPrefs.getStringCalls)
    }
}
