/*
 * v0.7 network transport - see applet_mitm_net.hpp. Socket setup after
 * SysDVR's sysmodule (GPL-2.0, sysmodule/source/net/sockets.c).
 */
#include "applet_mitm_net.hpp"
#include "applet_mitm_sm.hpp"
#include "applet_mitm_log.hpp"
#include "applet_mitm_nv.hpp"
#include "applet_mitm_vpad.hpp"
/* the umbrella <switch.h> wraps libnx in extern "C"; the single headers do not */
extern "C" {
#include <switch/services/bsd.h>
#include <switch/services/nifm.h>
#include <switch/crypto/sha1.h>
}
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <poll.h>
#include <fcntl.h>

namespace ams::mitm::applet {

    constinit bool g_net_armed = false;
    constinit std::atomic<bool> g_tx_net{false};
    constinit std::atomic<bool> g_net_wired{false};

    namespace {

        constexpr u16 NetPort = 9950;            /* the stream (TCP) */
        constexpr u16 BeaconPort = 9951;         /* "here I am" (UDP broadcast) */
        /* v0.7.27: the same stream as WebSocket binary messages, for viewers
         * that can only open those (the Samsung TV app: Tizen web apps have no
         * plain TCP). The plain port is unchanged. */
        constexpr u16 WsPort = 9952;

        /* SysDVR's sizes: a 16 KB TCP send buffer that may grow to 200 KB.
         * Kept at 200: a larger max grows the static socket tmem for every
         * user (USB included), and system memory is tight. */
        constexpr u32 TcpTx = 16 * 1024, TcpTxMax = 200 * 1024, TcpRx = 8 * 1024;
        constexpr u32 UdpTx = 8 * 1024, UdpRx = 4 * 1024, Efficiency = 2;
        constexpr size_t TmemSize = ((TcpTxMax + TcpRx + UdpTx + UdpRx + 0xFFF) & ~size_t(0xFFF)) * Efficiency;
        alignas(0x1000) constinit u8 g_tmem[TmemSize] = {};

        constinit std::atomic<int> g_client{-1};
        constinit std::atomic<bool> g_client_ws{false};   /* v0.7.27: the client speaks WebSocket */
        constinit std::atomic<u32> g_ip{0};
        constinit u32 g_client_ip = 0;

        /* the sender: one outstanding payload, as on USB */
        constinit os::SdkMutex g_tx_lock;
        constinit os::SdkConditionVariable g_tx_cv;
        constinit const u8 *g_tx_buf = nullptr;
        constinit size_t g_tx_len = 0, g_tx_done = 0;
        constinit bool g_tx_busy = false, g_tx_ok = true;

        constinit std::atomic<u64> s_bytes{0};
        constinit std::atomic<u64> s_busy_ns{0};     /* time spent inside sends */
        constinit u64 s_busy_seen = 0, s_busy_t0 = 0;
        constinit std::atomic<u32> s_clients{0}, s_send_fail{0};

        alignas(os::ThreadStackAlignment) constinit u8 g_net_stack[16_KB];
        alignas(os::ThreadStackAlignment) constinit u8 g_send_stack[16_KB];
        constinit os::ThreadType g_net_thread, g_send_thread;

        void IpString(u32 ip, char *out, size_t cap) {
            const u8 *b = reinterpret_cast<const u8 *>(&ip);   /* network order */
            std::snprintf(out, cap, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
        }

        bool SendRaw(int s, const u8 *p, size_t len) {
            while (len > 0) {
                const size_t chunk = len > 0x40000 ? 0x40000 : len;
                const ssize_t n = bsdSend(s, p, chunk, 0);
                if (n <= 0) { return false; }
                p += n; len -= static_cast<size_t>(n);
                s_bytes += static_cast<u64>(n);
            }
            return true;
        }

        /* v0.7.27 (#112, #159): pauses of about a second on Wi-Fi with nothing
         * here busy. What TCP was doing is asked only after a send that took
         * SlowSendNs, so a stream that runs well never makes the extra call:
         * retransmits up and a small window = packets lost on the air;
         * neither = the PC's window was full or the Wi-Fi held them. */
        constexpr u64 SlowSendNs = 300'000'000;
        struct SlowSend { u64 at_ns; u32 ms, bytes; s32 rc; u32 rexmit, cwnd, peer_wnd, mss, rtt_us, rto_us; };
        constinit os::SdkMutex g_slow_lock;
        constinit SlowSend g_slow[8] = {};
        constinit u32 g_slow_n = 0;

        void NoteSend(int s, u64 t0, size_t len) {
            const u64 now = armTicksToNs(armGetSystemTick());
            if (now - t0 < SlowSendNs) { return; }
            SlowSend e = {};
            e.at_ns = now; e.ms = static_cast<u32>((now - t0) / 1'000'000); e.bytes = static_cast<u32>(len);
            tcp_info ti = {};
            socklen_t tl = sizeof(ti);
            e.rc = bsdGetSockOpt(s, IPPROTO_TCP, TCP_INFO, &ti, &tl) == 0 ? 0 : g_bsdErrno;
            e.rexmit = ti.tcpi_snd_rexmitpack; e.cwnd = ti.tcpi_snd_cwnd; e.peer_wnd = ti.tcpi_snd_wnd;
            e.mss = ti.tcpi_snd_mss; e.rtt_us = ti.tcpi_rtt; e.rto_us = ti.tcpi_rto;
            std::scoped_lock lk(g_slow_lock);
            if (g_slow_n < std::size(g_slow)) { g_slow[g_slow_n] = e; }
            ++g_slow_n;
        }

        /* the whole connection, when it or a stream ends (#112: gaps of 60-170 ms
         * on Wi-Fi are too short to hold a send back, so NoteSend misses them) */
        void LogTcp(const char *who, int s) {
            tcp_info ti = {};
            socklen_t tl = sizeof(ti);
            if (s < 0 || bsdGetSockOpt(s, IPPROTO_TCP, TCP_INFO, &ti, &tl) != 0) { return; }
            LogLine("%s: TCP - %u packets sent again on this connection, round trip %u us (varies %u us), window %u B (the PC's %u B)", who,
                    ti.tcpi_snd_rexmitpack, ti.tcpi_rtt, ti.tcpi_rttvar, ti.tcpi_snd_cwnd, ti.tcpi_snd_wnd);
        }

        /* all of len, or false (the client is gone). v0.7.27: to a WebSocket
         * client each send is one binary message (the receiver joins them
         * back into the byte stream). */
        bool SendAll(int s, const u8 *p, size_t len) {
            if (g_client_ws.load(std::memory_order_relaxed)) {
                u8 h[10];
                size_t hn = 2;
                h[0] = 0x82;                                   /* FIN, binary */
                if (len < 126) { h[1] = static_cast<u8>(len); }
                else if (len < 65536) { h[1] = 126; h[2] = static_cast<u8>(len >> 8); h[3] = static_cast<u8>(len); hn = 4; }
                else { h[1] = 127; for (int k = 0; k < 8; ++k) { h[2 + k] = static_cast<u8>(static_cast<u64>(len) >> (56 - 8 * k)); } hn = 10; }
                if (!SendRaw(s, h, hn)) { return false; }
            }
            return SendRaw(s, p, len);
        }

        int Listen(u16 port);

        /* v0.7.27: the WebSocket handshake (RFC 6455) - read the request for
         * up to 2 s, answer 101 with Sec-WebSocket-Accept. false: not one */
        bool WsHandshake(int c) {
            char req[1024];
            size_t have = 0;
            for (u32 waited = 0; waited < 2000 && have < sizeof(req) - 1; ) {
                pollfd pf = { c, POLLIN, 0 };
                const int pr = bsdPoll(&pf, 1, 100);
                if (pr < 0) { return false; }
                if (pr == 0) { waited += 100; continue; }
                const ssize_t n = bsdRecv(c, req + have, sizeof(req) - 1 - have, 0);
                if (n <= 0) { return false; }
                have += static_cast<size_t>(n);
                req[have] = 0;
                if (std::strstr(req, "\r\n\r\n") != nullptr) { break; }
            }
            req[have] = 0;
            const char *k = std::strstr(req, "Sec-WebSocket-Key:");
            if (k == nullptr) { k = std::strstr(req, "sec-websocket-key:"); }
            if (k == nullptr || std::strstr(req, "\r\n\r\n") == nullptr) { return false; }
            k += 18;
            while (*k == ' ') { ++k; }
            char key[100];
            size_t kn = 0;
            while (k[kn] != 0 && k[kn] != '\r' && kn < 60) { key[kn] = k[kn]; ++kn; }
            static constexpr char Guid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
            std::memcpy(key + kn, Guid, sizeof(Guid) - 1);
            u8 dig[20];
            sha1CalculateHash(dig, key, kn + sizeof(Guid) - 1);
            static constexpr char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
            char acc[32];
            size_t an = 0;
            for (size_t i = 0; i < 20; i += 3) {
                const u32 v = static_cast<u32>(dig[i]) << 16 | (i + 1 < 20 ? static_cast<u32>(dig[i + 1]) << 8 : 0) | (i + 2 < 20 ? dig[i + 2] : 0);
                acc[an++] = B64[(v >> 18) & 63];
                acc[an++] = B64[(v >> 12) & 63];
                acc[an++] = i + 1 < 20 ? B64[(v >> 6) & 63] : '=';
                acc[an++] = i + 2 < 20 ? B64[v & 63] : '=';
            }
            acc[an] = 0;
            char resp[200];
            const int rn = std::snprintf(resp, sizeof(resp),
                "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: %s\r\n\r\n", acc);
            return SendRaw(c, reinterpret_cast<const u8 *>(resp), static_cast<size_t>(rn));
        }

        /* v0.7.27: a WebSocket client's frames (masked, RFC 6455) to the
         * viewer bytes they carry, appended to out. Returns the bytes of in
         * used; *closed when it sent a close. */
        size_t WsUnframe(u8 *in, size_t n, u8 *out, size_t *out_n, size_t out_cap, bool *closed) {
            size_t used = 0;
            while (n - used >= 2) {
                const u8 *f = in + used;
                const u8 op = f[0] & 0x0F;
                const bool masked = (f[1] & 0x80) != 0;
                u64 len = f[1] & 0x7F;
                size_t hn = 2;
                if (len == 126) { if (n - used < 4) { break; } len = static_cast<u64>(f[2]) << 8 | f[3]; hn = 4; }
                else if (len == 127) { if (n - used < 10) { break; } len = 0; for (int k = 0; k < 8; ++k) { len = len << 8 | f[2 + k]; } hn = 10; }
                const size_t mn = masked ? 4 : 0;
                if (len > 4096) { *closed = true; return n; }   /* a viewer sends small messages */
                if (n - used < hn + mn + len) { break; }
                const u8 *mask = f + hn;
                const u8 *pl = f + hn + mn;
                if (op == 8) { *closed = true; return n; }
                if (op == 0 || op == 1 || op == 2) {
                    for (u64 i = 0; i < len && *out_n < out_cap; ++i) { out[(*out_n)++] = masked ? static_cast<u8>(pl[i] ^ mask[i & 3]) : pl[i]; }
                }
                used += hn + mn + static_cast<size_t>(len);
            }
            return used;
        }

        void SendThread(void *) {
            /* v0.7.27 (#159): like the stream's thread - core 3 busy held sends back */
            if (g_stream_any_core) { os::SetThreadCoreMask(os::GetCurrentThread(), 3, 0xF); }
            for (;;) {
                const u8 *buf; size_t len;
                {
                    std::scoped_lock lk(g_tx_lock);
                    while (g_tx_buf == nullptr) { g_tx_cv.Wait(g_tx_lock); }
                    buf = g_tx_buf; len = g_tx_len;
                }
                const int s = g_client.load();
                const u64 t0 = armTicksToNs(armGetSystemTick());
                const bool ok = s >= 0 && SendAll(s, buf, len);
                s_busy_ns += armTicksToNs(armGetSystemTick()) - t0;
                if (ok) { NoteSend(s, t0, len); }
                {
                    std::scoped_lock lk(g_tx_lock);
                    g_tx_ok = ok;
                    g_tx_done = ok ? len : 0;
                    g_tx_buf = nullptr;
                    g_tx_busy = false;
                    g_tx_cv.Broadcast();
                }
            }
        }

        int Listen(u16 port) {
            const int s = bsdSocket(AF_INET, SOCK_STREAM, 0);
            if (s < 0) { return -1; }
            const int one = 1;
            bsdSetSockOpt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
            sockaddr_in a = {};
            a.sin_family = AF_INET;
            a.sin_addr.s_addr = INADDR_ANY;
            a.sin_port = htons(port);
            if (bsdBind(s, reinterpret_cast<sockaddr *>(&a), sizeof(a)) < 0 || bsdListen(s, 1) < 0) {
                LogLine("net: cannot listen on %u (errno %d)", port, g_bsdErrno);
                bsdClose(s);
                return -1;
            }
            return s;
        }

        /* Run AN: the viewer never heard the 255.255.255.255 beacon on a
         * Wi-Fi LAN (many access points filter broadcasts between wireless
         * clients). Also the subnet's own broadcast address; the viewer
         * additionally scans the subnet and remembers the last address. */
        void Beacon(int u, u32 ip, u32 mask) {
            static u32 logged = 0;
            char ips[20], msg[96];
            IpString(ip, ips, sizeof(ips));
            const int n = std::snprintf(msg, sizeof(msg), "SFTAP1 %s %u Switch Frame Tap", ips, NetPort);
            const u32 dests[2] = { 0xFFFFFFFFu, mask ? ((ip & mask) | ~mask) : 0 };
            for (u32 k = 0; k < 2; ++k) {
                if (dests[k] == 0) { continue; }
                sockaddr_in a = {};
                a.sin_family = AF_INET;
                a.sin_port = htons(BeaconPort);
                a.sin_addr.s_addr = dests[k];
                const ssize_t r = bsdSendTo(u, msg, static_cast<size_t>(n), 0, reinterpret_cast<sockaddr *>(&a), sizeof(a));
                if (logged < 4) {
                    char ds[20];
                    IpString(dests[k], ds, sizeof(ds));
                    LogLine("net: beacon to %s -> %d (errno %d)", ds, static_cast<int>(r), r < 0 ? g_bsdErrno : 0);
                    ++logged;
                }
            }
        }

        void NetThread(void *) {
            /* wait for a network: nifm reports an IP once the console is online */
            ::Result rc = 0;
            {
            SmUse sm_net;   /* v0.7.10: sm only for these two (this thread never returns) */
            rc = nifmInitialize(NifmServiceType_User);
            if (R_FAILED(rc)) { LogLine("net: nifmInitialize rc=0x%x - no network transport", rc); return; }
            const BsdInitConfig cfg = {
                .version = 1,
                .tmem_buffer = g_tmem, .tmem_buffer_size = TmemSize,
                .tcp_tx_buf_size = TcpTx, .tcp_rx_buf_size = TcpRx,
                .tcp_tx_buf_max_size = TcpTxMax, .tcp_rx_buf_max_size = 0,
                .udp_tx_buf_size = UdpTx, .udp_rx_buf_size = UdpRx,
                .sb_efficiency = Efficiency,
            };
            rc = bsdInitialize(&cfg, 3, BsdServiceType_User);
            }
            LogLine("net: bsd:u with %zu KB of transfer memory rc=0x%x", TmemSize / 1024, rc);
            if (R_FAILED(rc)) { return; }

            int ls = -1, us = -1, ws = -1;
            u32 last_ip = 0;
            u32 tick = 0;
            /* v0.7.20: what the viewer sent, a message possibly cut in two */
            u8 got[96];
            size_t have = 0;
            u8 wraw[256];                  /* v0.7.27: WebSocket frames not unpacked yet */
            size_t wraw_n = 0;
            u32 ip = 0, mask = 0;
            u64 nifm_at_ns = 0;            /* when nifm was asked last */
            for (;; ++tick) {
                VPadTick();
                /* v0.7.27 (#112): with a viewer connected nifm is asked every 5 s,
                 * not on every pass - that was 4 times a second, and once for each
                 * controller message, next to the stream's own sends. A lost
                 * network ends the connection by itself; then it is asked again
                 * at once. */
                const u64 pass_ns = armTicksToNs(armGetSystemTick());
                if (g_client.load() < 0 || ip == 0 || pass_ns - nifm_at_ns >= UINT64_C(5000000000)) {
                nifm_at_ns = pass_ns;
                u32 gw = 0, dns1 = 0, dns2 = 0;
                ip = 0; mask = 0;
                if (R_FAILED(nifmGetCurrentIpConfigInfo(&ip, &mask, &gw, &dns1, &dns2))) {
                    mask = 0;
                    if (R_FAILED(nifmGetCurrentIpAddress(&ip))) { ip = 0; }
                }
                g_ip = ip;
                if (ip != 0) {
                    NifmInternetConnectionType ctype = NifmInternetConnectionType_WiFi;
                    u32 bars = 0;
                    NifmInternetConnectionStatus cstat = NifmInternetConnectionStatus_ConnectingUnknown1;
                    const bool wired = R_SUCCEEDED(nifmGetInternetConnectionStatus(&ctype, &bars, &cstat))
                                       && ctype == NifmInternetConnectionType_Ethernet;
                    const bool was = g_net_wired.load(std::memory_order_relaxed);
                    g_net_wired.store(wired, std::memory_order_relaxed);
                    if (wired != was || ip != last_ip) {
                        LogLine("net: link is %s", wired ? "Ethernet (wired)" : "Wi-Fi");
                    }
                } else {
                    g_net_wired.store(false, std::memory_order_relaxed);
                }
                }
                if (ip != last_ip) {
                    char s[20];
                    IpString(ip, s, sizeof(s));
                    LogLine("net: %s%s", ip ? "online at " : "offline", ip ? s : "");
                    /* a new address (or a wake from sleep): new sockets */
                    if (ls >= 0) { bsdClose(ls); ls = -1; }
                    if (ws >= 0) { bsdClose(ws); ws = -1; }
                    if (us >= 0) { bsdClose(us); us = -1; }
                    last_ip = ip;
                }
                if (ip == 0) { os::SleepThread(TimeSpan::FromMilliSeconds(1000)); continue; }
                if (ls < 0) {
                    ls = Listen(NetPort);
                    if (ls < 0) { os::SleepThread(TimeSpan::FromMilliSeconds(1000)); continue; }
                    LogLine("net: listening on TCP %u, beacon on UDP %u", NetPort, BeaconPort);
                }
                if (ws < 0) {
                    ws = Listen(WsPort);
                    if (ws >= 0) { LogLine("net: WebSocket viewers on TCP %u", WsPort); }
                }
                if (us < 0) {
                    us = bsdSocket(AF_INET, SOCK_DGRAM, 0);
                    const int one = 1;
                    if (us >= 0) { bsdSetSockOpt(us, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one)); }
                }
                if (const int c = g_client.load(); c >= 0) {
                    /* one viewer at a time (applet_mitm_viewermsg.hpp); end of
                     * stream means it closed */
                    pollfd cp = { c, POLLIN, 0 };
                    if (bsdPoll(&cp, 1, 250) > 0 && (cp.revents & (POLLIN | POLLHUP | POLLERR))) {
                        if (g_client_ws.load(std::memory_order_relaxed)) {
                            const ssize_t n = bsdRecv(c, wraw + wraw_n, sizeof(wraw) - wraw_n, 0);
                            if (n <= 0) { NetDropClient("the viewer closed the connection"); have = 0; wraw_n = 0; continue; }
                            wraw_n += static_cast<size_t>(n);
                            bool closed = false;
                            const size_t used = WsUnframe(wraw, wraw_n, got, &have, sizeof(got), &closed);
                            if (closed || (used == 0 && wraw_n == sizeof(wraw))) { NetDropClient("the viewer closed the connection"); have = 0; wraw_n = 0; continue; }
                            std::memmove(wraw, wraw + used, wraw_n - used);
                            wraw_n -= used;
                        } else {
                        const ssize_t n = bsdRecv(c, got + have, sizeof(got) - have, 0);
                        if (n <= 0) { NetDropClient("the viewer closed the connection"); have = 0; continue; }
                        have += static_cast<size_t>(n);
                        }
                        namespace vm = sft::viewermsg;
                        size_t k = 0;
                        while (k < have) {
                            const vm::Msg m = vm::Next(got + k, have - k);
                            if (m.kind == vm::Kind::Partial) { break; }
                            switch (m.kind) {
                                /* v0.7.13: a keyframe, please - and this viewer can ask */
                                case vm::Kind::Key:
                                    g_viewer_can_ask.store(true, std::memory_order_relaxed);
                                    g_viewer_key_request.store(true, std::memory_order_relaxed);
                                    break;
                                /* v0.7.16: "SFTC" - it draws crops itself (header flags 32/64) */
                                case vm::Kind::Crop:   g_viewer_crop.store(true, std::memory_order_relaxed); break;
                                /* v0.7.17: "SFTD" - it records: the pictures cropped here, not in the viewer */
                                case vm::Kind::NoCrop: g_viewer_crop.store(false, std::memory_order_relaxed); break;
                                /* v0.7.18: "SFTL" / "SFTU" - one stream size while it records (#44) */
                                case vm::Kind::Lock:   ViewerLockSize(true); break;
                                case vm::Kind::Unlock: ViewerLockSize(false); break;
                                /* v0.7.20: its controller */
                                case vm::Kind::Pad:    VPadFromViewer(vm::ReadPad(got + k)); break;
                                /* v0.7.24: Report a problem */
                                case vm::Kind::Report: ViewerWantsReport(); break;
                                case vm::Kind::LiveLog: ViewerWantsLiveLog(true); break;
                                default: break;
                            }
                            k += m.len;
                        }
                        std::memmove(got, got + k, have - k);
                        have -= k;
                    }
                    continue;
                }
                have = 0;
                wraw_n = 0;
                if (us >= 0 && tick % 4 == 0) { Beacon(us, ip, mask); }
                pollfd pf[2] = { { ls, POLLIN, 0 }, { ws, POLLIN, 0 } };
                const int pr = bsdPoll(pf, ws >= 0 ? 2 : 1, 250);
                if (pr < 0) { bsdClose(ls); ls = -1; if (ws >= 0) { bsdClose(ws); ws = -1; } continue; }
                if (pr == 0) { continue; }
                const bool is_ws = !(pf[0].revents & POLLIN) && ws >= 0 && (pf[1].revents & POLLIN);
                int &lsock = is_ws ? ws : ls;
                sockaddr_in from = {};
                socklen_t fl = sizeof(from);
                const int c = bsdAccept(lsock, reinterpret_cast<sockaddr *>(&from), &fl);
                if (c < 0) {
                    /* after sleep, accept fails while poll says ready: start over */
                    LogLine("net: accept failed (errno %d) - new listener", g_bsdErrno);
                    bsdClose(lsock); lsock = -1;
                    continue;
                }
                if (is_ws && !WsHandshake(c)) {
                    LogLine("net: a WebSocket connection without a valid handshake - closed");
                    bsdClose(c);
                    continue;
                }
                g_client_ws.store(is_ws, std::memory_order_relaxed);
                ViewerWantsLiveLog(false);   /* until this one asks */
                const int one = 1, sndbuf = static_cast<int>(TcpTxMax);
                bsdSetSockOpt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
                bsdSetSockOpt(c, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
                /* v0.7.22 (#80): a viewer that vanished without closing (a
                 * phone that slept or left the Wi-Fi) blocked the send for as
                 * long as TCP retries - minutes: the stream never ended and
                 * with "Screen off while streaming" the screen stayed dark.
                 * 4 s without room in the send buffer ends it, as a closed
                 * viewer does (the viewers reconnect after 5 s without data). */
                const timeval send_timeout = { 4, 0 };
                bsdSetSockOpt(c, SOL_SOCKET, SO_SNDTIMEO, &send_timeout, sizeof(send_timeout));
                g_client_ip = from.sin_addr.s_addr;
                char s[20];
                IpString(g_client_ip, s, sizeof(s));
                ++s_clients;
                LogLine("net: viewer connected from %s (%s%s)", s,
                        g_net_wired.load(std::memory_order_relaxed) ? "wired" : "wifi", is_ws ? ", WebSocket" : "");
                /* Mid-join: one IDR now so the viewer is not stuck on P-frame
                 * garbage. Leave can_ask false until this viewer sends SFTK -
                 * otherwise Android / older PC viewers would only get keyframes
                 * every 240 frames on Wi-Fi. */
                g_viewer_can_ask.store(false, std::memory_order_relaxed);
                g_viewer_crop.store(false, std::memory_order_relaxed);   /* v0.7.16: until it sends SFTC */
                ViewerLockSize(false);                                    /* v0.7.18: a new viewer records only once it says so */
                g_viewer_key_request.store(true, std::memory_order_relaxed);
                LogLine("net: auto keyframe for new viewer");
                g_client = c;
            }
        }

    }

    void StartNet() {
        if (!g_net_armed) { return; }
        SFT_ABORT_UNLESS(os::CreateThread(&g_net_thread, NetThread, nullptr, g_net_stack, sizeof(g_net_stack), ThreadBasePriority()));
        os::SetThreadNamePointer(&g_net_thread, "applet-mitm.Net");
        os::StartThread(&g_net_thread);
        NoteThread(&g_net_thread);
        SFT_ABORT_UNLESS(os::CreateThread(&g_send_thread, SendThread, nullptr, g_send_stack, sizeof(g_send_stack), ThreadBasePriority()));
        os::SetThreadNamePointer(&g_send_thread, "applet-mitm.NetSend");
        os::StartThread(&g_send_thread);
        NoteThread(&g_send_thread);
    }

    bool NetClientPresent() { return g_net_armed && g_client.load() >= 0; }

    u32 NetIp() { return g_ip.load(); }

    bool NetSendBuffer(const void *buf, size_t len) {
        const int s = g_client.load();
        if (s < 0) { return false; }
        /* never interleave with a payload the sender is still writing */
        {
            std::scoped_lock lk(g_tx_lock);
            while (g_tx_busy) { g_tx_cv.Wait(g_tx_lock); }
        }
        const u64 t0 = armTicksToNs(armGetSystemTick());
        const bool ok = SendAll(s, static_cast<const u8 *>(buf), len);
        s_busy_ns += armTicksToNs(armGetSystemTick()) - t0;
        if (!ok) { ++s_send_fail; return false; }
        NoteSend(s, t0, len);
        return true;
    }

    bool NetPostAsync(const void *buf, size_t len) {
        if (g_client.load() < 0) { return false; }
        std::scoped_lock lk(g_tx_lock);
        while (g_tx_busy) { g_tx_cv.Wait(g_tx_lock); }
        g_tx_buf = static_cast<const u8 *>(buf);
        g_tx_len = len;
        g_tx_busy = true;
        g_tx_cv.Broadcast();
        return true;
    }

    bool NetWaitAsync(size_t *out_sent) {
        std::scoped_lock lk(g_tx_lock);
        while (g_tx_busy) { g_tx_cv.Wait(g_tx_lock); }
        if (out_sent) { *out_sent = g_tx_done; }
        if (!g_tx_ok) { ++s_send_fail; }
        return g_tx_ok;
    }

    void NetDropClient(const char *why) {
        {
            std::scoped_lock lk(g_tx_lock);
            while (g_tx_busy) { g_tx_cv.Wait(g_tx_lock); }
        }
        const int s = g_client.exchange(-1);
        if (s >= 0) {
            LogTcp("net", s);
            bsdClose(s);
            LogLine("net: viewer disconnected (%s)", why);
            VPadRelease("the network viewer left");   /* v0.7.20 */
        }
    }

    u32 NetBusyPercent() {
        const u64 now = armTicksToNs(armGetSystemTick()), busy = s_busy_ns.load();
        const u64 dt = now - s_busy_t0, db = busy - s_busy_seen;
        s_busy_t0 = now;
        s_busy_seen = busy;
        return dt ? static_cast<u32>(db * 100 / dt > 100 ? 100 : db * 100 / dt) : 0;
    }

    void NetLogStats(const char *who) {
        LogLine("   %s: network - %llu MB sent, %u viewers connected this boot, %u send failures", who,
                static_cast<unsigned long long>(s_bytes.load() / (1024 * 1024)), s_clients.load(), s_send_fail.load());
        LogTcp("   nvstream", g_client.load());
        SlowSend sl[std::size(g_slow)];
        u32 n;
        {
            std::scoped_lock lk(g_slow_lock);
            std::memcpy(sl, g_slow, sizeof(sl));
            n = g_slow_n;
            g_slow_n = 0;
        }
        if (n == 0) { return; }
        LogLine("   %s: %u send(s) of 300 ms or more; TCP after each (the first %u):", who, n, static_cast<u32>(std::min<size_t>(n, std::size(sl))));
        const u64 now = armTicksToNs(armGetSystemTick());
        for (u32 i = 0; i < n && i < std::size(sl); ++i) {
            const SlowSend &e = sl[i];
            LogLine("   %s:   %llu ms ago, took %u ms for %u B: %u packets sent again so far, window %u B (the PC's %u B), mss %u, round trip %u us, retry after %u us (errno %d)",
                    who, static_cast<unsigned long long>((now - e.at_ns) / 1'000'000), e.ms, e.bytes, e.rexmit, e.cwnd, e.peer_wnd, e.mss, e.rtt_us, e.rto_us, e.rc);
        }
    }

}
