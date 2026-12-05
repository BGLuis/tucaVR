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

    @Test
    fun concurrentRequestsForOneKeyShareASingleDecode() =
        runBlocking {
            val loader = loader()
            val decodes = AtomicInteger(0)
            val release = CompletableDeferred<Unit>()

            val results =
                (1..8).map {
                    async(Dispatchers.Default) {
                        loader.load("a") {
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

            loader.load("a") { "bitmap-a".also { decodes.incrementAndGet() } }
            val again = loader.load("a") { "other".also { decodes.incrementAndGet() } }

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

            assertNull(loader.load("audio", failing))
            now = 999L
            assertNull(loader.load("audio", failing))
            assertEquals(1, decodes.get())

            now = 1_000L
            assertNull(loader.load("audio", failing))
            assertEquals(2, decodes.get())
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

            loader.load("a", failing)
            loader.load("b", failing)
            loader.load("c", failing)
            loader.load("a", failing)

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

            val leaving = async(Dispatchers.Default) { loader.load("a", produce) }
            val staying = async(Dispatchers.Default) { loader.load("a", produce) }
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
                    loader.load("a") {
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

            assertEquals("bitmap-a", loader.load("a") { "bitmap-a" })
        }

    @Test
    fun aNullProducedAfterCancellationIsNotRememberedAsAFailure() =
        runBlocking {
            val loader = loader()
            val started = CompletableDeferred<Unit>()
            val finished = CompletableDeferred<Unit>()

            val caller =
                async(Dispatchers.Default) {
                    loader.load("a") {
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

            assertEquals("bitmap-a", loader.load("a") { "bitmap-a" })
        }
}
