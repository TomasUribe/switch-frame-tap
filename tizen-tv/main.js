/* Switch Frame Tap TV receiver (Samsung Tizen). The console's stream over a
 * WebSocket (port 9952): SFTR headers (32 bytes) and their payloads, as on
 * USB - H.264 access units into Media Source Extensions, 48 kHz stereo PCM
 * into Web Audio, status packets on the home screen. ES5: the 2018 TVs'
 * web engine is old. */
(function () {
    'use strict';

    var WS_PORT = 9952;
    var MAGIC = 0x52544653;          /* "SFTR" */
    var F_H264 = 2, F_KEY = 4, F_AUDIO = 8, F_STATUS = 16, F_REPORT = 256;
    /* the queue is kept short by playing a little faster, never by seeking
     * while it is near: a seek makes the TV's decoder start over from a
     * keyframe (measured on a 2018 TV: 46 seeks in 4 s, playback stalled) */
    var tune = window.sftTune = { ok: 0.30, fast: 0.50, jump: 0.8, k1: 0.85, k2: 0.6 };   /* below ~0.2 s queued a 2018 TV stalls */
    var AUDIO_CUSHION = 0.06, AUDIO_MAX = 0.18;

    var video = document.getElementById('video');
    var home = document.getElementById('home');
    var statusEl = document.getElementById('status');
    var detailEl = document.getElementById('detail');
    var ipEl = document.getElementById('ip');
    var statsEl = document.getElementById('stats');

    /* counters for the stats line and for a debugger (window.sftDebug) */
    var dbg = window.sftDebug = { jsMs: 0, msgs: 0, frames: 0, appends: 0, appendMs: 0, appendBytes: 0 };
    var typed = '';
    try { typed = localStorage.getItem('sft_ip') || ''; } catch (e) { }
    ipEl.textContent = typed;

    function setStatus(head, detail) {
        statusEl.textContent = head;
        detailEl.textContent = detail || '';
    }
    function showHome(on) { home.className = on ? '' : 'hidden'; }

    /* ---- remote keys ---- */
    try {
        var keys = ['0', '1', '2', '3', '4', '5', '6', '7', '8', '9', 'ColorF0Red', 'ColorF1Green', 'ColorF2Yellow', 'ColorF3Blue', 'Info'];
        for (var k = 0; k < keys.length; k++) { tizen.tvinputdevice.registerKey(keys[k]); }
    } catch (e) { }
    document.addEventListener('keydown', function (e) {
        var c = e.keyCode;
        if (c === 10009) {                       /* Back */
            if (sock) { disconnect('Disconnected'); return; }
            try { tizen.application.getCurrentApplication().exit(); } catch (x) { }
            return;
        }
        if (c >= 48 && c <= 57) { typeChar(String.fromCharCode(c)); return; }
        if (c === 190 || c === 110 || c === 39 || c === 403 /* red: dot */) { typeChar('.'); return; }
        if (c === 37 || c === 8 || c === 46) { typed = typed.slice(0, -1); ipEl.textContent = typed; return; }
        if (c === 13) { if (!sock) { connect(typed); } return; }
        if (c === 457 || c === 406) { statsOn = !statsOn; statsEl.style.display = statsOn ? 'block' : 'none'; return; }   /* Info / blue: stats */
    });
    function typeChar(ch) {
        if (sock) { return; }
        if (typed.length < 15) { typed += ch; ipEl.textContent = typed; }
        /* after a full address, a pause connects by itself */
        clearTimeout(typeChar.t);
        if (/^\d+\.\d+\.\d+\.\d+$/.test(typed)) { typeChar.t = setTimeout(function () { if (!sock) { connect(typed); } }, 1500); }
    }

    /* ---- the connection ---- */
    var sock = null, retryTimer = null, lastData = 0;
    var chunks = [], chunkBytes = 0;

    function connect(ip) {
        if (!/^\d+\.\d+\.\d+\.\d+$/.test(ip)) { setStatus('Type the Switch\'s address', 'Number keys; the red button or the arrow types a dot.'); return; }
        clearTimeout(retryTimer);
        setStatus('Connecting to ' + ip + '...', '');
        var ws;
        try { ws = new WebSocket('ws://' + ip + ':' + WS_PORT + '/'); } catch (e) { setStatus('Cannot connect', String(e)); return; }
        ws.binaryType = 'arraybuffer';
        sock = ws;
        var opened = false, silent = false;
        /* the console answers one viewer at a time: with another one connected
         * (or a router that drops the port) the socket stays "connecting"
         * without an error (#156) - say so, and try again */
        var openTimer = setTimeout(function () {
            if (sock === ws && !opened) { silent = true; try { ws.close(); } catch (e) { } if (sock === ws) { ws.onclose(); } }
        }, 8000);
        ws.onopen = function () {
            clearTimeout(openTimer);
            opened = true;
            try { localStorage.setItem('sft_ip', ip); } catch (e) { }
            setStatus('Connected - waiting for a game', 'Start a game on the Switch.');
            ws.send(new Uint8Array([83, 70, 84, 75]));   /* "SFTK": a keyframe, please */
            lastData = Date.now();
        };
        ws.onmessage = function (ev) {
            var t = performance.now();
            lastData = Date.now();
            onBytes(new Uint8Array(ev.data));
            dbg.jsMs += performance.now() - t;
            dbg.msgs++;
        };
        ws.onclose = function () {
            clearTimeout(openTimer);
            if (sock !== ws) { return; }
            sock = null;
            resetPlayback();
            showHome(true);
            setStatus(opened ? 'The Switch went away - trying again' : silent ? ip + ' does not answer - trying again' : 'No Switch at ' + ip + ' - trying again',
                      opened ? '' : silent ? 'Close Switch Frame Tap on the PC or phone first (one viewer at a time). The Switch needs version 0.7.27.' : 'The Switch needs version 0.7.27 (0.7.26 has no TV support), and Connection set to network (then a restart).');
            retryTimer = setTimeout(function () { connect(ip); }, 3000);
        };
        ws.onerror = function () { };
    }
    function disconnect(msg) {
        clearTimeout(retryTimer);
        var ws = sock;
        sock = null;
        if (ws) { try { ws.close(); } catch (e) { } }
        resetPlayback();
        showHome(true);
        setStatus(msg, 'Enter connects again.');
    }
    /* nothing for 6 s on an open connection: start over (the console drops
     * a viewer that does not read after 4 s) */
    setInterval(function () {
        if (sock && sock.readyState === 1 && Date.now() - lastData > 6000) { var w = sock; sock = null; try { w.close(); } catch (e) { } connect(typed || ipEl.textContent); }
    }, 1000);

    /* ---- the byte stream: SFTR headers and payloads ---- */
    function onBytes(b) {
        chunks.push(b);
        chunkBytes += b.length;
        for (;;) {
            if (chunkBytes < 32) { return; }
            var hdr = peek(32);
            var dv = new DataView(hdr.buffer, hdr.byteOffset, 32);
            if (dv.getUint32(0, true) !== MAGIC) { take(1); continue; }   /* resync a byte at a time */
            var len = dv.getUint32(20, true);
            if (len > 16 * 1024 * 1024) { take(1); continue; }
            if (chunkBytes < 32 + len) { return; }
            var h = {
                flags: dv.getUint16(6, true), width: dv.getUint32(8, true), height: dv.getUint32(12, true),
                crop: dv.getUint32(24, true), kind: dv.getUint32(28, true)
            };
            take(32);
            packet(h, take(len));
        }
    }
    function peek(n) {
        if (chunks[0].length >= n) { return chunks[0].subarray(0, n); }
        var out = new Uint8Array(n), off = 0, i = 0;
        while (off < n) { var c = chunks[i++], m = Math.min(c.length, n - off); out.set(c.subarray(0, m), off); off += m; }
        return out;
    }
    function take(n) {
        var out = (chunks[0].length >= n) ? chunks[0].subarray(0, n) : new Uint8Array(n), off = 0;
        if (chunks[0].length >= n) {
            chunks[0] = chunks[0].subarray(n);
            if (chunks[0].length === 0) { chunks.shift(); }
        } else {
            while (off < n) {
                var c = chunks[0], m = Math.min(c.length, n - off);
                out.set(c.subarray(0, m), off);
                off += m;
                if (m === c.length) { chunks.shift(); } else { chunks[0] = c.subarray(m); }
            }
        }
        chunkBytes -= n;
        return out;
    }

    function packet(h, p) {
        if (h.flags & F_REPORT) { return; }
        if (h.flags & F_AUDIO) {
            if (h.flags & F_STATUS) { statusPacket(p); return; }
            if (h.width === 48000 && h.height === 2) { audio(p); }
            return;
        }
        if (h.flags & F_H264) { videoFrame(h, p); }
    }

    /* why the console sends no picture: { version, reason, head[64], detail[120] } */
    function statusPacket(p) {
        if (p.length < 8 + 64) { return; }
        var head = cstr(p.subarray(8, 72)), detail = p.length >= 192 ? cstr(p.subarray(72, 192)) : '';
        if (Date.now() - lastFrame > 1500) { showHome(true); setStatus(head || 'Connected - waiting for a game', detail); }
    }
    function cstr(b) {
        var s = '';
        for (var i = 0; i < b.length && b[i] !== 0; i++) { s += String.fromCharCode(b[i]); }
        try { return decodeURIComponent(escape(s)); } catch (e) { return s; }
    }

    /* ---- video: Media Source Extensions ---- */
    var mux = null, ms = null, sb = null, pending = [], t0 = 0, tPrev = 0, vClock = 0, lastDts = -1, lastFrame = 0, waitKey = true;
    var frames = 0, shownFrames = 0, statsOn = false, statT = Date.now(), lastBytes = 0, bytes = 0;

    function resetPlayback() {
        mux = null; sb = null; pending = []; waitKey = true; lastDts = -1; t0 = 0; vClock = 0;
        chunks = []; chunkBytes = 0;
        if (ms) { try { video.removeAttribute('src'); video.load(); } catch (e) { } ms = null; }
        audioReset();
    }

    function videoFrame(h, p) {
        bytes += p.length;
        if (waitKey && !(h.flags & F_KEY)) { return; }
        if (!mux) { mux = new Mp4Mux.Muxer(); }
        var s = mux.sample(p, h.width, h.height);
        if (!s) { return; }
        if (s.init) {
            if (!ms) { openSource(mux.codec()); }
            pending.push(s.init);
        }
        waitKey = false;
        /* stamped by arrival, on a clock that runs slower than real time
         * while frames are queued: the TV then plays them a little faster by
         * itself and the queue drains (its playbackRate and seeks stall it) */
        var now = performance.now();
        if (!t0) { t0 = now; tPrev = now; }
        var gap = Math.min(250, Math.max(0, now - tPrev)), lag = queued();
        tPrev = now;
        vClock += gap * (lag > tune.fast ? tune.k2 : lag > tune.ok ? tune.k1 : 1);
        var dts = Math.round(vClock * 90);           /* 90 kHz */
        if (dts <= lastDts) { dts = lastDts + 1; }
        /* a long duration on purpose: frames are stamped with their arrival
         * time, and a player that sees a gap of more than twice the last
         * frame's duration drops everything up to the next keyframe (a 2018
         * TV kept one frame in thirty). The next frame's time ends it anyway. */
        var dur = 4500;
        lastDts = dts;
        pending.push(mux.fragment(s, dts, dur));
        frames++;
        dbg.frames++;
        lastFrame = Date.now();
        feed();
        if (home.className !== 'hidden') { showHome(false); }
    }

    function openSource(codec) {
        ms = new MediaSource();
        video.src = URL.createObjectURL(ms);
        ms.addEventListener('sourceopen', function () {
            var type = 'video/mp4; codecs="' + codec + '"';
            if (!MediaSource.isTypeSupported(type)) { type = 'video/mp4; codecs="avc1.640028"'; }
            try { sb = ms.addSourceBuffer(type); } catch (e) { setStatus('This TV cannot play the stream', String(e)); return; }
            try { sb.mode = 'segments'; } catch (e) { }
            try { ms.duration = Infinity; } catch (e) { }   /* live: some engines buffer less */
            sb.addEventListener('updateend', function () { dbg.appendMs += performance.now() - appendT0; feed(); });
            feed();
        });
    }

    var lastTrim = 0, appendT0 = 0;
    function feed() {
        if (!sb || sb.updating || pending.length === 0) { return; }
        /* everything waiting in one append: a slow append never builds a queue */
        var total = 0, i, all, off = 0;
        for (i = 0; i < pending.length; i++) { total += pending[i].length; }
        all = new Uint8Array(total);
        for (i = 0; i < pending.length; i++) { all.set(pending[i], off); off += pending[i].length; }
        pending = [];
        dbg.appends++; dbg.appendBytes += total; appendT0 = performance.now();
        try { sb.appendBuffer(all); } catch (e) {
            if (e.name === 'QuotaExceededError') { trim(true); }
            return;
        }
        if (video.paused) { var pr = video.play(); if (pr && pr.catch) { pr.catch(function () { }); } }
    }

    /* keep the queue short: jump to the newest picture when it lags, and
     * drop played video from the buffer */
    function trim(force) {
        if (!sb || sb.updating || !video.buffered.length) { return; }
        var end = video.buffered.end(video.buffered.length - 1);
        var start = video.buffered.start(0);
        if (force || video.currentTime - start > 10) {
            try { sb.remove(start, Math.max(start, video.currentTime - 2)); } catch (e) { }
        }
    }
    var lastJump = 0;
    /* seconds of video queued ahead of what is on screen */
    function queued() {
        if (!video.buffered.length) { return 0; }
        return video.buffered.end(video.buffered.length - 1) - 0.05 - video.currentTime;   /* the last frame's 50 ms is not a queue */
    }
    setInterval(function () {
        if (!sb || !video.buffered.length) { return; }
        var end = video.buffered.end(video.buffered.length - 1);
        /* stuck at a hole (frames that came too late or were lost): over it */
        for (var i = 0; i + 1 < video.buffered.length; i++) {
            if (video.currentTime >= video.buffered.end(i) - 0.06 && video.currentTime < video.buffered.start(i + 1)) {
                video.currentTime = video.buffered.start(i + 1) + 0.01;
                return;
            }
        }
        var lag = end - 0.05 - video.currentTime;   /* the last frame's 50 ms is not a queue */
        if (lag > tune.jump && Date.now() - lastJump > 3000) {
            lastJump = Date.now();
            video.currentTime = end - 0.05 - tune.ok;   /* far behind (a stall): once, then let it settle */
        }
        if (Date.now() - lastTrim > 5000) { lastTrim = Date.now(); trim(false); }
    }, 200);

    /* ---- audio: Web Audio, a short cushion ---- */
    var actx = null, aNext = 0;
    function audioReset() { aNext = 0; }
    function audio(p) {
        if (!actx) {
            var AC = window.AudioContext || window.webkitAudioContext;
            if (!AC) { return; }
            try { actx = new AC(); } catch (e) { return; }
        }
        var n = p.length >> 2;
        if (n === 0) { return; }
        var buf = actx.createBuffer(2, n, 48000);
        var l = buf.getChannelData(0), r = buf.getChannelData(1);
        var dv = new DataView(p.buffer, p.byteOffset, n * 4);
        for (var i = 0; i < n; i++) { l[i] = dv.getInt16(i * 4, true) / 32768; r[i] = dv.getInt16(i * 4 + 2, true) / 32768; }
        var now = actx.currentTime;
        if (aNext < now) { aNext = now + AUDIO_CUSHION; }            /* ran dry: build the cushion again */
        if (aNext - now > AUDIO_MAX) { return; }                       /* too far behind the picture: skip */
        var src = actx.createBufferSource();
        src.buffer = buf;
        src.connect(actx.destination);
        src.start(aNext);
        aNext += n / 48000;
    }

    /* ---- stats (Info or the blue button) ---- */
    setInterval(function () {
        var dt = (Date.now() - statT) / 1000;
        statT = Date.now();
        var fps = frames / dt, mbps = (bytes - lastBytes) * 8 / dt / 1e6;
        frames = 0; lastBytes = bytes;
        if (statsOn) {
            var lag = video.buffered.length ? video.buffered.end(video.buffered.length - 1) - video.currentTime : 0;
            statsEl.textContent = fps.toFixed(1) + ' fps  ' + mbps.toFixed(1) + ' Mbps  queue ' + Math.round(lag * 1000) + ' ms' +
                (mux ? '  ' + mux.width + 'x' + mux.height : '');
        }
    }, 1000);

    /* ---- start ---- */
    if (typed) { connect(typed); }
    else { setStatus('Type the Switch\'s address', 'Number keys; the red button or the arrow types a dot.'); }
})();
