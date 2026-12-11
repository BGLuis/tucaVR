package com.tucavr.filebrowser

import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.async
import kotlinx.coroutines.awaitAll
import kotlinx.coroutines.awaitCancellation
import kotlinx.coroutines.cancelAndJoin
import kotlinx.coroutines.runBlocking
import kotlinx.coroutines.withTimeout
import kotlinx.coroutines.yield
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.atomic.AtomicInteger

class CoalescingLoaderTest {
    private val memory = ConcurrentHashMap<String, String>()
    private var now = 0L

    private fun loader(
        ttlMs: Long = 1_000L,
        maxNegative: Int = 8,
    ) = CoalescingLoader<String>(
        scope = CoroutineScope(SupervisorJob() + Dispatchers.Default),
        memoryGet = { memory[it] },
        memoryPut = { key, value -> memory[key] = value },
        negativeTtlMs = ttlMs,
        maxNegativeEntries = maxNegative,
        clock = { now },
    )

    // Tests speak in nullable results: null stands for a file with nothing to show.
    private suspend fun CoalescingLoader<String>.loadOrMissing(
        key: String,
        produce: suspend () -> String?,
    ): String? = load(key) { produce()?.let { Produced.Value(it) } ?: Produced.Missing }

    @Test
    fun concurrentRequestsForOneKeyShareASingleDecode() =
        runBlocking {
            val loader = loader()
            val decodes = AtomicInteger(0)
            val release = CompletableDeferred<Unit>()

            val results =
                (1..8).map {
                    async(Dispatchers.Default) {
                        loader.loadOrMissing("a") {
                            decodes.incrementAndGet()
                            release.await()
                            "bitmap-a"
                        }
                    }
                }
            withTimeout(1_000) { while (decodes.get() == 0) yield() }
            release.complete(Unit)

            assertEquals(List(8) { "bitmap-a" }, results.awaitAll())
            assertEquals(1, decodes.get())
        }

    @Test
    fun aDecodedValueIsServedFromMemoryOnRebind() =
        runBlocking {
            val loader = loader()
            val decodes = AtomicInteger(0)

            loader.loadOrMissing("a") { "bitmap-a".also { decodes.incrementAndGet() } }
            val again = loader.loadOrMissing("a") { "other".also { decodes.incrementAndGet() } }

            assertEquals("bitmap-a", again)
            assertEquals(1, decodes.get())
        }

    @Test
    fun aFailedProbeIsNotDecodedAgainUntilTheNegativeEntryExpires() =
        runBlocking {
            val loader = loader(ttlMs = 1_000L)
            val decodes = AtomicInteger(0)
            val failing: suspend () -> String? = {
                decodes.incrementAndGet()
                null
            }

            assertNull(loader.loadOrMissing("audio", failing))
            now = 999L
            assertNull(loader.loadOrMissing("audio", failing))
            assertEquals(1, decodes.get())

            now = 1_000L
            assertNull(loader.loadOrMissing("audio", failing))
            assertEquals(2, decodes.get())
        }

    @Test
    fun anUnavailableSourceIsAskedAgainOnTheNextBind() =
        runBlocking {
            val loader = loader()
            val attempts = AtomicInteger(0)
            val serverDown: suspend () -> Produced<String> = {
                attempts.incrementAndGet()
                Produced.Unavailable
            }

            assertNull(loader.load("smb-video", serverDown))
            assertNull(loader.load("smb-video", serverDown))

            assertEquals(2, attempts.get())
            assertEquals("bitmap", loader.load("smb-video") { Produced.Value("bitmap") })
        }

    @Test
    fun negativeEntriesAreBoundedOldestFirst() =
        runBlocking {
            val loader = loader(maxNegative = 2)
            val decodes = AtomicInteger(0)
            val failing: suspend () -> String? = {
                decodes.incrementAndGet()
                null
            }

            loader.loadOrMissing("a", failing)
            loader.loadOrMissing("b", failing)
            loader.loadOrMissing("c", failing)
            loader.loadOrMissing("a", failing)

            assertEquals(4, decodes.get())
        }

    @Test
    fun oneCallerLeavingDoesNotCancelTheDecodeAnotherCallerStillAwaits() =
        runBlocking {
            val loader = loader()
            val started = CompletableDeferred<Unit>()
            val release = CompletableDeferred<Unit>()
            val produce: suspend () -> String? = {
                started.complete(Unit)
                release.await()
                "bitmap-a"
            }

            val leaving = async(Dispatchers.Default) { loader.loadOrMissing("a", produce) }
            val staying = async(Dispatchers.Default) { loader.loadOrMissing("a", produce) }
            started.await()
            leaving.cancelAndJoin()
            release.complete(Unit)

            assertEquals("bitmap-a", staying.await())
        }

    @Test
    fun theDecodeIsCancelledWhenEveryCallerLeavesAndIsNotRememberedAsAFailure() =
        runBlocking {
            val loader = loader()
            val started = CompletableDeferred<Unit>()
            val cancelled = CompletableDeferred<Unit>()

            val caller =
                async(Dispatchers.Default) {
                    loader.loadOrMissing("a") {
                        started.complete(Unit)
                        try {
                            awaitCancellation()
                        } finally {
                            cancelled.complete(Unit)
                        }
                    }
                }
            started.await()
            caller.cancelAndJoin()
            withTimeout(1_000) { cancelled.await() }

            assertEquals("bitmap-a", loader.loadOrMissing("a") { "bitmap-a" })
        }

    @Test
    fun aNullProducedAfterCancellationIsNotRememberedAsAFailure() =
        runBlocking {
            val loader = loader()
            val started = CompletableDeferred<Unit>()
            val finished = CompletableDeferred<Unit>()

            val caller =
                async(Dispatchers.Default) {
                    loader.loadOrMissing("a") {
                        started.complete(Unit)
                        // Like a cancelled JNI probe in NetworkThumbnailGenerator: null, no throw.
                        val result: String? =
                            try {
                                awaitCancellation()
                            } catch (e: CancellationException) {
                                null
                            }
                        finished.complete(Unit)
                        result
                    }
                }
            started.await()
            caller.cancelAndJoin()
            withTimeout(1_000) { finished.await() }

            assertEquals("bitmap-a", loader.loadOrMissing("a") { "bitmap-a" })
        }
}
