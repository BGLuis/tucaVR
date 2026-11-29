package com.tucavr.filebrowser

import kotlinx.coroutines.CoroutineStart
import kotlinx.coroutines.Job
import kotlinx.coroutines.awaitCancellation
import kotlinx.coroutines.coroutineScope
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.launch
import java.util.concurrent.atomic.AtomicLong

/**
 * Forwards coroutine cancellation to a blocking JNI call that takes a cancel token.
 *
 * A thread blocked in JNI never sees its Job being cancelled, and `Job.invokeOnCompletion`
 * only fires once that call has returned, which is too late to stop it. A child watcher
 * coroutine is cancelled together with the caller and calls [cancel] while the JNI call is
 * still running. The caller must run on a multi-threaded dispatcher (`Dispatchers.IO`): the
 * watcher needs a free thread while [block] holds the current one.
 */
object NativeCancellation {
    private val nextToken = AtomicLong(0L)

    suspend fun <T> run(
        cancel: (Long) -> Unit,
        block: suspend (cancelToken: Long) -> T,
    ): T =
        coroutineScope {
            val scope = coroutineContext[Job]!!
            scope.ensureActive()
            val token = nextToken.incrementAndGet()
            val watcher =
                launch(start = CoroutineStart.UNDISPATCHED) {
                    try {
                        awaitCancellation()
                    } finally {
                        if (scope.isCancelled) cancel(token)
                    }
                }
            try {
                block(token)
            } finally {
                watcher.cancel()
            }
        }
}
