/* Switch Frame Tap TV receiver - H.264 Annex B access units to fragmented MP4
 * for Media Source Extensions. One video track, one sample per fragment, so
 * each frame can be played as soon as it arrives. ES5 on purpose: the 2018
 * TVs' web engine is old. */
var Mp4Mux = (function () {
    'use strict';

    var TIMESCALE = 90000;

    function u32(v) { return [(v >>> 24) & 255, (v >>> 16) & 255, (v >>> 8) & 255, v & 255]; }
    function u16(v) { return [(v >>> 8) & 255, v & 255]; }

    /* a box from its type and parts (arrays of bytes or Uint8Arrays) */
    function box(type) {
        var parts = Array.prototype.slice.call(arguments, 1), len = 8, i, out, off = 8;
        for (i = 0; i < parts.length; i++) { len += parts[i].length; }
        out = new Uint8Array(len);
        out.set(u32(len), 0);
        out.set([type.charCodeAt(0), type.charCodeAt(1), type.charCodeAt(2), type.charCodeAt(3)], 4);
        for (i = 0; i < parts.length; i++) { out.set(parts[i], off); off += parts[i].length; }
        return out;
    }
    function full(type, version, flags) {
        var rest = Array.prototype.slice.call(arguments, 3);
        return box.apply(null, [type, [version, (flags >>> 16) & 255, (flags >>> 8) & 255, flags & 255]].concat(rest));
    }
    function zeros(n) { return new Uint8Array(n); }

    /* the NAL units of an Annex B access unit */
    function nals(au) {
        var out = [], i = 0, n = au.length, start = -1;
        while (i + 3 <= n) {
            if (au[i] === 0 && au[i + 1] === 0 && (au[i + 2] === 1 || (au[i + 2] === 0 && i + 3 < n && au[i + 3] === 1))) {
                var sc = au[i + 2] === 1 ? 3 : 4;
                if (start >= 0) { out.push(au.subarray(start, i)); }
                i += sc;
                start = i;
            } else {
                i++;
            }
        }
        if (start >= 0 && start < n) { out.push(au.subarray(start, n)); }
        return out;
    }

    function hex2(v) { return (v < 16 ? '0' : '') + v.toString(16); }

    function Muxer() {
        this.sps = null;
        this.pps = null;
        this.seq = 1;
        this.width = 0;
        this.height = 0;
    }

    /* the codec string for MediaSource.isTypeSupported / addSourceBuffer */
    Muxer.prototype.codec = function () {
        return 'avc1.' + hex2(this.sps[1]) + hex2(this.sps[2]) + hex2(this.sps[3]);
    };

    /* one access unit in: returns { init: Uint8Array or null (a new SPS/PPS),
     * key: bool, data: AVCC sample } - or null when there is nothing to play */
    Muxer.prototype.sample = function (au, width, height) {
        var list = nals(au), i, t, total = 0, key = false, init = null, newSps = null, newPps = null, keep = [];
        for (i = 0; i < list.length; i++) {
            t = list[i][0] & 31;
            if (t === 7) { newSps = list[i]; continue; }
            if (t === 8) { newPps = list[i]; continue; }
            if (t === 9) { continue; }              /* access unit delimiter */
            if (t === 5) { key = true; }
            keep.push(list[i]);
        }
        if (newSps && newPps && (!this.sps || !same(newSps, this.sps) || !same(newPps, this.pps) ||
                                 width !== this.width || height !== this.height)) {
            this.sps = new Uint8Array(newSps);
            this.pps = new Uint8Array(newPps);
            this.width = width;
            this.height = height;
            init = this.initSegment();
        }
        if (!this.sps || keep.length === 0) { return null; }
        for (i = 0; i < keep.length; i++) { total += 4 + keep[i].length; }
        var data = new Uint8Array(total), off = 0;
        for (i = 0; i < keep.length; i++) {
            data.set(u32(keep[i].length), off);
            data.set(keep[i], off + 4);
            off += 4 + keep[i].length;
        }
        return { init: init, key: key, data: data };
    };

    function same(a, b) {
        if (a.length !== b.length) { return false; }
        for (var i = 0; i < a.length; i++) { if (a[i] !== b[i]) { return false; } }
        return true;
    }

    Muxer.prototype.initSegment = function () {
        var w = this.width, h = this.height, sps = this.sps, pps = this.pps;
        var ftyp = box('ftyp', [105, 115, 111, 109], u32(512), [105, 115, 111, 109, 105, 115, 111, 50, 97, 118, 99, 49, 109, 112, 52, 49]);
        var matrix = [0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 64, 0, 0, 0];   /* 9 x 32 bits: identity */
        var mvhd = full('mvhd', 0, 0, u32(0), u32(0), u32(TIMESCALE), u32(0), u32(0x00010000), u16(0x0100), zeros(10),
                        matrix, zeros(24), u32(2));
        var tkhd = full('tkhd', 0, 7, u32(0), u32(0), u32(1), u32(0), u32(0), zeros(8), u16(0), u16(0), u16(0), u16(0),
                        matrix, u32(w << 16), u32(h << 16));
        var mdhd = full('mdhd', 0, 0, u32(0), u32(0), u32(TIMESCALE), u32(0), u16(0x55c4), u16(0));
        var hdlr = full('hdlr', 0, 0, u32(0), [118, 105, 100, 101], zeros(12), [86, 105, 100, 101, 111, 0]);
        var vmhd = full('vmhd', 0, 1, zeros(8));
        var dref = full('dref', 0, 0, u32(1), full('url ', 0, 1));
        var dinf = box('dinf', dref);
        var avcC = box('avcC', [1, sps[1], sps[2], sps[3], 0xff, 0xe1], u16(sps.length), sps, [1], u16(pps.length), pps);
        var avc1 = box('avc1', zeros(6), u16(1), zeros(16), u16(w), u16(h), u32(0x00480000), u32(0x00480000), u32(0), u16(1),
                       zeros(32), u16(0x0018), u16(0xffff), avcC);
        var stsd = full('stsd', 0, 0, u32(1), avc1);
        var stbl = box('stbl', stsd, full('stts', 0, 0, u32(0)), full('stsc', 0, 0, u32(0)),
                       full('stsz', 0, 0, u32(0), u32(0)), full('stco', 0, 0, u32(0)));
        var minf = box('minf', vmhd, dinf, stbl);
        var mdia = box('mdia', mdhd, hdlr, minf);
        var trak = box('trak', tkhd, mdia);
        var trex = full('trex', 0, 0, u32(1), u32(1), u32(0), u32(0), u32(0x00010000));
        var mvex = box('mvex', trex);
        var moov = box('moov', mvhd, trak, mvex);
        var out = new Uint8Array(ftyp.length + moov.length);
        out.set(ftyp, 0);
        out.set(moov, ftyp.length);
        return out;
    };

    /* one fragment: decode time and duration in 90 kHz ticks */
    Muxer.prototype.fragment = function (s, dts, duration) {
        var flags = s.key ? 0x02000000 : 0x01010000;   /* sync sample / depends on others, non-sync */
        var hi = Math.floor(dts / 4294967296), lo = dts >>> 0;
        var trunLen = 12 + 4 + 4 + 4 + 4 + 4;          /* full box + count + offset + duration, size, flags */
        var tfhd = full('tfhd', 0, 0x020000, u32(1));
        var tfdt = full('tfdt', 1, 0, u32(hi), u32(lo));
        var moofLen = 8 + 16 + 8 + tfhd.length + tfdt.length + trunLen;
        var trun = full('trun', 0, 0x000701, u32(1), u32(moofLen + 8), u32(duration), u32(s.data.length), u32(flags));
        var traf = box('traf', tfhd, tfdt, trun);
        var moof = box('moof', full('mfhd', 0, 0, u32(this.seq++)), traf);
        var mdat = box('mdat', s.data);
        var out = new Uint8Array(moof.length + mdat.length);
        out.set(moof, 0);
        out.set(mdat, moof.length);
        return out;
    };

    return { Muxer: Muxer, TIMESCALE: TIMESCALE, nals: nals };
})();
