/* A stand-in console for testing the TV app without a Switch: serves a
 * recorded stream (.sft) on the WebSocket port, paced at 60 fps, looped.
 * No packages needed.  node fake-console.js recording.sft [port] */
'use strict';
const fs = require('fs'), net = require('net'), crypto = require('crypto');
const file = process.argv[2], port = +(process.argv[3] || 9952);
const b = fs.readFileSync(file);
const pkts = [];
for (let off = 0; off + 32 <= b.length; ) {
    const len = b.readUInt32LE(off + 20);
    pkts.push({ flags: b.readUInt16LE(off + 6), buf: b.subarray(off, off + 32 + len) });
    off += 32 + len;
}
let firstKey = pkts.findIndex(p => (p.flags & 6) === 6);
console.log(`${pkts.length} packets, first keyframe at ${firstKey}; listening on ${port}`);

function frame(payload) {
    const n = payload.length;
    let h;
    if (n < 126) { h = Buffer.from([0x82, n]); }
    else if (n < 65536) { h = Buffer.alloc(4); h[0] = 0x82; h[1] = 126; h.writeUInt16BE(n, 2); }
    else { h = Buffer.alloc(10); h[0] = 0x82; h[1] = 127; h.writeBigUInt64BE(BigInt(n), 2); }
    return Buffer.concat([h, payload]);
}

net.createServer(c => {
    let req = '';
    c.on('data', function onReq(d) {
        req += d.toString('latin1');
        if (!req.includes('\r\n\r\n')) { return; }
        c.removeListener('data', onReq);
        const key = /Sec-WebSocket-Key:\s*(\S+)/i.exec(req)[1];
        const acc = crypto.createHash('sha1').update(key + '258EAFA5-E914-47DA-95CA-C5AB0DC85B11').digest('base64');
        c.write(`HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: ${acc}\r\n\r\n`);
        console.log('viewer connected', c.remoteAddress);
        let i = firstKey;
        let skipped = 0;
        const t = setInterval(() => {
            /* the network is full (the real console waits for each send and
             * lowers the bitrate): skip ahead to the next keyframe */
            if (c.writableLength > 256 * 1024) {
                do { i = i + 1 < pkts.length ? i + 1 : firstKey; } while ((pkts[i].flags & 6) !== 6);
                if (++skipped % 30 === 1) { console.log(`network full (${c.writableLength} B queued) - skipping to a keyframe (${skipped})`); }
                return;
            }
            /* everything up to and including the next picture (its sound goes first) */
            for (;;) {
                const p = pkts[i];
                i = i + 1 < pkts.length ? i + 1 : firstKey;
                c.write(frame(p.buf));
                if (p.flags & 2) { break; }
            }
        }, 1000 / 60);
        c.on('close', () => { clearInterval(t); console.log('viewer left'); });
        c.on('error', () => clearInterval(t));
    });
}).listen(port);
