package com.tucavr.screens

import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.asCoroutineDispatcher
import kotlinx.coroutines.launch
import kotlinx.coroutines.runBlocking
import kotlinx.coroutines.withContext
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test
import java.util.concurrent.CountDownLatch
import java.util.concurrent.Executors

/**
 * The photo viewer hands a Bitmap to native inside an IO block; if the load is cancelled meanwhile, the result
 * must still come back, or native would show a photo whose Bitmap the viewer lost track of.
 */
class WithIoUncancelledTest {
    // Stands in for the main thread the viewer's coroutines resume on.
    private val executor = Executors.newSingleThreadExecutor()
    private val caller = executor.asCoroutineDispatcher()

    @After
    fun tearDown() {
        executor.shutdownNow()
    }

    private fun resultAfterCancellingTheCaller(ioCall: suspend (() -> String) -> String): String? =
        runBlocking {
            val blockStarted = CompletableDeferred<Unit>()
            val releaseBlock = CountDownLatch(1)
            var result: String? = null
            val load =
                launch(caller) {
                    result =
                        ioCall {
                            blockStarted.complete(Unit)
                            releaseBlock.await()
                            "loaded"
                        }
                }
            blockStarted.await()
            load.cancel()
            releaseBlock.countDown()
            load.join()
            result
        }

    @Test
    fun returnsTheIoResultWhenTheCallerIsCancelledDuringTheBlock() {
        assertEquals("loaded", resultAfterCancellingTheCaller { block -> withIoUncancelled(block) })
    }

    @Test
    fun plainWithContextDropsThatResult() {
        assertNull(resultAfterCancellingTheCaller { block -> withContext(Dispatchers.IO) { block() } })
    }
}
