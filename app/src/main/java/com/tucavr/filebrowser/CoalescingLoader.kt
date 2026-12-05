package com.tucavr.filebrowser

import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Deferred
import kotlinx.coroutines.async
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.isActive

/**
 * Loads values by key for views that rebind the same items over and over (thumbnail grids):
 * a hit in [memoryGet] returns at once, concurrent requests for one key share a single
 * [load] `produce` job, and a key whose job produced null is answered with null for
 * [negativeTtlMs] instead of being produced again.
 *
 * The shared job runs in [scope], not in the caller, so one caller leaving (its row scrolled
 * away) does not cancel the work the others still wait for; it is cancelled only when every
 * caller has left. A null produced after that cancellation is not remembered as a failure.
 */
internal class CoalescingLoader<V : Any>(
    private val scope: CoroutineScope,
    private val memoryGet: (String) -> V?,
    private val memoryPut: (String, V) -> Unit,
    private val negativeTtlMs: Long,
    private val maxNegativeEntries: Int,
    private val clock: () -> Long = System::currentTimeMillis,
) {
    private class Call<V>(
        val deferred: Deferred<V?>,
    ) {
        var waiters = 0
    }

    private val lock = Any()
    private val calls = HashMap<String, Call<V>>()
    private val failureExpiry = LinkedHashMap<String, Long>()

    suspend fun load(
        key: String,
        produce: suspend () -> V?,
    ): V? {
        memoryGet(key)?.let { return it }
        val call =
            synchronized(lock) {
                if (hasRecentFailure(key)) return null
                calls.getOrPut(key) { Call(scope.async { produceAndRecord(key, produce) }) }.also { it.waiters++ }
            }
        try {
            return call.deferred.await()
        } finally {
            synchronized(lock) {
                call.waiters--
                if (call.waiters == 0) {
                    if (calls[key] === call) calls.remove(key)
                    call.deferred.cancel()
                }
            }
        }
    }

    private suspend fun produceAndRecord(
        key: String,
        produce: suspend () -> V?,
    ): V? {
        val value = produce()
        if (value != null) {
            memoryPut(key, value)
        } else if (currentCoroutineContext().isActive) {
            synchronized(lock) { rememberFailure(key) }
        }
        return value
    }

    private fun hasRecentFailure(key: String): Boolean {
        val expiresAt = failureExpiry[key] ?: return false
        if (clock() < expiresAt) return true
        failureExpiry.remove(key)
        return false
    }

    private fun rememberFailure(key: String) {
        failureExpiry.remove(key)
        failureExpiry[key] = clock() + negativeTtlMs
        while (failureExpiry.size > maxNegativeEntries) {
            failureExpiry.remove(failureExpiry.keys.first())
        }
    }
}
