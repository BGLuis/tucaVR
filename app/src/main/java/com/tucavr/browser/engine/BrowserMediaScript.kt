package com.tucavr.browser.engine

import com.tucavr.browser.state.MediaCommand

object BrowserMediaScript {
    /**
     * Pure JS expression for `WebView.evaluateJavascript` (#118): never triggers a `javascript:`
     * navigation and targets the largest/active `<video>` element on the page.
     */
    fun evalFor(command: MediaCommand): String {
        val action =
            when (command) {
                MediaCommand.Play -> "v.play();"
                MediaCommand.Pause -> "v.pause();"
                MediaCommand.ToggleMute -> "v.muted=!v.muted;"
                is MediaCommand.Skip -> "v.currentTime=Math.max(0,(v.currentTime||0)+(${command.seconds}));"
            }
        return "(function(){var v=document.querySelector('video');if(!v)return false;$action return true;}())"
    }

    // Kept for backwards compatibility with existing unit tests; WebView uses evalFor() directly.
    fun uriFor(command: MediaCommand): String {
        val action =
            when (command) {
                MediaCommand.Play -> "v.play();"
                MediaCommand.Pause -> "v.pause();"
                MediaCommand.ToggleMute -> "v.muted=!v.muted;"
                is MediaCommand.Skip -> "v.currentTime+=${command.seconds};"
            }
        return "javascript:void(function(){var v=document.querySelector('video');if(!v)return;$action}())"
    }

    /**
     * Installs an idempotent media observer on the page that reports `<video>` playback state and
     * source metadata to the native bridge (`window.<bridgeName>.onMediaState(json)`).
     */
    fun observerScript(bridgeName: String): String =
        """
        (function() {
          if (window.__tucaMediaInstalled) return;
          window.__tucaMediaInstalled = true;
          var lastEmit = 0;
          var lastPayload = '';
          function pickVideo() {
            var vids = document.querySelectorAll('video');
            if (!vids.length) return null;
            for (var i = 0; i < vids.length; i++) {
              if (!vids[i].paused && vids[i].readyState >= 2) return vids[i];
            }
            for (var j = 0; j < vids.length; j++) {
              if (vids[j].currentSrc || vids[j].src) return vids[j];
            }
            return vids[0];
          }
          function readSrc(v) {
            if (!v) return '';
            if (v.currentSrc) return v.currentSrc;
            if (v.src) return v.src;
            var s = v.querySelector('source[src]');
            return s ? (s.src || '') : '';
          }
          function emit(force) {
            if (!window.$bridgeName) return;
            var now = Date.now();
            if (!force && (now - lastEmit) < 450) return;
            var v = pickVideo();
            var payload = JSON.stringify(v ? {
              hasVideo: true,
              src: readSrc(v),
              hasMediaKeys: !!v.mediaKeys,
              paused: !!v.paused,
              muted: !!v.muted,
              currentTime: isFinite(v.currentTime) ? v.currentTime : 0,
              duration: isFinite(v.duration) ? v.duration : 0
            } : { hasVideo: false });
            if (!force && payload === lastPayload) return;
            lastEmit = now;
            lastPayload = payload;
            window.$bridgeName.onMediaState(payload);
          }
          function bindVideo(v) {
            if (!v || v.__tucaBound) return;
            v.__tucaBound = true;
            ['play','pause','ended','volumechange','loadedmetadata','emptied','encrypted'].forEach(function(ev) {
              v.addEventListener(ev, function() { emit(true); }, { passive: true });
            });
            v.addEventListener('timeupdate', function() { emit(false); }, { passive: true });
          }
          function scan() {
            var vids = document.querySelectorAll('video');
            for (var i = 0; i < vids.length; i++) bindVideo(vids[i]);
            emit(true);
          }
          scan();
          if (window.MutationObserver && document.documentElement) {
            new MutationObserver(function() { scan(); }).observe(document.documentElement, { childList: true, subtree: true });
          }
        })();
        """.trimIndent()
}
