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
     * Pauses every `<video>` and `<audio>` element on the current document (used when suspending
     * the browser while handing off playback to the native player).
     */
    fun pauseAllScript(): String =
        "(function(){document.querySelectorAll('video,audio').forEach(function(m){try{m.pause();}catch(e){}});})();"

    /**
     * Installs an idempotent media observer on the page that reports `<video>` playback state and
     * all candidate source URLs to the native bridge (`window.<bridgeName>.onMediaState(json)`).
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
              if (vids[j].currentSrc || vids[j].src || vids[j].querySelector('source[src]')) return vids[j];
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
          function addCandidate(list, seen, rawUrl, label) {
            if (!rawUrl || typeof rawUrl !== 'string') return;
            var u = rawUrl.trim();
            if (!u || seen[u] || list.length >= 24) return;
            if (u.indexOf('http://') !== 0 && u.indexOf('https://') !== 0) {
              try {
                var resolved = new URL(u, window.location.href).href;
                if (resolved.indexOf('http://') === 0 || resolved.indexOf('https://') === 0) u = resolved;
                else return;
              } catch (e) { return; }
            }
            seen[u] = true;
            list.push({ url: u, label: label ? String(label).trim() : '' });
          }
          function collectSources(v) {
            var list = [];
            var seen = {};
            if (!v) return list;
            var labelFor = function(el) {
              if (!el || !el.getAttribute) return '';
              return el.getAttribute('label') || el.getAttribute('quality') ||
                el.getAttribute('data-quality') || el.getAttribute('data-res') ||
                el.getAttribute('res') || el.getAttribute('size') ||
                el.getAttribute('data-label') || el.getAttribute('title') || '';
            };
            var nodes = v.querySelectorAll('source');
            for (var i = 0; i < nodes.length; i++) {
              var s = nodes[i];
              addCandidate(list, seen, s.src || s.getAttribute('src') || s.getAttribute('data-src'), labelFor(s));
            }
            addCandidate(list, seen, v.currentSrc, v.videoHeight > 0 ? (v.videoHeight + 'p') : '');
            addCandidate(list, seen, v.src, '');
            ['data-src','data-hd-src','data-4k-src','data-8k-src','data-url'].forEach(function(attr) {
              addCandidate(list, seen, v.getAttribute(attr), attr);
            });
            try {
              var player = v.player || (window.videojs && v.id && window.videojs.getPlayer ? window.videojs.getPlayer(v.id) : null);
              if (player && typeof player.currentSources === 'function') {
                var ps = player.currentSources() || [];
                for (var k = 0; k < ps.length; k++) {
                  if (ps[k] && ps[k].src) addCandidate(list, seen, ps[k].src, ps[k].label || ps[k].res || '');
                }
              }
            } catch (e) {}
            try {
              var extra = document.querySelectorAll('dl8-video source[src], a-assets video source[src]');
              for (var m = 0; m < extra.length; m++) {
                addCandidate(list, seen, extra[m].src || extra[m].getAttribute('src'), labelFor(extra[m]));
              }
            } catch (e) {}
            return list;
          }
          function emit(force) {
            if (!window.$bridgeName) return;
            var now = Date.now();
            if (!force && (now - lastEmit) < 450) return;
            var v = pickVideo();
            var payload = JSON.stringify(v ? {
              hasVideo: true,
              src: readSrc(v),
              sources: collectSources(v),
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
            ['play','pause','ended','volumechange','loadstart','loadedmetadata','durationchange','emptied','encrypted'].forEach(function(ev) {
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
            new MutationObserver(function() { scan(); }).observe(document.documentElement, {
              childList: true,
              subtree: true,
              attributes: true,
              attributeFilter: ['src']
            });
          }
        })();
        """.trimIndent()
}
