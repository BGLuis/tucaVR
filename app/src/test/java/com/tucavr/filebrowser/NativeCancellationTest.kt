package com.tucavr.filebrowser

import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.cancel
import kotlinx.coroutines.cancelAndJoin
import kotlinx.coroutines.launch
import kotlinx.coroutines.runBlocking
import kotlinx.coroutines.withContext
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import java.util.Collections
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean

class NativeCancellationTest {
    // The folder scan and thumbnail probe hold a semaphore permit while blocked in JNI; the
    // cancel must reach Rust while the call still blocks, or the permit waits for a network timeout.
    @Test
    fun cancellingTheCallerReachesNativeCodeWhileTheBlockingCallIsStillRunning() =
        runBlocking {
            val blockStarted = CountDownLatch(1)
            val nativeCancelled = CountDownLatch(1)
            val cancelledTokens = Collections.synchronizedList(mutableListOf<Long>())
            val cancelSeenWhileBlocked = AtomicBoolean(false)
            var blockToken = -1L

            val job =
                launch(Dispatchers.IO) {
                    NativeCancellation.run(
                        cancel = { token ->
                            cancelledTokens += token
                            nativeCancelled.countDown()
                        },
                    ) { token ->
                        blockToken = token
                        blockStarted.countDown()
                        // Stands in for the JNI call: it returns once Rust saw the cancel, or gives up.
                        cancelSeenWhileBlocked.set(nativeCancelled.await(2, TimeUnit.SECONDS))
                    }
                }

            assertTrue(blockStarted.await(5, TimeUnit.SECONDS))
            job.cancelAndJoin()
            assertTrue("cancel must arrive before the blocking call returns", cancelSeenWhileBlocked.get())
            assertEquals(listOf(blockToken), cancelledTokens.toList())
        }

    @Test
    fun aCallThatCompletesNormallyNeverCancelsItsToken() =
        runBlocking {
            val cancelledTokens = Collections.synchronizedList(mutableListOf<Long>())
            val result =
                withContext(Dispatchers.IO) {
                    NativeCancellation.run(cancel = { cancelledTokens += it }) { token -> token * 2 }
                }
            assertTrue(result > 0)
            assertTrue(cancelledTokens.isEmpty())
        }

    @Test
    fun anAlreadyCancelledCallerSkipsBlockAndCancel() =
        runBlocking {
            val blockRan = AtomicBoolean(false)
            val cancelRan = AtomicBoolean(false)
            val caughtCancellation = AtomicBoolean(false)
            val job =
                launch(Dispatchers.IO) {
                    cancel()
                    try {
                        NativeCancellation.run(cancel = { cancelRan.set(true) }) {
                            blockRan.set(true)
                        }
                    } catch (_: CancellationException) {
                        caughtCancellation.set(true)
                    }
                }
            job.join()
            assertTrue(caughtCancellation.get())
            assertFalse("block must not run when caller is already cancelled", blockRan.get())
            assertFalse("cancel must not be called when no JNI call started", cancelRan.get())
        }

    @Test
    fun everyCallGetsItsOwnNonZeroToken() =
        runBlocking {
            val tokens =
                (1..3).map {
                    withContext(Dispatchers.IO) { NativeCancellation.run(cancel = {}) { token -> token } }
                }
            assertEquals(3, tokens.toSet().size)
            assertTrue(tokens.all { it != 0L })
        }
}
