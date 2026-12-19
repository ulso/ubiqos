#ifndef UBIQOS_SSHD_H
#define UBIQOS_SSHD_H

// What sshd.c and sftp.c share: the wire's types, one connection, and the few
// calls sftp.c makes on the channel it is given.

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "../../common/ubiqos_abi.h"

#include "mbedtls/gcm.h"
#include "mbedtls/sha256.h"

// --- WRITING AND READING THE WIRE'S TYPES -----------------------------------
//
// SSH has four: a byte, a uint32 big-endian, a string with its length in front
// (which is also how opaque blobs travel), and an mpint -- see w_mpint in
// sshd.c. SFTP adds a uint64 and is otherwise the same.

typedef struct { uint8_t *b; uint32_t cap, n; bool over; } wr_t;

static inline void w_raw(wr_t *w, const void *p, uint32_t n) {
    if (n > w->cap - w->n) { w->over = true; return; }
    memcpy(w->b + w->n, p, n);
    w->n += n;
}
static inline void w_byte(wr_t *w, uint8_t v) { w_raw(w, &v, 1); }
static inline void w_u32(wr_t *w, uint32_t v) {
    const uint8_t b[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v };
    w_raw(w, b, 4);
}
static inline void w_strn(wr_t *w, const void *p, uint32_t n) { w_u32(w, n); w_raw(w, p, n); }
static inline void w_str(wr_t *w, const char *s) { w_strn(w, s, (uint32_t)strlen(s)); }

typedef struct { const uint8_t *b; uint32_t n, at; bool over; } rd_t;

static inline uint8_t r_byte(rd_t *r) {
    if (r->at >= r->n) { r->over = true; return 0; }
    return r->b[r->at++];
}
static inline uint32_t r_u32(rd_t *r) {
    if (r->n - r->at < 4) { r->over = true; r->at = r->n; return 0; }
    const uint8_t *p = r->b + r->at;
    r->at += 4;
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
// The string stays where it is; nothing is copied. The length is compared with
// what is left rather than added to where we are: it is the client's number,
// and an addition could wrap.
static inline const uint8_t *r_str(rd_t *r, uint32_t *len) {
    const uint32_t n = r_u32(r);
    if (r->over || n > r->n - r->at) { r->over = true; *len = 0; return r->b; }
    const uint8_t *p = r->b + r->at;
    r->at += n;
    *len = n;
    return p;
}
static inline bool r_is(const uint8_t *p, uint32_t n, const char *s) {
    return n == strlen(s) && memcmp(p, s, n) == 0;
}

// --- ONE CONNECTION ---------------------------------------------------------

// The most channel data in one packet, either way. Eight sectors: the card is
// read in pieces of this, and a piece that is not whole sectors is read twice.
#define DATA_MAX   4096u
// And the packet around it: length, padding length, message and channel
// numbers, the string's length, up to 19 bytes of padding, and the tag.
#define PKT_MAX    (DATA_MAX + 64u)
#define RX_HEAD    8u                    // see open_packet
#define RX_CAP     (RX_HEAD + PKT_MAX + 1024u)
#define TX_CAP     (PKT_MAX + 2048u)
// Room that must be left in tx before a packet from the client is looked at:
// more than any answer to one, the key exchange's 1.4 kB included.
#define TX_ANSWER  1600u

// The shell's input queue, and the window it is. See "typed input" in sshd.c.
#define SHELL_QUEUE 2048u

enum { ST_VERSION, ST_KEXINIT, ST_ECDH, ST_NEWKEYS, ST_AUTH, ST_SESSION };
enum { CH_NONE, CH_OPEN, CH_SHELL, CH_SFTP };

typedef struct sftp sftp_t;

typedef struct {
    int32_t  sock;
    uint8_t  state;
    uint8_t  kex_alg;
    bool     enc_in, enc_out;
    bool     gone;                  // finished with, for whatever reason
    uint32_t since;                 // when this state began, for the timeouts
    uint32_t heard;                 // when the client last said anything at all
    uint32_t seq_in;
    uint8_t  tries;                 // wrong passwords
    bool     refuse;                // one is waiting to be answered, at:
    uint32_t refuse_at;

    mbedtls_gcm_context gcm_in, gcm_out;
    uint8_t  iv_in[12], iv_out[12];
    uint8_t  session_id[32];

    // The channel. One at a time, and another when that one has closed.
    uint8_t  chan;                  // CH_*
    uint32_t chan_ours;             // our number for it; never used twice
    uint32_t chan_id;               // the client's
    uint32_t chan_window;           // how much it will take before saying more
    uint32_t chan_packet;           // and how much at a time
    bool     chan_eof;              // it has no more to send

    // What has arrived on the channel and not been taken yet. The window is
    // exactly the room there is here, so a client that keeps to it always
    // fits; credit is what has been taken and not yet given back to it.
    uint8_t *inq;
    uint32_t inq_cap, inq_at, inq_n, credit;

    // The shell.
    int32_t  pair, shell_pid;
    uint32_t idle;
    uint32_t size_rows, size_cols;
    bool     size_pending;
    bool     intr_echo;
    uint32_t lat_fed, lat_n, lat_sum, lat_max, st_out;

    sftp_t  *sftp;

    // The socket's two sides. rx holds whatever has arrived, from rx_at; tx
    // what is sealed and not yet taken by the network.
    uint32_t rx_at, rx_n;
    uint32_t tx_at, tx_n;
    uint32_t tx_stuck;              // since when nothing has gone out; 0 for never
    uint8_t  rx[RX_CAP];
    uint8_t  tx[TX_CAP];

    // The exchange hash covers both sides' version line and KEXINIT, the client's
    // first, so it is begun as those arrive and only ours waits. What the client
    // says may be long -- 2.7 kB from sshj, which names everything it can do --
    // and need not be kept for it. All this is over when there are keys, and
    // there is no channel until after that.
    union {
        struct {
            mbedtls_sha256_context said;
            uint32_t ours_n;
            uint8_t  ours[384];
        } kex;
        uint8_t shellq[SHELL_QUEUE];
    } u;
} conn_t;

// --- WHAT SFTP.C CALLS -------------------------------------------------------

// How much channel data could be sent this moment: the client's window, its
// packet size and the room in tx all have a say. Zero means ask again.
uint32_t chan_room(const conn_t *c);
bool     chan_send(conn_t *c, const void *p, uint32_t n);
// The queue: n bytes at its head, and done with the first n of them.
static inline const uint8_t *inq_ptr(const conn_t *c) { return c->inq + c->inq_at; }
static inline uint32_t inq_have(const conn_t *c) { return c->inq_n - c->inq_at; }
void     inq_take(conn_t *c, uint32_t n);

// --- WHAT SSHD.C CALLS -------------------------------------------------------

// A channel becomes an SFTP session: it gets a queue of its own, which is why
// this may fail -- the memory is asked for here and not before.
bool sftp_start(conn_t *c);
// Do what can be done now. True if anything moved.
bool sftp_step(conn_t *c);
// Asked when sftp_step moved nothing: is that because everything has been
// answered? Then the client's EOF can be answered with ours. Half a request in
// the queue does not count against it -- after an EOF the rest never comes.
bool sftp_idle(const conn_t *c);
void sftp_end(conn_t *c);

#endif
