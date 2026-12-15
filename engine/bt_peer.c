#include "bt_peer.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <switch.h>   // armGetSystemTick (pctest/compat on PC)

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>

#include <mbedtls/sha1.h>

#include "bencode.h"
#include "utpbridge.h"
#include "utp_nb.h"
#include "engine_log.h"

#define HANDSHAKE_LEN 68
#define META_PIECE_LEN 16384
#define META_CONNECT_SECS 2
// One peer's whole metadata exchange: 8 MB at worst, usually tens of KB.
#define META_FETCH_SECS 30
#define MAX_META_SIZE (8 * 1024 * 1024)

static void set_err(char *err, size_t errlen, const char *msg) {
    if (err && errlen) snprintf(err, errlen, "%s", msg);
}

static int set_timeout(int sock, int seconds) {
    struct timeval tv = { .tv_sec = seconds, .tv_usec = 0 };
    if (setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) < 0) return -1;
    if (setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) < 0) return -1;
    return 0;
}

// Blocking connect() waits for the full TCP timeout (~30s) on an unreachable
// peer, which stalls the swarm. A non-blocking connect + poll lets us give
// up after a few seconds and move on to another peer.
//
// poll() is used on purpose: on Switch, select() does not report the
// connecting socket as writable (the same limitation as UDP readability),
// which made every connect wait out its full timeout and starved the
// BEP-9 metadata fetch even against live peers.
static int connect_timeout(int sock, const struct sockaddr *sa, socklen_t salen,
                           int seconds) {
    int flags = fcntl(sock, F_GETFL, 0);
    if (flags < 0) return -1;
    fcntl(sock, F_SETFL, flags | O_NONBLOCK);

    int rc = connect(sock, sa, salen);
    if (rc == 0) {
        fcntl(sock, F_SETFL, flags);
        return 0;  // connected immediately
    }
    if (errno != EINPROGRESS) {
        fcntl(sock, F_SETFL, flags);
        return -1;
    }

    struct pollfd pfd;
    pfd.fd = sock;
    pfd.events = POLLOUT;
    pfd.revents = 0;
    rc = poll(&pfd, 1, seconds * 1000);
    if (rc <= 0) {
        fcntl(sock, F_SETFL, flags);
        return -1;  // timeout or error
    }

    int soerr = 0;
    socklen_t len = sizeof(soerr);
    if (getsockopt(sock, SOL_SOCKET, SO_ERROR, &soerr, &len) < 0 || soerr != 0) {
        fcntl(sock, F_SETFL, flags);
        return -1;
    }

    fcntl(sock, F_SETFL, flags);  // back to blocking for the transfer phase
    return 0;
}

// Sockets can return short reads/writes; loop until the full buffer moves.
// Transport read/write dispatch: a peer_conn is either a TCP socket or a µTP
// connection. Everything else in this file goes through these two helpers, so
// the peer-wire protocol is identical over both transports.
#define UTP_IO_TIMEOUT_MS 10000

// Returns 0 on success, -1 on error/EOF, and -2 on a clean idle timeout — the
// socket's SO_RCVTIMEO fired at a message boundary with nothing read yet. -2
// lets the caller poll for shutdown without dropping a slow-but-alive peer.
static bool conn_expired(const peer_conn *p) {
    if (p->stop && *p->stop) return true;
    return p->deadline && armGetSystemTick() > p->deadline;
}

static int read_full(peer_conn *p, void *buf, size_t len) {
    uint8_t *b = buf;
    size_t got = 0;
    while (got < len) {
        if (conn_expired(p)) return -1;
        if (p->utp) {
            int n = utp_bridge_read(p->utp, b + got, (int)(len - got),
                                    UTP_IO_TIMEOUT_MS);
            if (n <= 0) return -1;
            got += (size_t)n;
        } else {
            ssize_t n = recv(p->sock, b + got, len - got, 0);
            if (n == 0) return -1;  // peer closed
            if (n < 0) {
                if ((errno == EAGAIN || errno == EWOULDBLOCK) && got == 0)
                    return -2;      // idle timeout at a message boundary
                return -1;          // real error, or timeout mid-message
            }
            got += (size_t)n;
        }
    }
    return 0;
}

static int write_full(peer_conn *p, const void *buf, size_t len) {
    if (p->utp)
        return utp_bridge_write(p->utp, buf, (int)len);  // writes the whole buffer

    const uint8_t *b = buf;
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(p->sock, b + sent, len - sent, 0);
        if (n <= 0) return -1;
        sent += (size_t)n;
    }
    return 0;
}

// Message framing: <4-byte big-endian length><1-byte id><payload>
// A zero length is a keep-alive and carries no id.
static int send_msg(peer_conn *p, uint8_t id, const void *payload, uint32_t plen) {
    uint8_t hdr[5];
    uint32_t len = htonl(1 + plen);
    memcpy(hdr, &len, 4);
    hdr[4] = id;
    if (write_full(p, hdr, 5) != 0) return -1;
    if (plen && write_full(p, payload, plen) != 0) return -1;
    return 0;
}

// Reads one message, skipping keep-alives. Caller supplies the payload buffer.
// Returns the message id, or -1 on error. *plen receives the payload length.
static int recv_msg(peer_conn *p, uint8_t *payload, uint32_t bufcap, uint32_t *plen) {
    for (;;) {
        uint32_t len_be;
        int r = read_full(p, &len_be, 4);
        if (r == -2) return -2;  // idle timeout: no message pending
        if (r != 0) return -1;
        uint32_t len = ntohl(len_be);
        if (len == 0) continue;  // keep-alive
        if (len > MAX_MSG_LEN) return -1;

        uint8_t id;
        if (read_full(p, &id, 1) != 0) return -1;
        uint32_t payload_len = len - 1;
        if (payload_len > bufcap) return -1;
        if (payload_len && read_full(p, payload, payload_len) != 0) return -1;
        *plen = payload_len;
        return id;
    }
}

int peer_send(peer_conn *p, uint8_t id, const void *payload, uint32_t plen) {
    return send_msg(p, id, payload, plen);
}

int peer_recv(peer_conn *p, uint8_t *payload, uint32_t bufcap, uint32_t *plen) {
    return recv_msg(p, payload, bufcap, plen);
}

void peer_disconnect(peer_conn *p) {
    if (p->utp) { utp_bridge_close(p->utp); p->utp = NULL; }
    if (p->sock >= 0) close(p->sock);
    free(p->bitfield);
    p->sock = -1;
    p->bitfield = NULL;
    p->bitfield_len = 0;
}

bool bf_has_piece(const uint8_t *bf, size_t bf_len, int64_t index) {
    if (!bf || index < 0) return false;
    size_t byte = (size_t)(index / 8);
    if (byte >= bf_len) return false;
    // Bits are packed high-to-low within each byte.
    return (bf[byte] & (0x80 >> (index % 8))) != 0;
}

bool peer_has_piece(const peer_conn *p, int64_t index) {
    return bf_has_piece(p->bitfield, p->bitfield_len, index);
}

//---------------------------------------------------------------------------
// Metadata download (BEP 10 extension protocol + BEP 9 ut_metadata)
//---------------------------------------------------------------------------

// Maximum non-extended BT message (e.g. BITFIELD on a huge 4K/season torrent)
// that we drain/skip instead of dropping the peer.
#define META_MAX_SKIP_LEN (16U * 1024U * 1024U)
// Largest extended message payload we buffer (16 KiB piece + bencode header
// or a verbose extended handshake).
#define META_EXT_BUF_CAP  (META_PIECE_LEN + 8192)
// Pipelined ut_metadata requests in flight per peer (keeps libtorrent/qBit
// metadata queues happy without stalling on RTT).
#define META_PIPELINE_WIN 6
// Caps concurrent µTP fallback sessions during metadata fetch (~1.25 MiB each).
#define META_UTP_MAX_CONCURRENT 2

static volatile int s_meta_utp_active = 0;

typedef struct {
    int sock;                  // TCP socket, or -1 when using µTP
    utp_nb_sess *utp;          // non-blocking µTP session, or NULL when TCP
    bool mse_active;           // stream encryption live after MSE_DONE
    mse_peer mse;
    uint8_t pre_buf[2048];     // decrypted leftover bytes after MSE_DONE
    size_t pre_off;
    size_t pre_len;
    const volatile bool *stop;
    uint64_t deadline;
} meta_io;

static bool meta_io_expired(const meta_io *io) {
    if (io->stop && *io->stop) return true;
    return io->deadline && armGetSystemTick() > io->deadline;
}

static void meta_io_close(meta_io *io) {
    if (io->utp) {
        utp_nb_close(io->utp);
        io->utp = NULL;
        __atomic_fetch_sub(&s_meta_utp_active, 1, __ATOMIC_RELAXED);
    }
    if (io->sock >= 0) {
        close(io->sock);
        io->sock = -1;
    }
    io->mse_active = false;
    io->pre_off = io->pre_len = 0;
}

// Raw transport read (before MSE decryption). Returns bytes read (>0), 0 on
// clean timeout (timeout_ms), or -1 on error/EOF/expired.
static int meta_raw_recv(meta_io *io, uint8_t *buf, size_t len, int timeout_ms) {
    if (meta_io_expired(io)) return -1;
    if (io->utp) {
        u64 freq = armGetSystemTickFreq();
        u64 end = armGetSystemTick() + (u64)timeout_ms * freq / 1000ULL;
        for (;;) {
            if (meta_io_expired(io)) return -1;
            utp_nb_service();
            int n = utp_nb_read(io->utp, buf, (int)len);
            if (n > 0) return n;
            if (n < 0) return -1;
            if (armGetSystemTick() >= end) return 0;
            int ufd = utp_nb_fd();
            if (ufd >= 0) {
                struct pollfd pfd = { .fd = ufd, .events = POLLIN, .revents = 0 };
                poll(&pfd, 1, 25);
            } else {
                svcSleepThread(20000000ULL);
            }
        }
    } else {
        struct pollfd pfd = { .fd = io->sock, .events = POLLIN, .revents = 0 };
        int waited = 0;
        while (waited < timeout_ms) {
            if (meta_io_expired(io)) return -1;
            int step = timeout_ms - waited;
            if (step > 250) step = 250;
            int pr = poll(&pfd, 1, step);
            if (pr < 0) {
                if (errno == EINTR) continue;
                return -1;
            }
            if (pr > 0) {
                if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
                    ssize_t n = recv(io->sock, buf, len, 0);
                    return n > 0 ? (int)n : -1;
                }
                ssize_t n = recv(io->sock, buf, len, 0);
                if (n == 0) return -1;
                if (n < 0) {
                    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
                        return 0;
                    return -1;
                }
                return (int)n;
            }
            waited += step;
        }
        return 0;
    }
}

// Raw transport write (before MSE encryption). Returns 0 on ok, -1 on error.
static int meta_raw_send(meta_io *io, const void *buf, size_t len) {
    const uint8_t *b = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < len) {
        if (meta_io_expired(io)) return -1;
        if (io->utp) {
            utp_nb_service();
            int n = utp_nb_write(io->utp, b + sent, (int)(len - sent));
            if (n < 0) return -1;
            if (n == 0) {
                svcSleepThread(15000000ULL);
                continue;
            }
            sent += (size_t)n;
            utp_nb_service();
        } else {
            ssize_t n = send(io->sock, b + sent, len - sent, 0);
            if (n <= 0) {
                if (n < 0 && errno == EINTR) continue;
                return -1;
            }
            sent += (size_t)n;
        }
    }
    return 0;
}

// Read exactly `len` decrypted bytes. Returns 0 on ok, -2 on clean timeout
// before any byte arrived, -1 on error/EOF/expired.
static int meta_read_exact(meta_io *io, void *buf, size_t len, int timeout_ms) {
    uint8_t *b = (uint8_t *)buf;
    size_t got = 0;
    if (io->pre_off < io->pre_len) {
        size_t avail = io->pre_len - io->pre_off;
        size_t take = avail < len ? avail : len;
        memcpy(b, io->pre_buf + io->pre_off, take);
        io->pre_off += take;
        got += take;
    }
    while (got < len) {
        int n = meta_raw_recv(io, b + got, len - got, timeout_ms);
        if (n < 0) return -1;
        if (n == 0) return got == 0 ? -2 : -1;
        if (io->mse_active) mse_peer_decrypt(&io->mse, b + got, (size_t)n);
        got += (size_t)n;
    }
    return 0;
}

static int meta_write_all(meta_io *io, const void *buf, size_t len) {
    if (!io->mse_active || !io->mse.rc4_selected)
        return meta_raw_send(io, buf, len);
    uint8_t tmp[512];
    const uint8_t *p = (const uint8_t *)buf;
    size_t off = 0;
    while (off < len) {
        size_t chunk = len - off;
        if (chunk > sizeof(tmp)) chunk = sizeof(tmp);
        mse_rc4_crypt(&io->mse.send_rc4, p + off, tmp, chunk);
        if (meta_raw_send(io, tmp, chunk) != 0) return -1;
        off += chunk;
    }
    return 0;
}

static int meta_send_ext(meta_io *io, uint8_t sub_id, const char *bencode, size_t blen) {
    uint8_t msg[256];
    if (blen + 6 > sizeof(msg)) return -1;
    uint32_t len_be = htonl((uint32_t)(2 + blen));
    memcpy(msg, &len_be, 4);
    msg[4] = MSG_EXTENDED;
    msg[5] = sub_id;
    memcpy(msg + 6, bencode, blen);
    return meta_write_all(io, msg, 6 + blen);
}

// Reads one BT message. Non-extended messages of ANY legal size (including
// multi-dozen-KB BITFIELD on large torrents) are drained cleanly without
// tripping MAX_MSG_LEN. Returns MSG_EXTENDED (20) with payload buffered, a
// non-extended message id with *plen=0 after draining, -2 on clean timeout,
// or -1 on error/EOF.
static int meta_recv_msg(meta_io *io, uint8_t *payload, uint32_t bufcap,
                         uint32_t *plen, int timeout_ms) {
    for (;;) {
        uint32_t len_be;
        int r = meta_read_exact(io, &len_be, 4, timeout_ms);
        if (r == -2) return -2;
        if (r != 0) return -1;
        uint32_t len = ntohl(len_be);
        if (len == 0) continue;   // keep-alive
        if (len > META_MAX_SKIP_LEN) return -1;

        uint8_t id;
        if (meta_read_exact(io, &id, 1, 5000) != 0) return -1;
        uint32_t body_len = len - 1;

        if (id != MSG_EXTENDED || body_len > bufcap) {
            uint8_t drain[4096];
            uint32_t rem = body_len;
            while (rem > 0) {
                uint32_t chunk = rem < sizeof(drain) ? rem : (uint32_t)sizeof(drain);
                if (meta_read_exact(io, drain, chunk, 5000) != 0) return -1;
                rem -= chunk;
            }
            *plen = 0;
            // Oversized extended message is skipped cleanly rather than aborting.
            return id == MSG_EXTENDED ? 0 : id;
        }

        if (body_len && meta_read_exact(io, payload, body_len, 5000) != 0)
            return -1;
        *plen = body_len;
        return id;
    }
}

static int meta_open_tcp(peer_addr addr, meta_io *io) {
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) return -1;
#ifdef __SWITCH__
    int rcvbuf = 64 * 1024;
    int sndbuf = 16 * 1024;
    setsockopt(sock, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    setsockopt(sock, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
#endif
    int one = 1;
    setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    set_timeout(sock, 5);

    struct sockaddr_in sa = {0};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(addr.port);
    sa.sin_addr.s_addr = addr.ip;
    if (connect_timeout(sock, (struct sockaddr *)&sa, sizeof(sa), META_CONNECT_SECS) != 0) {
        close(sock);
        return -1;
    }
    io->sock = sock;
    io->utp = NULL;
    return 0;
}

static int meta_open_utp(peer_addr addr, meta_io *io) {
    if (utp_nb_fd() < 0) return -1;
    if (__atomic_fetch_add(&s_meta_utp_active, 1, __ATOMIC_RELAXED) >= META_UTP_MAX_CONCURRENT) {
        __atomic_fetch_sub(&s_meta_utp_active, 1, __ATOMIC_RELAXED);
        return -1;
    }
    utp_nb_sess *s = utp_nb_connect(addr.ip, addr.port);
    if (!s) {
        __atomic_fetch_sub(&s_meta_utp_active, 1, __ATOMIC_RELAXED);
        return -1;
    }
    io->sock = -1;
    io->utp = s;

    u64 freq = armGetSystemTickFreq();
    u64 conn_end = armGetSystemTick() + (u64)2500 * freq / 1000ULL;
    for (;;) {
        if (meta_io_expired(io)) { meta_io_close(io); return -1; }
        utp_nb_service();
        int st = utp_nb_state(s);
        if (st == 1) return 0;
        if (st < 0 || armGetSystemTick() >= conn_end) {
            meta_io_close(io);
            return -1;
        }
        int ufd = utp_nb_fd();
        if (ufd >= 0) {
            struct pollfd pfd = { .fd = ufd, .events = POLLIN, .revents = 0 };
            poll(&pfd, 1, 25);
        } else {
            svcSleepThread(20000000ULL);
        }
    }
}

static void build_bt_handshake(uint8_t hs[HANDSHAKE_LEN],
                               const uint8_t info_hash[20],
                               const uint8_t peer_id[20]) {
    hs[0] = 19;
    memcpy(hs + 1, "BitTorrent protocol", 19);
    memset(hs + 20, 0, 8);
    hs[25] = 0x10;   // BEP 10 extension protocol bit
    memcpy(hs + 28, info_hash, 20);
    memcpy(hs + 48, peer_id, 20);
}

// Perform MSE/PE handshake piggybacking our 68-byte BT handshake as IA.
// Returns 0 on success (io->mse_active = true, peer's BT handshake validated
// and its extension bit returned in *peer_ext), -1 on failure/unsupported.
static int meta_handshake_mse(meta_io *io, const uint8_t info_hash[20],
                              const uint8_t hs[HANDSHAKE_LEN], bool *peer_ext) {
    uint8_t out[256];
    size_t out_len = 0;
    mse_peer_start(&io->mse, info_hash, hs, HANDSHAKE_LEN, out, &out_len);
    if (out_len == 0) return -1;   // MSE stubbed out on this build

    if (meta_raw_send(io, out, out_len) != 0) return -1;

    uint8_t rx[1024];
    size_t rx_len = 0;
    u64 freq = armGetSystemTickFreq();
    u64 hs_end = armGetSystemTick() + 4ULL * freq;
    for (;;) {
        if (meta_io_expired(io) || armGetSystemTick() > hs_end) return -1;
        if (rx_len == sizeof(rx)) return -1;
        int n = meta_raw_recv(io, rx + rx_len, sizeof(rx) - rx_len, 1000);
        if (n < 0) return -1;
        if (n == 0) continue;
        rx_len += (size_t)n;

        while (rx_len > 0) {
            size_t consumed = 0, produced = 0;
            uint8_t tx[256];
            int r = mse_peer_feed(&io->mse, rx, rx_len, &consumed,
                                  tx, sizeof(tx), &produced);
            if (produced > 0 && meta_raw_send(io, tx, produced) != 0)
                return -1;
            if (consumed > 0) {
                memmove(rx, rx + consumed, rx_len - consumed);
                rx_len -= consumed;
            }
            if (r == MSE_DONE) {
                io->mse_active = true;
                if (rx_len > 0) {
                    if (rx_len > sizeof(io->pre_buf)) return -1;
                    mse_peer_decrypt(&io->mse, rx, rx_len);
                    memcpy(io->pre_buf, rx, rx_len);
                    io->pre_off = 0;
                    io->pre_len = rx_len;
                }
                uint8_t resp[HANDSHAKE_LEN];
                if (meta_read_exact(io, resp, HANDSHAKE_LEN, 4000) != 0)
                    return -1;
                if (resp[0] != 19 || memcmp(resp + 1, "BitTorrent protocol", 19) != 0)
                    return -1;
                if (memcmp(resp + 28, info_hash, 20) != 0) return -1;
                *peer_ext = (resp[25] & 0x10) != 0;
                return 0;
            }
            if (r == MSE_FAIL || r == MSE_PLAIN) return -1;
            if (consumed == 0) break;   // need more bytes
        }
    }
}

static void parse_meta_pex(const uint8_t *data, size_t len,
                           const meta_fetch_hooks *hooks, void *hook_ctx) {
    if (!hooks || !hooks->on_pex || len == 0) return;
    be_node *d = be_parse((const char *)data, len);
    if (!d) return;
    be_node *added = be_dict_get(d, "added");
    if (added && added->type == BE_STR && added->str.len >= 6) {
        peer_addr batch[64];
        size_t n = added->str.len / 6;
        if (n > 64) n = 64;
        int cnt = 0;
        for (size_t i = 0; i < n; i++) {
            const uint8_t *p = (const uint8_t *)added->str.ptr + i * 6;
            memcpy(&batch[cnt].ip, p, 4);
            batch[cnt].port = (uint16_t)((p[4] << 8) | p[5]);
            if (batch[cnt].port) cnt++;
        }
        if (cnt > 0) hooks->on_pex(hook_ctx, batch, cnt);
    }
    be_free(d);
}

int peer_fetch_metadata_ex(peer_addr addr, const uint8_t info_hash[20],
                           const uint8_t peer_id[20], uint8_t **out, size_t *out_len,
                           const meta_fetch_hooks *hooks, void *hook_ctx,
                           const volatile bool *stop, char *err, size_t errlen) {
    u64 freq = armGetSystemTickFreq();
    meta_io io = {0};
    io.sock = -1;
    io.stop = stop;
    io.deadline = armGetSystemTick() + (uint64_t)META_FETCH_SECS * freq;

    uint8_t hs[HANDSHAKE_LEN];
    build_bt_handshake(hs, info_hash, peer_id);

    bool peer_ext = false;
    bool handshaked = false;

    // 1. Try plaintext TCP first (cheapest path).
    if (meta_open_tcp(addr, &io) == 0) {
        uint8_t resp[HANDSHAKE_LEN];
        bool ok = meta_write_all(&io, hs, HANDSHAKE_LEN) == 0 &&
                  meta_read_exact(&io, resp, HANDSHAKE_LEN, 4000) == 0 &&
                  resp[0] == 19 &&
                  memcmp(resp + 1, "BitTorrent protocol", 19) == 0 &&
                  memcmp(resp + 28, info_hash, 20) == 0;
        if (ok) {
            peer_ext = (resp[25] & 0x10) != 0;
            handshaked = true;
        } else {
            // Peer accepted TCP SYN but rejected plaintext handshake (common on
            // MSE-only swarms or ISP-throttled Russian trackers): retry with MSE.
            meta_io_close(&io);
            if (!meta_io_expired(&io) && meta_open_tcp(addr, &io) == 0) {
                if (meta_handshake_mse(&io, info_hash, hs, &peer_ext) == 0) {
                    handshaked = true;
                } else {
                    meta_io_close(&io);
                }
            }
            if (!handshaked) {
                set_err(err, errlen, "no handshake");
                return -1;
            }
        }
    } else {
        // 2. TCP connect failed (NAT/firewall): try µTP fallback (plaintext, then MSE).
        if (!meta_io_expired(&io) && meta_open_utp(addr, &io) == 0) {
            uint8_t resp[HANDSHAKE_LEN];
            bool ok = meta_write_all(&io, hs, HANDSHAKE_LEN) == 0 &&
                      meta_read_exact(&io, resp, HANDSHAKE_LEN, 4000) == 0 &&
                      resp[0] == 19 &&
                      memcmp(resp + 1, "BitTorrent protocol", 19) == 0 &&
                      memcmp(resp + 28, info_hash, 20) == 0;
            if (ok) {
                peer_ext = (resp[25] & 0x10) != 0;
                handshaked = true;
            } else {
                meta_io_close(&io);
                if (!meta_io_expired(&io) && meta_open_utp(addr, &io) == 0) {
                    if (meta_handshake_mse(&io, info_hash, hs, &peer_ext) == 0)
                        handshaked = true;
                    else
                        meta_io_close(&io);
                }
            }
        }
        if (!handshaked) {
            set_err(err, errlen, "connection refused");
            return -1;
        }
    }

    if (!peer_ext) {
        meta_io_close(&io);
        set_err(err, errlen, "peer without extensions");
        return -1;
    }

    // Advertise ut_metadata=1 and ut_pex=2 to the peer.
    static const char my_ehs[] = "d1:md11:ut_metadatai1e6:ut_pexi2eee";
    if (meta_send_ext(&io, 0, my_ehs, sizeof(my_ehs) - 1) != 0) {
        meta_io_close(&io);
        set_err(err, errlen, "ext handshake send failed");
        return -1;
    }

    uint8_t *payload = malloc(META_EXT_BUF_CAP);
    if (!payload) {
        meta_io_close(&io);
        set_err(err, errlen, "out of memory");
        return -1;
    }

    // Wait for the peer's extended handshake to learn its ut_metadata id + size.
    // Peers often send a large BITFIELD + PORT + dozens of HAVE/ALLOWED_FAST
    // messages before MSG_EXTENDED; drain all of them up to a 6-second deadline.
    int peer_ut_id = -1;
    int64_t meta_size = -1;
    u64 ehs_deadline = armGetSystemTick() + 6ULL * freq;
    for (int msgs = 0; msgs < 256 && !meta_io_expired(&io) && armGetSystemTick() < ehs_deadline; msgs++) {
        uint32_t plen = 0;
        int id = meta_recv_msg(&io, payload, META_EXT_BUF_CAP, &plen, 1500);
        if (id == -2) continue;
        if (id < 0) break;
        if (id != MSG_EXTENDED || plen < 1) continue;
        if (payload[0] == 2) {
            parse_meta_pex(payload + 1, plen - 1, hooks, hook_ctx);
            continue;
        }
        if (payload[0] != 0) continue;

        be_node *d = be_parse((const char *)payload + 1, plen - 1);
        if (d) {
            be_node *msize = be_dict_get(d, "metadata_size");
            be_node *m = be_dict_get(d, "m");
            be_node *utm = m ? be_dict_get(m, "ut_metadata") : NULL;
            if (utm && utm->type == BE_INT) peer_ut_id = (int)utm->i;
            if (msize && msize->type == BE_INT) meta_size = msize->i;
            be_free(d);
        }
        break;
    }
    if (peer_ut_id <= 0 || meta_size <= 0 || meta_size > MAX_META_SIZE) {
        free(payload);
        meta_io_close(&io);
        set_err(err, errlen, "peer does not share metadata");
        return -1;
    }

    int npieces = (int)((meta_size + META_PIECE_LEN - 1) / META_PIECE_LEN);
    bool use_shared = hooks && hooks->on_meta_size && hooks->pick_pieces &&
                      hooks->store_piece && hooks->finish;
    if (use_shared) {
        if (hooks->on_meta_size(hook_ctx, meta_size, npieces) != 0) {
            free(payload);
            meta_io_close(&io);
            set_err(err, errlen, "metadata size mismatch");
            return -1;
        }
    }

    uint8_t *local_meta = use_shared ? NULL : (uint8_t *)malloc((size_t)meta_size);
    uint8_t *local_got  = use_shared ? NULL : (uint8_t *)calloc((size_t)npieces, 1);
    uint8_t *in_flight  = (uint8_t *)calloc((size_t)npieces, 1);
    if ((!use_shared && (!local_meta || !local_got)) || !in_flight) {
        free(local_meta); free(local_got); free(in_flight);
        free(payload);
        meta_io_close(&io);
        set_err(err, errlen, "out of memory");
        return -1;
    }

    int local_received = 0;
    int inflight_cnt = 0;
    int rejects = 0;
    bool all_done = false;
    u64 last_progress = armGetSystemTick();

    while (!all_done && !meta_io_expired(&io)) {
        // Fill the request pipeline up to META_PIPELINE_WIN in flight.
        if (inflight_cnt < META_PIPELINE_WIN) {
            int want = META_PIPELINE_WIN - inflight_cnt;
            int picks[META_PIPELINE_WIN];
            int npick = 0;
            if (use_shared) {
                npick = hooks->pick_pieces(hook_ctx, in_flight, npieces, picks, want);
            } else {
                for (int i = 0; i < npieces && npick < want; i++) {
                    if (!local_got[i] && !in_flight[i]) picks[npick++] = i;
                }
            }
            for (int k = 0; k < npick; k++) {
                char req[64];
                int n = snprintf(req, sizeof(req), "d8:msg_typei0e5:piecei%dee", picks[k]);
                if (meta_send_ext(&io, (uint8_t)peer_ut_id, req, (size_t)n) != 0) {
                    inflight_cnt = -1;
                    break;
                }
                in_flight[picks[k]] = 1;
                inflight_cnt++;
            }
            if (inflight_cnt < 0) break;
            if (inflight_cnt == 0) {
                // Another worker may have just completed the shared buffer.
                if (use_shared) {
                    if (hooks->finish(hook_ctx, info_hash, out, out_len) == 0) {
                        free(in_flight); free(payload); meta_io_close(&io);
                        return 0;
                    }
                }
                break;
            }
        }

        uint32_t plen = 0;
        int id = meta_recv_msg(&io, payload, META_EXT_BUF_CAP, &plen, 2000);
        if (id == -2) {
            // Stall check: 8s without any metadata data -> move on to another peer.
            if (armGetSystemTick() - last_progress > 8ULL * freq) break;
            continue;
        }
        if (id < 0) break;
        if (id != MSG_EXTENDED || plen < 1) continue;
        if (payload[0] == 2) {
            parse_meta_pex(payload + 1, plen - 1, hooks, hook_ctx);
            continue;
        }
        if (payload[0] != 1) continue;

        be_node *d = be_parse((const char *)payload + 1, plen - 1);
        if (!d) continue;
        be_node *mt = be_dict_get(d, "msg_type");
        be_node *pc = be_dict_get(d, "piece");
        int mtype = (mt && mt->type == BE_INT) ? (int)mt->i : -1;
        int idx   = (pc && pc->type == BE_INT) ? (int)pc->i : -1;
        size_t header_len = 1 + d->rawlen;
        be_free(d);

        if (mtype == 2) {
            // BEP 9 reject: release slot and fail fast if peer refuses requests.
            if (idx >= 0 && idx < npieces && in_flight[idx]) {
                in_flight[idx] = 0;
                if (inflight_cnt > 0) inflight_cnt--;
            }
            if (++rejects >= 2) {
                free(local_meta); free(local_got); free(in_flight);
                free(payload); meta_io_close(&io);
                set_err(err, errlen, "peer rejected metadata");
                return -1;
            }
            continue;
        }

        if (mtype != 1 || idx < 0 || idx >= npieces) continue;
        if (in_flight[idx]) {
            in_flight[idx] = 0;
            if (inflight_cnt > 0) inflight_cnt--;
        }

        int64_t expect = (idx == npieces - 1)
                             ? meta_size - (int64_t)idx * META_PIECE_LEN
                             : META_PIECE_LEN;
        if ((int64_t)plen - (int64_t)header_len < expect) continue;

        last_progress = armGetSystemTick();
        if (use_shared) {
            bool done_now = false;
            if (hooks->store_piece(hook_ctx, idx, payload + header_len,
                                   (size_t)expect, &done_now) == 0 && done_now) {
                all_done = true;
            }
        } else if (!local_got[idx]) {
            memcpy(local_meta + (int64_t)idx * META_PIECE_LEN,
                   payload + header_len, (size_t)expect);
            local_got[idx] = 1;
            if (++local_received >= npieces) all_done = true;
        }
    }

    free(payload);
    free(in_flight);
    meta_io_close(&io);

    if (use_shared) {
        if (!all_done) {
            set_err(err, errlen, "incomplete metadata");
            return -1;
        }
        if (hooks->finish(hook_ctx, info_hash, out, out_len) != 0) {
            set_err(err, errlen, "invalid metadata hash");
            return -1;
        }
        return 0;
    }

    free(local_got);
    if (!all_done) {
        free(local_meta);
        set_err(err, errlen, "incomplete metadata");
        return -1;
    }

    uint8_t hash[20];
    mbedtls_sha1(local_meta, (size_t)meta_size, hash);
    if (memcmp(hash, info_hash, 20) != 0) {
        free(local_meta);
        set_err(err, errlen, "invalid metadata hash");
        return -1;
    }

    *out = local_meta;
    *out_len = (size_t)meta_size;
    return 0;
}

int peer_fetch_metadata(peer_addr addr, const uint8_t info_hash[20],
                        const uint8_t peer_id[20], uint8_t **out, size_t *out_len,
                        const volatile bool *stop, char *err, size_t errlen) {
    return peer_fetch_metadata_ex(addr, info_hash, peer_id, out, out_len,
                                  NULL, NULL, stop, err, errlen);
}

// ---------------------------------------------------------------------------
// Non-blocking peer transport (TCP only). See the block comment in peer.h.
// ---------------------------------------------------------------------------

// TCP options applied at socket creation: Nagle off (17-byte requests must not
// wait for delayed ACK). Large SO_RCVBUF/SO_SNDBUF is deferred to peer_nb_apply_speed_opts
// after handshake to avoid ENOBUFS pool exhaustion during concurrent connect waves.
static void tcp_speed_opts(int sock) {
    int one = 1;
    setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
}

int peer_nb_set_rcvbuf(peer_nb *p, int bytes) {
    if (!p || p->sock < 0 || bytes <= 0) return 0;
    while (bytes >= 64 * 1024) {
        if (setsockopt(p->sock, SOL_SOCKET, SO_RCVBUF, &bytes, sizeof(bytes)) == 0)
            return bytes;
        bytes /= 2;
    }
    return 0;
}

void peer_nb_apply_speed_opts(peer_nb *p) {
    if (!p || p->sock < 0) return;
#ifdef __SWITCH__
    /* On Horizon (libnx) every socket buffer comes out of ONE process-wide pool
       (~13 MB, see socketPoolBytes in main.cpp). A modest 128 KB window for
       everyone; the netloop raises it for peers that prove fast
       (peer_nb_set_rcvbuf from torrentfs upkeep), so slow peers do not pin
       memory the fast ones and HTTP need. */
    peer_nb_set_rcvbuf(p, 128 * 1024);
#else
    int rbuf = 512 * 1024;
    if (setsockopt(p->sock, SOL_SOCKET, SO_RCVBUF, &rbuf, sizeof(rbuf)) != 0) {
        rbuf = 384 * 1024;
        if (setsockopt(p->sock, SOL_SOCKET, SO_RCVBUF, &rbuf, sizeof(rbuf)) != 0) {
            rbuf = 256 * 1024;
            if (setsockopt(p->sock, SOL_SOCKET, SO_RCVBUF, &rbuf, sizeof(rbuf)) != 0) {
                rbuf = 128 * 1024;
                setsockopt(p->sock, SOL_SOCKET, SO_RCVBUF, &rbuf, sizeof(rbuf));
            }
        }
    }
#endif
    int sbuf = 16 * 1024;
    if (setsockopt(p->sock, SOL_SOCKET, SO_SNDBUF, &sbuf, sizeof(sbuf)) != 0) {
        sbuf = 8 * 1024;
        setsockopt(p->sock, SOL_SOCKET, SO_SNDBUF, &sbuf, sizeof(sbuf));
    }
}

// Slide any fully-consumed prefix out of the rx buffer. Doing this lazily (only
// when we need room or run out of whole messages) is what lets peer_nb_next
// hand back a pointer straight into rx instead of copying every payload.
// Doubles the receive buffer (up to PEER_RX_CAP). False when it is already
// there or the allocation fails -- the buffer is then left as it was.
static bool nb_rx_grow(peer_nb *p) {
    if (p->rx_cap >= PEER_RX_CAP) return false;
    size_t cap = p->rx_cap * 2 > PEER_RX_CAP ? PEER_RX_CAP : p->rx_cap * 2;
    uint8_t *r = realloc(p->rx, cap);
    if (!r) return false;
    p->rx = r;
    p->rx_cap = cap;
    return true;
}

static void nb_compact(peer_nb *p) {
    if (p->rx_off == 0) return;
    if (p->rx_len > p->rx_off)
        memmove(p->rx, p->rx + p->rx_off, p->rx_len - p->rx_off);
    p->rx_len -= p->rx_off;
    p->rx_off = 0;
}

int peer_nb_init(peer_nb *p, int sock, int64_t piece_count) {
    memset(p, 0, sizeof(*p));
    p->sock         = sock;
    p->utp          = NULL;
    p->choked       = true;
    p->bitfield_len = (size_t)((piece_count + 7) / 8);
    p->tx_cap       = 4096;
    p->rx_cap       = PEER_RX_INIT;
    p->rx           = malloc(p->rx_cap);
    p->tx           = malloc(p->tx_cap);
    p->bitfield     = calloc(1, p->bitfield_len ? p->bitfield_len : 1);
    if (!p->rx || !p->tx || !p->bitfield) {
        free(p->rx);
        free(p->tx);
        free(p->bitfield);
        memset(p, 0, sizeof(*p));
        p->sock = -1;
        return -1;
    }

    int flags = fcntl(sock, F_GETFL, 0);
    if (flags >= 0) fcntl(sock, F_SETFL, flags | O_NONBLOCK);
    tcp_speed_opts(sock);
    return 0;
}

int peer_nb_init_utp(peer_nb *p, void *utp, int64_t piece_count) {
    memset(p, 0, sizeof(*p));
    p->sock         = -1;
    p->utp          = utp;
    p->choked       = true;
    p->bitfield_len = (size_t)((piece_count + 7) / 8);
    p->tx_cap       = 4096;
    p->rx_cap       = PEER_RX_INIT;
    p->rx           = malloc(p->rx_cap);
    p->tx           = malloc(p->tx_cap);
    p->bitfield     = calloc(1, p->bitfield_len ? p->bitfield_len : 1);
    if (!p->rx || !p->tx || !p->bitfield) {
        free(p->rx);
        free(p->tx);
        free(p->bitfield);
        memset(p, 0, sizeof(*p));
        p->sock = -1;
        return -1;
    }
    return 0;
}

void peer_nb_free(peer_nb *p) {
    if (p->utp) { utp_nb_close((utp_nb_sess *)p->utp); p->utp = NULL; }
    if (p->sock >= 0) close(p->sock);
    free(p->rx);
    free(p->tx);
    free(p->bitfield);
    memset(p, 0, sizeof(*p));
    p->sock = -1;
}

// Append raw bytes to the tx queue, growing it if needed. (Defined further
// below; pump_rx drives the MSE handshake which queues its produced bytes.)
static int nb_tx_append(peer_nb *p, const void *buf, size_t len);

// Every recv() on the Switch is an IPC to the bsd sysmodule. A read that
// returns less than asked for has drained the socket, so the pump stops there
// instead of paying one more call just to get EAGAIN (level-triggered poll
// reports the socket again if more arrives). Measured before: ~30k socket
// calls/s at 8 MB/s, a third of the netloop's core.
ssize_t peer_nb_pump_rx(peer_nb *p) {
    ssize_t total = 0;
    p->rx_more = false;
    for (;;) {
        if (p->rx_len >= p->rx_cap) {
            nb_compact(p);
            // Still full: a message longer than the buffer (a big bitfield)
            // needs room to complete; otherwise the caller drains first.
            if (p->rx_len >= p->rx_cap && !nb_rx_grow(p)) {
                p->rx_more = true;
                return total;  // a whole message is buffered; caller must drain it
            }
        }
        ssize_t n;
        size_t old_len = p->rx_len;
        size_t want = p->rx_cap - p->rx_len;
        if (p->utp) {
            n = utp_nb_read((utp_nb_sess *)p->utp,
                            p->rx + p->rx_len, (int)(p->rx_cap - p->rx_len));
            if (n < 0) {
                if (p->mse_want && !p->mse_active) p->mse_failed = true;
                return -1;
            }
            if (n == 0) return total;
        } else {
            n = recv(p->sock, p->rx + p->rx_len, p->rx_cap - p->rx_len, 0);
            if (n > 0) {
                // fall through
            } else if (n == 0) {
                if (p->mse_want && !p->mse_active) p->mse_failed = true;
                return -1;  // peer closed
            } else if (errno == EINTR) {
                continue;
            } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return total;
            } else {
                if (p->mse_want && !p->mse_active) p->mse_failed = true;
                return -1;
            }
        }
        p->rx_len += (size_t)n;
        total += n;

        if (p->mse_active && p->mse.rc4_selected) {
            // Stream is crypto-live: decrypt only what arrived just now.
            mse_peer_decrypt(&p->mse, p->rx + old_len, (size_t)n);
        } else if (p->mse_want) {
            // Drive the MSE handshake over whatever has accumulated.
            if (n >= 8)   // the dump shows 8 bytes: never read past what arrived
                engine_log(ENGINE_LOG_DEBUG,
                           "[mse] rx %d bytes: %02x %02x %02x %02x %02x %02x %02x %02x",
                           (int)n, p->rx[old_len], p->rx[old_len + 1],
                           p->rx[old_len + 2], p->rx[old_len + 3],
                           p->rx[old_len + 4], p->rx[old_len + 5],
                           p->rx[old_len + 6], p->rx[old_len + 7]);
            for (;;) {
                size_t avail = p->rx_len - p->rx_off;
                if (avail == 0) break;
                uint8_t out[256];
                size_t consumed = 0, produced = 0;
                int r = mse_peer_feed(&p->mse, p->rx + p->rx_off, avail,
                                      &consumed, out, sizeof(out), &produced);
                p->rx_off += consumed;
                if (produced && nb_tx_append(p, out, produced) != 0)
                    return -1;
                engine_log(ENGINE_LOG_DEBUG,
                           "[mse] feed r=%d consumed=%zu produced=%zu",
                           r, consumed, produced);
                if (r == MSE_FAIL || r == MSE_PLAIN) {
                    p->mse_failed = true;
                    return -2;  // caller: close, retry this peer plaintext
                }
                if (r == MSE_DONE) {
                    p->mse_active = true;
                    engine_log(ENGINE_LOG_DEBUG,
                               "[mse] done rc4=%d", p->mse.rc4_selected ? 1 : 0);
                    // Bytes past the handshake are encrypted BT data: decrypt
                    // the buffered remainder in place.
                    size_t rem = p->rx_len - p->rx_off;
                    if (rem && p->mse.rc4_selected)
                        mse_peer_decrypt(&p->mse, p->rx + p->rx_off, rem);
                    // The BT handshake already rode inside the encrypted
                    // request as the initial payload (IA). Re-queuing it on
                    // the stream would send it a SECOND time, which
                    // spec-compliant peers (qBittorrent/libtorrent) read as
                    // garbage and close us over (measured: every completed
                    // MSE session died right after the duplicate arrived).
                    break;
                }
                if (consumed == 0) break;  // need more input
            }
            nb_compact(p);
        }
        if (!p->utp && (size_t)n < want) return total;   // socket drained
    }
}

int peer_nb_next(peer_nb *p, uint8_t *id, uint8_t **payload, uint32_t *plen) {
    for (;;) {
        size_t avail = p->rx_len - p->rx_off;
        if (avail < 4) {
            nb_compact(p);
            return 0;
        }
        uint32_t len_be;
        memcpy(&len_be, p->rx + p->rx_off, 4);
        uint32_t len = ntohl(len_be);
        if (len == 0) {  // keep-alive carries no id
            p->rx_off += 4;
            continue;
        }
        // A BITFIELD is 1 + ceil(pieces / 8) bytes: over 135k pieces it is
        // longer than MAX_MSG_LEN. Accept it as long as it fits the rx buffer.
        if (len > MAX_MSG_LEN &&
            (len > 1 + p->bitfield_len || len > PEER_RX_CAP - 4)) return -1;
        if (avail < 4 + (size_t)len) {
            nb_compact(p);
            return 0;  // message still on the wire
        }
        *id      = p->rx[p->rx_off + 4];
        *plen    = len - 1;
        *payload = p->rx + p->rx_off + 5;
        p->rx_off += 4 + (size_t)len;
        return 1;
    }
}

// Append raw bytes to the tx queue, growing it if needed.
static int nb_tx_append(peer_nb *p, const void *buf, size_t len) {
    if (p->tx_head > 0 && p->tx_head == p->tx_len) {
        p->tx_head = p->tx_len = 0;  // fully drained: reuse from the front
    }
    if (p->tx_len + len > p->tx_cap) {
        if (p->tx_head > 0) {  // reclaim the drained prefix before growing
            memmove(p->tx, p->tx + p->tx_head, p->tx_len - p->tx_head);
            p->tx_len -= p->tx_head;
            p->tx_head = 0;
        }
        while (p->tx_len + len > p->tx_cap) {
            size_t cap = p->tx_cap * 2;
            // Serving blocks queues 16 KB a piece; cap the backlog so a peer
            // that never drains cannot balloon us out of memory.
            if (cap > 512 * 1024) return -1;
            uint8_t *nt = realloc(p->tx, cap);
            if (!nt) return -1;
            p->tx     = nt;
            p->tx_cap = cap;
        }
    }
    memcpy(p->tx + p->tx_len, buf, len);
    // Once the MSE handshake completes every byte we queue is RC4-encrypted
    // (encrypt-at-queue is identical to encrypt-at-send: both consume the
    // keystream in the same order, and a partially flushed tx buffer is
    // never re-encrypted). Handshake bytes were queued while mse_active was
    // false and go out raw -- the encrypted request is already ciphertext.
    if (p->mse_active && p->mse.rc4_selected)
        mse_rc4_crypt(&p->mse.send_rc4, p->tx + p->tx_len,
                      p->tx + p->tx_len, len);
    p->tx_len += len;
    return 0;
}

int peer_nb_queue_keepalive(peer_nb *p) {
    static const uint8_t ka[4] = {0, 0, 0, 0};
    return nb_tx_append(p, ka, sizeof(ka));
}

int peer_nb_queue(peer_nb *p, uint8_t id, const void *payload, uint32_t plen) {
    uint8_t hdr[5];
    uint32_t len = htonl(1 + plen);
    memcpy(hdr, &len, 4);
    hdr[4] = id;
    if (nb_tx_append(p, hdr, 5) != 0) return -1;
    if (plen && nb_tx_append(p, payload, plen) != 0) return -1;
    return 0;
}

int peer_nb_flush(peer_nb *p) {
    if (p->utp) {
        if (p->tx_head < p->tx_len) {
            int n = utp_nb_write((utp_nb_sess *)p->utp,
                                 p->tx + p->tx_head,
                                 (int)(p->tx_len - p->tx_head));
            if (n < 0) return -1;
            if (n > 0) p->tx_head += (size_t)n;
        }
        if (p->tx_head >= p->tx_len) p->tx_head = p->tx_len = 0;
        return 0;
    }
    while (p->tx_head < p->tx_len) {
        // Cap each send at 32 KiB: libnx marshals one bsd IPC per call and
        // oversized buffers stall/fail under the socket transfer-memory limit
        // (pipensx pattern). Request traffic is tiny; the cap only matters
        // for the rare deep pipeline flush.
        size_t chunk = p->tx_len - p->tx_head;
        if (chunk > 32 * 1024) chunk = 32 * 1024;
        ssize_t n = send(p->sock, p->tx + p->tx_head, chunk, 0);
        if (n > 0) {
            p->tx_head += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
        return -1;
    }
    p->tx_head = p->tx_len = 0;
    return 0;
}

bool peer_nb_tx_pending(const peer_nb *p) {
    return p->tx_head < p->tx_len;
}

int peer_nb_send_handshake(peer_nb *p, const uint8_t info_hash[20],
                           const uint8_t peer_id[20]) {
    if (p->mse_want) {
        // MSE first: emit pubA and ride the 68-byte BT handshake inside the
        // encrypted request once the responder's pubB arrives. Plaintext is
        // only retried after the handshake proves the peer is not MSE.
        uint8_t ia[HANDSHAKE_LEN];
        ia[0] = 19;
        memcpy(ia + 1, "BitTorrent protocol", 19);
        memset(ia + 20, 0, 8);
        ia[25] = 0x10;   // BEP 10 extension bit (we speak ut_pex)
        memcpy(ia + 28, info_hash, 20);
        memcpy(ia + 48, peer_id, 20);

        uint8_t out[MSE_DH_LEN];
        size_t out_len = 0;
        mse_peer_start(&p->mse, info_hash, ia, HANDSHAKE_LEN, out, &out_len);
        return nb_tx_append(p, out, out_len);
    }
    uint8_t hs[HANDSHAKE_LEN];
    hs[0] = 19;
    memcpy(hs + 1, "BitTorrent protocol", 19);
    memset(hs + 20, 0, 8);
    hs[25] = 0x10;   // BEP 10 extension bit (we speak ut_pex)
    memcpy(hs + 28, info_hash, 20);
    memcpy(hs + 48, peer_id, 20);
    return nb_tx_append(p, hs, HANDSHAKE_LEN);
}

int peer_nb_recv_handshake(peer_nb *p, const uint8_t info_hash[20]) {
    if (p->rx_len - p->rx_off < HANDSHAKE_LEN) {
        nb_compact(p);
        return 0;  // not all 68 bytes yet
    }
    const uint8_t *hs = p->rx + p->rx_off;
    if (hs[0] != 19 || memcmp(hs + 1, "BitTorrent protocol", 19) != 0) return -1;
    if (memcmp(hs + 28, info_hash, 20) != 0) return -1;  // different torrent
    p->rx_off += HANDSHAKE_LEN;
    p->handshaked = true;
    p->ext_ok = (hs[25] & 0x10) != 0;
    nb_compact(p);
    return 1;
}

int peer_nb_queue_ext(peer_nb *p, uint8_t ext_id, const void *payload,
                      uint32_t plen) {
    uint8_t hdr[6];
    uint32_t len = htonl(2 + plen);
    memcpy(hdr, &len, 4);
    hdr[4] = MSG_EXTENDED;
    hdr[5] = ext_id;
    if (nb_tx_append(p, hdr, 6) != 0) return -1;
    if (plen && nb_tx_append(p, payload, plen) != 0) return -1;
    return 0;
}

int peer_nb_queue_ext_handshake(peer_nb *p) {
    // d1:md6:ut_pexi1eee -- advertise "m": { "ut_pex": 1 }
    static const char ehs[] = "d1:md6:ut_pexi1eee";
    return peer_nb_queue_ext(p, 0, ehs, sizeof(ehs) - 1);
}
