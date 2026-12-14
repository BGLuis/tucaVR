package com.tucavr.browser.engine

/**
 * Pure JavaScript generators for routing Horizon OS native keyboard edits into Android WebView.
 *
 * Inside a VirtualDisplay Presentation, Android WebView ignores deprecated ACTION_MULTIPLE
 * KeyEvents and does not open the system IME directly. Driving edits via Blink's `execCommand`
 * (with a value + InputEvent fallback) preserves Unicode/accented input and notifies React/SPA
 * controlled inputs without needing a browser extension.
 */
object BrowserInputScript {
    fun focusBridgeScript(bridgeName: String): String =
        """
        (function() {
          if (window.__tucaImeInstalled) return;
          window.__tucaImeInstalled = true;
          function isEditable(el) {
            if (!el) return false;
            var tag = (el.tagName || '').toUpperCase();
            if (tag === 'TEXTAREA') return true;
            if (tag === 'INPUT') {
              var t = (el.type || 'text').toLowerCase();
              return ['button','checkbox','color','file','hidden','image','radio','range','reset','submit'].indexOf(t) === -1;
            }
            return !!el.isContentEditable;
          }
          function readValue(el) {
            if (!el) return '';
            if (typeof el.value === 'string') return el.value;
            return el.innerText || '';
          }
          document.addEventListener('focusin', function(e) {
            if (isEditable(e.target) && window.$bridgeName) {
              window.$bridgeName.onFocusChanged(true, readValue(e.target));
            }
          }, true);
          document.addEventListener('click', function(e) {
            var target = isEditable(e.target) ? e.target : (isEditable(document.activeElement) ? document.activeElement : null);
            if (target && window.$bridgeName) {
              window.$bridgeName.onFocusChanged(true, readValue(target));
            }
          }, true);
          document.addEventListener('focusout', function(e) {
            if (isEditable(e.target) && window.$bridgeName) {
              window.$bridgeName.onFocusChanged(false, '');
            }
          }, true);
        })();
        """.trimIndent()

    fun insertTextScript(text: String): String {
        val quoted = quoteJsString(text)
        return """
            (function() {
              var el = document.activeElement;
              if (!el) return false;
              if (document.execCommand && document.execCommand('insertText', false, $quoted)) {
                return true;
              }
              if (typeof el.value === 'string') {
                var start = typeof el.selectionStart === 'number' ? el.selectionStart : el.value.length;
                var end = typeof el.selectionEnd === 'number' ? el.selectionEnd : el.value.length;
                if (el.setRangeText) {
                  el.setRangeText($quoted, start, end, 'end');
                } else {
                  el.value = el.value.slice(0, start) + $quoted + el.value.slice(end);
                }
                el.dispatchEvent(new Event('input', { bubbles: true }));
                return true;
              }
              return false;
            })();
            """.trimIndent()
    }

    fun deleteBackwardScript(count: Int): String {
        val clamped = count.coerceAtLeast(0)
        return """
            (function() {
              var el = document.activeElement;
              if (!el || $clamped <= 0) return false;
              var ok = false;
              if (document.execCommand) {
                for (var i = 0; i < $clamped; i++) {
                  if (document.execCommand('delete', false, null)) ok = true;
                }
              }
              if (!ok && typeof el.value === 'string') {
                var start = typeof el.selectionStart === 'number' ? el.selectionStart : el.value.length;
                var end = typeof el.selectionEnd === 'number' ? el.selectionEnd : el.value.length;
                var from = Math.max(0, start === end ? start - $clamped : start);
                el.value = el.value.slice(0, from) + el.value.slice(end);
                if (el.setSelectionRange) el.setSelectionRange(from, from);
                el.dispatchEvent(new Event('input', { bubbles: true }));
                ok = true;
              }
              return ok;
            })();
            """.trimIndent()
    }

    fun replaceValueScript(text: String): String {
        val quoted = quoteJsString(text)
        return """
            (function() {
              var el = document.activeElement;
              if (!el) return false;
              if (typeof el.value === 'string') {
                if (el.select) el.select();
                if (document.execCommand && document.execCommand('insertText', false, $quoted)) {
                  return true;
                }
                el.value = $quoted;
                el.dispatchEvent(new Event('input', { bubbles: true }));
                return true;
              }
              return false;
            })();
            """.trimIndent()
    }

    /**
     * Computes the minimal edit script to transform [previous] into [updated].
     */
    fun diffEditScript(
        previous: String,
        updated: String,
    ): String? =
        when {
            updated == previous -> null
            updated.startsWith(previous) -> insertTextScript(updated.substring(previous.length))
            previous.startsWith(updated) -> deleteBackwardScript(previous.length - updated.length)
            else -> replaceValueScript(updated)
        }

    internal fun quoteJsString(value: String): String {
        val sb = StringBuilder(value.length + 2)
        sb.append('"')
        for (ch in value) {
            when (ch) {
                '\\' -> sb.append("\\\\")
                '"' -> sb.append("\\\"")
                '\n' -> sb.append("\\n")
                '\r' -> sb.append("\\r")
                '\t' -> sb.append("\\t")
                '\u2028' -> sb.append("\\u2028")
                '\u2029' -> sb.append("\\u2029")
                else -> {
                    if (ch.code < 0x20) {
                        sb.append(String.format("\\u%04x", ch.code))
                    } else {
                        sb.append(ch)
                    }
                }
            }
        }
        sb.append('"')
        return sb.toString()
    }
}
