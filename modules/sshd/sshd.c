// The curve's own constants have to be readable to be printed, and mbedTLS
// hides them behind MBEDTLS_PRIVATE. This is the sanctioned way in, and it is
// here for the self-test and nothing else.
#define MBEDTLS_ALLOW_PRIVATE_ACCESS

#include <stdio.h>

#include "sshd.h"

#include "mbedtls/bignum.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/ecdsa.h"
#include "mbedtls/ecp.h"
#include "mbedtls/entropy.h"
#include "mbedtls/md.h"
#include "mbedtls/sha256.h"
#include "../../third_party/mlkem768/api.h"

// sshd -- a shell and the files, over SSH.
//
//   sshd [port]     answer on 22, or where you say
//
// netcon gave the board a shell over TCP and said out loud what it was: no
// encryption, no password, and therefore the USB cable only. This is the same
// shell with the other half done. What it carries is the same pipe pair into
// the ordinary `sh`; what is new is everything between the socket and that.
//
// WHAT IT IMPLEMENTS, and no more:
//
//   kex           mlkem768x25519-sha256, and curve25519-sha256 for a client
//                 without it
//   host key      ecdsa-sha2-nistp256
//   cipher        aes256-gcm@openssh.com, both directions
//   auth          password, checked against the key store
//   channel       one session at a time on each connection: a shell, with a
//                 pty the client asks for, or the sftp subsystem -- sftp.c
//
// One of each, because a second choice is a second thing to get wrong and
// every OpenSSH client made this decade offers all five. A client that offers
// none of them is told which is missing rather than left to guess. The key
// exchange is the exception: two, so that a client from before post-quantum
// cryptography still gets in, and one that has it is not warned about "store
// now, decrypt later" -- a recording of today's session opened by a quantum
// computer later. ML-KEM-768 is PQClean's, in third_party/mlkem768.
//
// NOT Ed25519, which everybody's keys are: mbedTLS has no Edwards curves at
// all, so neither the host key nor a client key can be one. The host key is
// ECDSA P-256, which every client accepts.
//
// WHAT THIS IS NOT: an audited SSH server. It is some two thousand lines written
// against the RFCs by two people who wanted a prompt over the air. The
// cryptography underneath is mbedTLS and the randomness is the chip's own
// generator, but the protocol around them is ours, and a protocol is where SSH
// servers have historically gone wrong. Put it on your own network. Do not put
// it on the internet.

// The process's own area: its thread-local storage at the bottom, about a
// kilobyte, and its stack. It was 48 kB, which nothing measured. Measured on
// the Feather STM32F405 -- the pool zeroed over the J-Link before boot, then
// an ML-KEM-768 + X25519 exchange, an ECDSA signature and a password check --
// the stack reached 15.7 kB deep. 32 kB is twice that; the H5's PSPLIM would
// catch it if a session went deeper, and the F405 has nothing that would.
UBIQOS_MEM_SIZE(32768);
// The C library's heap, taken in one piece at the first malloc. It was 192 kB,
// which in PSRAM cost nothing; on a board without PSRAM it is SRAM, and on the
// NUCLEO-H563ZI it left 27 kB for everything else, so a pipe in an ssh session
// had no room for its second command. Measured there after a login and a
// session, the heap's high-water mark was 2800 bytes: sshd's large state is
// not in it, but in blocks of the kernel's, one to a client. It was 64 kB, twenty times that, until the Feather STM32F405, whose
// whole pool is 99 kB: with the 48 kB above it would not start at all. Then 16
// kB, of which a key exchange used about 2 kB there; now 8, nearly three times
// the most ever seen. Running out is a malloc that answers NULL and a session
// that ends, not memory written over -- which is why this can be cut closer
// than the stack above, where an overflow on the F405 is caught by nothing.
// Each client beyond the first keeps about 700 bytes here, its two AES keys.
uint32_t ubiqos_heap_bytes = 8u * 1024u;

#define DEFAULT_PORT 22
#define NET_WAIT_S   30

#define KEY_HOST     "ssh.hostkey"
#define KEY_PASSWORD "ssh.password"

// SSH message numbers, of which this speaks a dozen.
#define MSG_DISCONNECT      1
#define MSG_IGNORE          2
#define MSG_UNIMPLEMENTED   3
#define MSG_DEBUG           4
#define MSG_SERVICE_REQUEST 5
#define MSG_SERVICE_ACCEPT  6
#define MSG_KEXINIT         20
#define MSG_NEWKEYS         21
#define MSG_KEX_ECDH_INIT   30
#define MSG_KEX_ECDH_REPLY  31
#define MSG_USERAUTH_REQUEST 50
#define MSG_USERAUTH_FAILURE 51
#define MSG_USERAUTH_SUCCESS 52
#define MSG_USERAUTH_BANNER  53
#define MSG_GLOBAL_REQUEST   80
#define MSG_REQUEST_FAILURE  82
#define MSG_CHANNEL_OPEN     90
#define MSG_CHANNEL_OPEN_CONFIRMATION 91
#define MSG_CHANNEL_OPEN_FAILURE 92
#define MSG_CHANNEL_WINDOW_ADJUST 93
#define MSG_CHANNEL_DATA     94
#define MSG_CHANNEL_EOF      96
#define MSG_CHANNEL_CLOSE    97
#define MSG_CHANNEL_REQUEST  98
#define MSG_CHANNEL_SUCCESS  99
#define MSG_CHANNEL_FAILURE  100

static const char VERSION[] = "SSH-2.0-UbiqOS";

static void say(const char *s) { ubiqos_write_str(UBIQOS_STDOUT, s); }

// `sshd -d` prints the numbers the exchange is built from, so that a client
// which disagrees can be compared with rather than guessed at. It prints an
// ephemeral secret, which is why it is not the default: the handshake it
// belongs to is the one being debugged and no other.
static bool debugging;

static void say_hex(const char *what, const uint8_t *p, uint32_t n) {
    if (!debugging) return;
    static const char hex[] = "0123456789abcdef";
    ubiqos_line_t l;
    ubiqos_line_reset(&l);
    ubiqos_line_str(&l, what);
    ubiqos_line_str(&l, " ");
    for (uint32_t i = 0; i < n; i++) {
        const char two[3] = { hex[p[i] >> 4], hex[p[i] & 15], 0 };
        ubiqos_line_str(&l, two);
        if ((i % 32) == 31 || i + 1 == n) {
            ubiqos_line_str(&l, "\r\n");
            ubiqos_line_flush(UBIQOS_STDOUT, &l);
            ubiqos_line_reset(&l);
            ubiqos_line_str(&l, "     ");
        }
    }
    ubiqos_line_flush(UBIQOS_STDOUT, &l);
}

static void say_num(const char *what, int32_t n) {
    ubiqos_line_t l;
    ubiqos_line_reset(&l);
    ubiqos_line_str(&l, what);
    ubiqos_line_str(&l, " ");
    if (n < 0) { ubiqos_line_str(&l, "-"); n = -n; }
    ubiqos_line_u32(&l, (uint32_t)n);
    ubiqos_line_str(&l, "\r\n");
    ubiqos_line_flush(UBIQOS_STDOUT, &l);
}

// An mpint -- a big-endian number whose top bit must not be mistaken for a
// sign, so a zero byte goes in front when it would be.
static void w_mpint(wr_t *w, const uint8_t *be, uint32_t n) {
    uint32_t i = 0;
    while (i < n && !be[i]) i++;                 // no leading zeroes
    if (i == n) { w_u32(w, 0); return; }         // the number is zero
    const bool sign = (be[i] & 0x80u) != 0;      // would read as negative
    w_u32(w, (n - i) + (sign ? 1u : 0u));
    if (sign) w_byte(w, 0);
    w_raw(w, be + i, n - i);
}

// Is this name one of the comma-separated ones the client listed?
static bool listed(const uint8_t *list, uint32_t n, const char *want) {
    const uint32_t w = (uint32_t)strlen(want);
    uint32_t i = 0;
    while (i < n) {
        uint32_t j = i;
        while (j < n && list[j] != ',') j++;
        if (j - i == w && memcmp(list + i, want, w) == 0) return true;
        i = j + 1;
    }
    return false;
}

// --- THE CONNECTION ---------------------------------------------------------
//
// Nothing here waits. Everything about a connection is in its conn_t, every
// pass of the main loop does for each one what can be done at that moment, and
// so a client in the middle of a key exchange, or a copy, or gone quiet with a
// packet half sent, holds nobody else up. It used to be one client at a time,
// with every read a wait, and then an sshfs mount would have been the end of
// logging in.

static mbedtls_entropy_context entropy;
static mbedtls_ctr_drbg_context drbg;

static int trng_source(void *data, unsigned char *out, size_t len, size_t *olen) {
    (void)data;
    uint8_t raw[64];
    size_t n = 0;
    while (n < len) {
        const int32_t got = ubiqos_random_trng(raw, sizeof raw);
        if (got < 8) return MBEDTLS_ERR_ENTROPY_SOURCE_FAILED;
        for (int32_t i = 0; i + 8 <= got && n < len; i += 8) {
            uint8_t b = 0;
            for (int k = 0; k < 8; k++) b ^= raw[i + k];
            out[n++] = b;                     // eight bytes folded into one
        }
    }
    *olen = n;
    return 0;
}

// mbedTLS makes keys with a random number generator and nothing else, and the
// host key must be the SAME key every time this starts. So the derived seed is
// turned into a generator: SHA-256 of the seed and a counter, which is as
// deterministic as the seed and looks like nothing in particular. It is used
// for the host key and never for anything that must be unpredictable.
typedef struct { uint8_t seed[32]; uint32_t counter; } det_t;

static int det_random(void *ctx, unsigned char *out, size_t len) {
    det_t *d = (det_t *)ctx;
    while (len) {
        uint8_t block[32];
        const uint8_t c[4] = { (uint8_t)(d->counter >> 24), (uint8_t)(d->counter >> 16),
                               (uint8_t)(d->counter >> 8), (uint8_t)d->counter };
        mbedtls_sha256_context h;
        mbedtls_sha256_init(&h);
        mbedtls_sha256_starts(&h, 0);
        mbedtls_sha256_update(&h, d->seed, sizeof d->seed);
        mbedtls_sha256_update(&h, c, sizeof c);
        mbedtls_sha256_finish(&h, block);
        mbedtls_sha256_free(&h);
        d->counter++;
        const size_t take = len < sizeof block ? len : sizeof block;
        memcpy(out, block, take);
        out += take;
        len -= take;
    }
    return 0;
}

static uint32_t tx_free(const conn_t *c) { return TX_CAP - (c->tx_n - c->tx_at); }

// What is in tx goes to the network as fast as the network takes it. A client
// that has taken nothing for half a minute has gone in every way that matters.
static bool tx_flush(conn_t *c) {
    bool moved = false;
    while (c->tx_at < c->tx_n) {
        const int32_t r = ubiqos_sock_send(c->sock, c->tx + c->tx_at, c->tx_n - c->tx_at);
        if (r < 0) { c->gone = true; return true; }
        if (r == 0) {
            const uint32_t now = ubiqos_ticks_now() | 1u;
            if (!c->tx_stuck) c->tx_stuck = now;
            else if (now - c->tx_stuck > 30000) {
                if (debugging) say_num("sshd: nothing sent for 30 s; TCP state", ubiqos_sock_state(c->sock));
                c->gone = true;
            }
            return moved;
        }
        c->tx_at += (uint32_t)r;
        c->tx_stuck = 0;
        moved = true;
    }
    c->tx_at = c->tx_n = 0;
    return moved;
}

static uint8_t *tx_take(conn_t *c, uint32_t n) {
    if (n > tx_free(c)) {                        // everyone asks for room first
        say("sshd: no room for a packet -- ending the session\r\n");
        c->gone = true;
        return NULL;
    }
    if (n > TX_CAP - c->tx_n) {
        memmove(c->tx, c->tx + c->tx_at, c->tx_n - c->tx_at);
        c->tx_n -= c->tx_at;
        c->tx_at = 0;
    }
    uint8_t *p = c->tx + c->tx_n;
    c->tx_n += n;
    return p;
}

// The nonce is the derived IV with its last eight bytes counting packets. It
// must never repeat under one key, which is the whole reason it is here and
// not folded into the send.
static void bump(uint8_t iv[12]) {
    for (int i = 11; i >= 4; i--) if (++iv[i]) break;
}

// One packet out: length, padding length, the payload -- in two parts, so that
// a file's bytes are copied once -- and random padding. Plain until NEWKEYS,
// and after it the length is the only thing still in the clear: GCM
// authenticates it as additional data rather than hiding it.
static bool send_parts(conn_t *c, const void *a, uint32_t an, const void *d, uint32_t dn) {
    if (c->gone) return false;
    const uint32_t n = an + dn;
    const uint32_t block = c->enc_out ? 16u : 8u;
    uint32_t pad = block - ((c->enc_out ? (1 + n) : (4 + 1 + n)) % block);
    if (pad < 4) pad += block;
    const uint32_t len = 1 + n + pad;

    uint8_t *p = tx_take(c, 4 + len + (c->enc_out ? 16u : 0u));
    if (!p) return false;
    p[0] = (uint8_t)(len >> 24); p[1] = (uint8_t)(len >> 16);
    p[2] = (uint8_t)(len >> 8);  p[3] = (uint8_t)len;
    p[4] = (uint8_t)pad;
    memcpy(p + 5, a, an);
    if (dn) memcpy(p + 5 + an, d, dn);
    if (mbedtls_ctr_drbg_random(&drbg, p + 5 + n, pad) != 0) { c->gone = true; return false; }
    if (!c->enc_out) return true;

    if (mbedtls_gcm_crypt_and_tag(&c->gcm_out, MBEDTLS_GCM_ENCRYPT, len,
                                  c->iv_out, sizeof c->iv_out, p, 4,
                                  p + 4, p + 4, 16, p + 4 + len) != 0) { c->gone = true; return false; }
    bump(c->iv_out);
    return true;
}

static bool send_packet(conn_t *c, const uint8_t *pl, uint32_t n) { return send_parts(c, pl, n, NULL, 0); }

// Take what has arrived. True if anything had.
static bool rx_fill(conn_t *c) {
    if (c->rx_at == c->rx_n) c->rx_at = c->rx_n = RX_HEAD;
    else if (RX_CAP - c->rx_at < PKT_MAX) {
        memmove(c->rx + RX_HEAD, c->rx + c->rx_at, c->rx_n - c->rx_at);
        c->rx_n -= c->rx_at - RX_HEAD;
        c->rx_at = RX_HEAD;
    }
    if (c->rx_n == RX_CAP) return false;
    const int32_t r = ubiqos_sock_recv(c->sock, c->rx + c->rx_n, RX_CAP - c->rx_n);
    if (r < 0) { c->gone = true; return false; }
    if (r == 0) return false;
    c->rx_n += (uint32_t)r;
    c->heard = ubiqos_ticks_now();
    return true;
}

// The next whole packet in rx, opened: its payload, which stays where it is
// until rx_fill is called again. NULL when there is none yet.
//
// It is decrypted where it lies. mbedTLS allows that only if what comes out
// trails what goes in by eight bytes, which is what RX_HEAD is for: the four
// bytes of length and whatever was in front of them are written over, and both
// have been read by then.
static const uint8_t *open_packet(conn_t *c, uint32_t *out_len) {
    const uint32_t have = c->rx_n - c->rx_at;
    if (have < 4) return NULL;
    uint8_t *p = c->rx + c->rx_at;
    const uint32_t len = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
    if (len < 8 || len > PKT_MAX - 20 || (c->enc_in && len % 16u)) {
        say("sshd: a packet of an impossible length -- ending the session\r\n");
        c->gone = true;
        return NULL;
    }
    const uint32_t all = 4 + len + (c->enc_in ? 16u : 0u);
    if (have < all) return NULL;

    uint8_t *plain = p + 4;
    if (c->enc_in) {
        plain = p + 4 - RX_HEAD;
        if (mbedtls_gcm_auth_decrypt(&c->gcm_in, len, c->iv_in, sizeof c->iv_in, p, 4,
                                     p + 4 + len, 16, p + 4, plain) != 0) {
            say("sshd: a packet did not decrypt -- ending the session\r\n");
            c->gone = true;
            return NULL;
        }
        bump(c->iv_in);
    }
    c->rx_at += all;
    c->seq_in++;
    const uint32_t pad = plain[0];
    if (pad + 1 >= len) { c->gone = true; return NULL; }     // nothing in it at all
    *out_len = len - pad - 1;
    return plain + 1;
}

static void enter(conn_t *c, uint8_t state) {
    c->state = state;
    c->since = ubiqos_ticks_now();
}

static void disconnect(conn_t *c, uint32_t reason, const char *why) {
    uint8_t b[256];
    wr_t w = { b, sizeof b, 0, false };
    w_byte(&w, MSG_DISCONNECT);
    w_u32(&w, reason);
    w_str(&w, why);
    w_str(&w, "");
    send_packet(c, b, w.n);
    tx_flush(c);
    c->gone = true;
}

// --- THE HOST KEY -----------------------------------------------------------
//
// It lives in the key store, which means the store must be unlocked before
// this program will run: a host key on the card is a host key anybody holding
// the card can impersonate the board with. The first run makes one and keeps
// it, so the fingerprint a client remembers goes on being right.

static mbedtls_ecp_group host_grp;
static mbedtls_mpi host_d;
static mbedtls_ecp_point host_q;

static bool host_key_load(void) {
    mbedtls_ecp_group_init(&host_grp);
    mbedtls_mpi_init(&host_d);
    mbedtls_ecp_point_init(&host_q);
    if (mbedtls_ecp_group_load(&host_grp, MBEDTLS_ECP_DP_SECP256R1) != 0) return false;

    ubiqos_keyreq_t r;
    memset(&r, 0, sizeof r);
    if (ubiqos_key_op(UBIQOS_KEY_OP_STATE, &r) != (int32_t)UBIQOS_KEYS_OPEN) {
        say("sshd: the key store is locked -- 'key unlock' first.\r\n"
            "      The host key comes from it, so that a stolen card cannot be\r\n"
            "      used to impersonate this board.\r\n");
        return false;
    }

    // The host key is DERIVED, not stored. The store never hands a value back
    // -- that is its whole promise -- so instead the kernel gives thirty-two
    // bytes of HMAC over the key that opens it, under a label of our choosing.
    // Same board and same passphrase, same key, for ever; nothing on the card,
    // nothing in a file, and nothing to read out of the store.
    strcpy(r.name, KEY_HOST);
    if (ubiqos_key_op(UBIQOS_KEY_OP_DERIVE, &r) != 0 || r.len != 32) {
        say("sshd: the key store would not derive a host key\r\n");
        return false;
    }

    // Through mbedTLS's own key generation rather than by hand: it is what
    // knows that a private key is a number below the curve's order, and it
    // rejects and retries until it has one. Given a deterministic generator it
    // lands on the same key every time.
    det_t det;
    memcpy(det.seed, r.value, sizeof det.seed);
    det.counter = 0;
    memset(r.value, 0, sizeof r.value);
    const int rc = mbedtls_ecp_gen_keypair(&host_grp, &host_d, &host_q, det_random, &det);
    memset(&det, 0, sizeof det);
    return rc == 0;
}


// A P-256 signature over the bytes 00..1f, made by OpenSSL on a desktop. If
// the board cannot verify THIS, the fault is in the board's arithmetic and not
// in anything the protocol does with it.
static const uint8_t test_q[65] = {
    0x04, 0x23, 0x3b, 0x04, 0x72, 0x7e, 0xb8, 0x8f, 0x66, 0x9a, 0x93, 0x8e, 0xab, 0x6b, 0x7c, 0xfd,
    0xa3, 0xde, 0x9e, 0x9d, 0x2a, 0x2f, 0x8e, 0xfd, 0x20, 0x6d, 0x41, 0x66, 0xeb, 0x86, 0x53, 0x3f,
    0xdd, 0xff, 0xe3, 0xbb, 0x23, 0xdb, 0xf7, 0x0d, 0xee, 0xf6, 0xe9, 0x27, 0xf1, 0x54, 0xc4, 0x48,
    0xb7, 0x87, 0xbd, 0x39, 0x40, 0x41, 0x15, 0xfa, 0x79, 0x93, 0x3a, 0x26, 0x79, 0xaa, 0xf3, 0x7b,
    0x48,
};
static const uint8_t test_r[32] = {
    0x91, 0xd3, 0x7e, 0x73, 0xc0, 0x97, 0xd1, 0xd0, 0x3f, 0xe4, 0x25, 0x1a, 0xdb, 0x0d, 0xba, 0xd6,
    0x67, 0x73, 0xed, 0x1b, 0x9f, 0x86, 0x1b, 0xaf, 0x39, 0x00, 0x27, 0x78, 0x00, 0x00, 0x4b, 0x4e,
};
static const uint8_t test_s[32] = {
    0xb6, 0xd7, 0xfb, 0xd6, 0xe8, 0xe9, 0xaf, 0x24, 0xb1, 0xca, 0x68, 0xb7, 0xe0, 0xa1, 0x76, 0xc8,
    0x07, 0x8a, 0x7e, 0x02, 0xbc, 0xb3, 0x9a, 0x55, 0x6d, 0xc9, 0x16, 0x30, 0x81, 0x74, 0x3b, 0xb7,
};

// The same arithmetic with a key that is written down here, so that it can be
// run on a board whose key store is locked -- and so that the public half can
// be worked out independently. `sshd -t` does this and stops.
static const uint8_t fixed_d[32] = {
    0x0c, 0x28, 0xfc, 0xa3, 0x86, 0xc7, 0xa2, 0x27, 0x60, 0x0b, 0x2f, 0xe5, 0x0b, 0x7c, 0xae, 0x11,
    0xec, 0x86, 0xd3, 0xbf, 0x1f, 0xbe, 0x47, 0x1b, 0xe8, 0x98, 0x27, 0xe1, 0x9d, 0x72, 0xaa, 0x1d,
};

static void crypto_selftest(void) {
    mbedtls_ecp_group grp;
    mbedtls_mpi d, r, s;
    mbedtls_ecp_point q;
    mbedtls_ecp_group_init(&grp);
    mbedtls_mpi_init(&d); mbedtls_mpi_init(&r); mbedtls_mpi_init(&s);
    mbedtls_ecp_point_init(&q);

    say_num("load", mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_SECP256R1));
    say_num("read d", mbedtls_mpi_read_binary(&d, fixed_d, sizeof fixed_d));
    uint8_t out[32];
    mbedtls_mpi_write_binary(&d, out, sizeof out);
    say_hex("d back", out, sizeof out);

    say_num("d*G", mbedtls_ecp_mul(&grp, &q, &d, &grp.G, mbedtls_ctr_drbg_random, &drbg));
    uint8_t qb[65];
    size_t qlen = 0;
    mbedtls_ecp_point_write_binary(&grp, &q, MBEDTLS_ECP_PF_UNCOMPRESSED, &qlen, qb, sizeof qb);
    say_hex("Q", qb, (uint32_t)qlen);

    // The hash itself, printed, because a constant filled in by a loop is the
    // kind of thing a relocated module can get wrong without saying so.
    uint8_t h[32];
    for (int i = 0; i < 32; i++) h[i] = (uint8_t)i;
    say_hex("h", h, sizeof h);

    say_num("sign", mbedtls_ecdsa_sign(&grp, &r, &s, &d, h, sizeof h,
                                       mbedtls_ctr_drbg_random, &drbg));
    uint8_t rb[32], sb[32];
    mbedtls_mpi_write_binary(&r, rb, sizeof rb);
    mbedtls_mpi_write_binary(&s, sb, sizeof sb);
    say_hex("r", rb, sizeof rb);
    say_hex("s", sb, sizeof sb);
    say_num("verify our own", mbedtls_ecdsa_verify(&grp, h, sizeof h, &q, &r, &s));

    say_hex("foreign Q", test_q, sizeof test_q);
    say_hex("foreign r", test_r, sizeof test_r);
    mbedtls_ecp_point tq;
    mbedtls_mpi tr, ts;
    mbedtls_ecp_point_init(&tq);
    mbedtls_mpi_init(&tr); mbedtls_mpi_init(&ts);
    say_num("read foreign point", mbedtls_ecp_point_read_binary(&grp, &tq, test_q, sizeof test_q));
    mbedtls_mpi_read_binary(&tr, test_r, sizeof test_r);
    mbedtls_mpi_read_binary(&ts, test_s, sizeof test_s);
    say_num("verify foreign", mbedtls_ecdsa_verify(&grp, h, sizeof h, &tq, &tr, &ts));
}

// Does this key pair agree with itself? Signing and verifying the same fixed
// hash on the board settles what no amount of reading can: whether the public
// half published in K_S belongs to the private half that signs, and whether
// mbedTLS's ECDSA works at all in a module. Printed so that the same numbers
// can be checked against another implementation off the board.
static void host_key_selftest(void) {
    if (!debugging) return;
    uint8_t h[32];
    for (int i = 0; i < 32; i++) h[i] = (uint8_t)i;

    mbedtls_mpi r, s;
    mbedtls_mpi_init(&r);
    mbedtls_mpi_init(&s);
    const int rc1 = mbedtls_ecdsa_sign(&host_grp, &r, &s, &host_d, h, sizeof h,
                                       mbedtls_ctr_drbg_random, &drbg);
    const int rc2 = mbedtls_ecdsa_verify(&host_grp, h, sizeof h, &host_q, &r, &s);
    say_num("selftest: sign", rc1);
    say_num("selftest: verify (0 is good)", rc2);

    uint8_t rb[32], sb[32], q[65];
    size_t qlen = 0;
    mbedtls_mpi_write_binary(&r, rb, sizeof rb);
    mbedtls_mpi_write_binary(&s, sb, sizeof sb);
    mbedtls_ecp_point_write_binary(&host_grp, &host_q, MBEDTLS_ECP_PF_UNCOMPRESSED,
                                   &qlen, q, sizeof q);
    say_hex("selftest Q", q, (uint32_t)qlen);

    // The curve as this build has it. A group whose order is not the real one
    // signs and verifies perfectly well against itself and against nobody else.
    uint8_t num[48];
    if (mbedtls_mpi_write_binary(&host_grp.N, num, 32) == 0) say_hex("selftest N", num, 32);
    if (mbedtls_mpi_write_binary(&host_grp.P, num, 32) == 0) say_hex("selftest P", num, 32);
    if (mbedtls_mpi_write_binary(&host_grp.G.X, num, 32) == 0) say_hex("selftest Gx", num, 32);

    // And a signature from another implementation, verified here.
    {
        mbedtls_ecp_point tq;
        mbedtls_mpi tr, ts;
        mbedtls_ecp_point_init(&tq);
        mbedtls_mpi_init(&tr);
        mbedtls_mpi_init(&ts);
        int rc = mbedtls_ecp_point_read_binary(&host_grp, &tq, test_q, sizeof test_q);
        say_num("selftest: reading a foreign point", rc);
        mbedtls_mpi_read_binary(&tr, test_r, sizeof test_r);
        mbedtls_mpi_read_binary(&ts, test_s, sizeof test_s);
        rc = mbedtls_ecdsa_verify(&host_grp, h, sizeof h, &tq, &tr, &ts);
        say_num("selftest: a foreign signature (0 is good)", rc);
        mbedtls_ecp_point_free(&tq);
        mbedtls_mpi_free(&tr);
        mbedtls_mpi_free(&ts);
    }
    say_hex("selftest r", rb, sizeof rb);
    say_hex("selftest s", sb, sizeof sb);
    mbedtls_mpi_free(&r);
    mbedtls_mpi_free(&s);
}

// K_S, the host key as the protocol spells it.
static uint32_t host_key_blob(uint8_t *out, uint32_t cap) {
    uint8_t q[65];
    size_t qlen = 0;
    if (mbedtls_ecp_point_write_binary(&host_grp, &host_q,
                                       MBEDTLS_ECP_PF_UNCOMPRESSED, &qlen,
                                       q, sizeof q) != 0) return 0;
    wr_t w = { out, cap, 0, false };
    w_str(&w, "ecdsa-sha2-nistp256");
    w_str(&w, "nistp256");
    w_strn(&w, q, (uint32_t)qlen);
    return w.over ? 0 : w.n;
}

// The signature over the exchange hash -- and the hash is hashed AGAIN first.
//
// "ecdsa-sha2-nistp256" names a signature scheme, and a signature scheme
// includes its hashing: the message is H and ECDSA hashes it before signing.
// mbedTLS's ecdsa_sign takes the digest that has already been made, so it must
// be given SHA-256(H); OpenSSH's verify calls ssh_digest_memory on H and then
// ECDSA_do_verify, which is the same thing said from the other side.
//
// Signing H itself produces a signature that is valid for a message nobody is
// checking. Both ends agree on H, mbedTLS verifies its own work, and every
// other implementation says no -- which is exactly what happened, and cost an
// afternoon, because the test that was meant to settle it hashed once too.
static uint32_t host_sign(const uint8_t h[32], uint8_t *out, uint32_t cap) {
    uint8_t digest[32];
    if (mbedtls_sha256(h, 32, digest, 0) != 0) return 0;

    mbedtls_mpi r, s;
    mbedtls_mpi_init(&r);
    mbedtls_mpi_init(&s);
    uint32_t n = 0;
    if (mbedtls_ecdsa_sign(&host_grp, &r, &s, &host_d, digest, sizeof digest,
                           mbedtls_ctr_drbg_random, &drbg) == 0) {
        uint8_t rb[32], sb[32], inner[80];
        if (mbedtls_mpi_write_binary(&r, rb, 32) == 0 &&
            mbedtls_mpi_write_binary(&s, sb, 32) == 0) {
            wr_t iw = { inner, sizeof inner, 0, false };
            w_mpint(&iw, rb, 32);
            w_mpint(&iw, sb, 32);
            wr_t w = { out, cap, 0, false };
            w_str(&w, "ecdsa-sha2-nistp256");
            w_strn(&w, inner, iw.n);
            if (!w.over && !iw.over) n = w.n;
        }
    }
    mbedtls_mpi_free(&r);
    mbedtls_mpi_free(&s);
    return n;
}

// --- KEY EXCHANGE -----------------------------------------------------------

// The key exchange a connection uses, settled by client_agrees.
enum { KEX_NONE, KEX_C25519, KEX_MLKEM };

// Ours, most wanted first. The hybrid is ML-KEM-768 and X25519 together, so a
// flaw in either leaves the other standing.
#define KEX_OURS "mlkem768x25519-sha256,curve25519-sha256,curve25519-sha256@libssh.org"

static void kexinit_payload(wr_t *w) {
    uint8_t cookie[16];
    mbedtls_ctr_drbg_random(&drbg, cookie, sizeof cookie);
    w_byte(w, MSG_KEXINIT);
    w_raw(w, cookie, sizeof cookie);
    w_str(w, KEX_OURS);
    w_str(w, "ecdsa-sha2-nistp256");
    w_str(w, "aes256-gcm@openssh.com");      // client to server
    w_str(w, "aes256-gcm@openssh.com");      // server to client
    // Never used: the authentication comes with the cipher. But an empty list here
    // is something a client may find nothing in common with, and sshj does --
    // Mountain Duck, Cyberduck -- where OpenSSH does not look.
    w_str(w, "hmac-sha2-256");
    w_str(w, "hmac-sha2-256");
    w_str(w, "none");
    w_str(w, "none");
    w_str(w, "");
    w_str(w, "");
    w_byte(w, 0);                            // no guessed packet follows
    w_u32(w, 0);
}

// What the client offered, checked one list at a time so that a refusal can
// say which one it was.
static bool client_agrees(conn_t *c, const uint8_t *p, uint32_t n) {
    rd_t r = { p, n, 0, false };
    r_byte(&r);                              // the message number
    r.at += 16;                              // the cookie
    uint32_t len;
    const uint8_t *kex = r_str(&r, &len);
    // RFC 4253: the first of the CLIENT's that we have too. A client lists
    // what it prefers first, and OpenSSH prefers the hybrid.
    c->kex_alg = KEX_NONE;
    for (uint32_t i = 0; !r.over && i < len && c->kex_alg == KEX_NONE; ) {
        uint32_t j = i;
        while (j < len && kex[j] != ',') j++;
        const uint8_t *name = kex + i;
        const uint32_t nl = j - i;
        if (nl == 21 && memcmp(name, "mlkem768x25519-sha256", 21) == 0) c->kex_alg = KEX_MLKEM;
        else if ((nl == 17 && memcmp(name, "curve25519-sha256", 17) == 0) ||
                 (nl == 28 && memcmp(name, "curve25519-sha256@libssh.org", 28) == 0))
            c->kex_alg = KEX_C25519;
        i = j + 1;
    }
    if (c->kex_alg == KEX_NONE) {
        say("sshd: the client will do neither mlkem768x25519-sha256 nor curve25519-sha256\r\n");
        return false;
    }
    const uint8_t *hk = r_str(&r, &len);
    if (!listed(hk, len, "ecdsa-sha2-nistp256")) {
        say("sshd: the client will not take an ecdsa-sha2-nistp256 host key.\r\n"
            "      Try: ssh -o HostKeyAlgorithms=+ecdsa-sha2-nistp256 ...\r\n");
        return false;
    }
    const uint8_t *c2s = r_str(&r, &len);
    const bool ok_c2s = listed(c2s, len, "aes256-gcm@openssh.com");
    const uint8_t *s2c = r_str(&r, &len);
    const bool ok_s2c = listed(s2c, len, "aes256-gcm@openssh.com");
    if (!ok_c2s || !ok_s2c) {
        say("sshd: the client will not do aes256-gcm@openssh.com\r\n");
        return false;
    }
    return !r.over;
}

static void hash_string(mbedtls_sha256_context *c, const void *p, uint32_t n) {
    const uint8_t b[4] = { (uint8_t)(n >> 24), (uint8_t)(n >> 16), (uint8_t)(n >> 8), (uint8_t)n };
    mbedtls_sha256_update(c, b, 4);
    mbedtls_sha256_update(c, (const uint8_t *)p, n);
}

// One of the six keys the exchange makes, as much of it as is asked for.
static void derive_key(const conn_t *conn, char which, const uint8_t *kmp, uint32_t kmplen,
                       const uint8_t h[32], uint8_t *out, uint32_t need) {
    uint8_t block[32];
    mbedtls_sha256_context c;
    mbedtls_sha256_init(&c);
    mbedtls_sha256_starts(&c, 0);
    mbedtls_sha256_update(&c, kmp, kmplen);
    mbedtls_sha256_update(&c, h, 32);
    mbedtls_sha256_update(&c, (const uint8_t *)&which, 1);
    mbedtls_sha256_update(&c, conn->session_id, 32);
    mbedtls_sha256_finish(&c, block);
    mbedtls_sha256_free(&c);

    uint32_t have = need < 32 ? need : 32;
    memcpy(out, block, have);
    while (have < need) {                    // K1, then K2 = H(K || H || K1)...
        mbedtls_sha256_init(&c);
        mbedtls_sha256_starts(&c, 0);
        mbedtls_sha256_update(&c, kmp, kmplen);
        mbedtls_sha256_update(&c, h, 32);
        mbedtls_sha256_update(&c, out, have);
        mbedtls_sha256_finish(&c, block);
        mbedtls_sha256_free(&c);
        const uint32_t take = (need - have) < 32 ? (need - have) : 32;
        memcpy(out + have, block, take);
        have += take;
    }
}

// ML-KEM wants random bytes through PQClean's name for them, and gets them
// from the same generator as everything else here: CTR-DRBG seeded from the
// chip's true random number generator.
int PQCLEAN_randombytes(uint8_t *output, size_t n) {
    return mbedtls_ctr_drbg_random(&drbg, output, n) == 0 ? 0 : -1;
}

#define MLKEM_PK   PQCLEAN_MLKEM768_CLEAN_CRYPTO_PUBLICKEYBYTES    // 1184
#define MLKEM_CT   PQCLEAN_MLKEM768_CLEAN_CRYPTO_CIPHERTEXTBYTES   // 1088
#define MLKEM_SS   PQCLEAN_MLKEM768_CLEAN_CRYPTO_BYTES             // 32

// FIPS 203's check on an encapsulation key, which PQClean leaves to its
// caller: the first 1152 bytes are 768 twelve-bit numbers, and each must be
// below q = 3329. A key that fails is one no honest client made.
static bool mlkem_key_ok(const uint8_t *pk) {
    for (uint32_t i = 0; i + 3 <= 1152; i += 3) {
        const uint32_t a = pk[i] | ((uint32_t)(pk[i + 1] & 0x0f) << 8);
        const uint32_t b = (pk[i + 1] >> 4) | ((uint32_t)pk[i + 2] << 4);
        if (a >= 3329u || b >= 3329u) return false;
    }
    return true;
}

static void on_kexinit(conn_t *c, const uint8_t *p, uint32_t n) {
    if (p[0] != MSG_KEXINIT) {
        say("sshd: no KEXINIT from the client\r\n");
        c->gone = true;
        return;
    }
    if (!client_agrees(c, p, n)) { disconnect(c, 3, "no algorithm in common"); return; }
    hash_string(&c->u.kex.said, p, n);
    hash_string(&c->u.kex.said, c->u.kex.ours, c->u.kex.ours_n);
    enter(c, ST_ECDH);
}

// The client's half of the exchange: ours goes back, signed, and the keys both
// ends now have are ready. Ours are used from the next packet out, the
// client's from its NEWKEYS.
//
// This is the one long piece of arithmetic here, some 0.3 s at 150 MHz, and
// the others wait for it.
static bool exchange(conn_t *c, const uint8_t *p, uint32_t n);

static void on_ecdh(conn_t *c, const uint8_t *p, uint32_t n) {
    if (p[0] != MSG_KEX_ECDH_INIT) {
        say("sshd: no ECDH init\r\n");
        c->gone = true;
    } else if (!exchange(c, p, n)) {
        say("sshd: the key exchange failed\r\n");
        c->gone = true;
    } else {
        enter(c, ST_NEWKEYS);
    }
}

static bool exchange(conn_t *conn, const uint8_t *p, uint32_t n) {
    uint32_t t0 = ubiqos_ticks_now();
    rd_t r = { p, n, 1, false };
    uint32_t qclen;
    const uint8_t *qc = r_str(&r, &qclen);
    // For the hybrid, the client's ML-KEM encapsulation key and then its
    // X25519 point, in one string; for plain curve25519, the point alone.
    const uint32_t pqlen = conn->kex_alg == KEX_MLKEM ? MLKEM_PK : 0;
    if (r.over || qclen != pqlen + 32) {
        say(pqlen ? "sshd: an ML-KEM-768 and X25519 key share is 1216 bytes\r\n"
                  : "sshd: a curve25519 point is 32 bytes\r\n");
        return false;
    }
    if (pqlen && !mlkem_key_ok(qc)) { say("sshd: the client's ML-KEM key is malformed\r\n"); return false; }
    const uint8_t *qx = qc + pqlen;           // the X25519 half, either way

    // Our half of the exchange. Curve25519 speaks little-endian and mbedTLS
    // speaks whatever it is told, so the byte order is written out here rather
    // than assumed.
    mbedtls_ecp_group grp;
    mbedtls_mpi d;
    mbedtls_ecp_point qs, qcp, shared;
    mbedtls_ecp_group_init(&grp);
    mbedtls_mpi_init(&d);
    mbedtls_ecp_point_init(&qs); mbedtls_ecp_point_init(&qcp);
    mbedtls_ecp_point_init(&shared);
    bool ok = false;
    uint8_t qsb[32], kb[32];
    size_t olen = 0;

    // Curve25519 puts its points on the wire little-endian, and mbedTLS knows
    // that: read_binary and write_binary do the order for this curve, which is
    // why neither is done here. The clamping of the private key is inside
    // gen_keypair for the same reason.
    if (mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_CURVE25519) != 0) goto out;
    if (mbedtls_ecp_gen_keypair(&grp, &d, &qs, mbedtls_ctr_drbg_random, &drbg) != 0) goto out;
    if (mbedtls_ecp_point_write_binary(&grp, &qs, MBEDTLS_ECP_PF_UNCOMPRESSED,
                                       &olen, qsb, sizeof qsb) != 0 || olen != 32) goto out;
    if (mbedtls_ecp_point_read_binary(&grp, &qcp, qx, 32) != 0) goto out;
    if (mbedtls_ecp_mul(&grp, &shared, &d, &qcp, mbedtls_ctr_drbg_random, &drbg) != 0) goto out;
    if (mbedtls_ecp_point_write_binary(&grp, &shared, MBEDTLS_ECP_PF_UNCOMPRESSED,
                                       &olen, kb, sizeof kb) != 0 || olen != 32) goto out;

    {
        // K is the thirty-two bytes as they came, read as a big-endian number.
        //
        // Not the coordinate turned round, which is what a first reading of
        // "curve25519 is little-endian" suggests and what this did at first:
        // the exchange then succeeded, the client accepted the host key, and
        // the signature failed to verify, because both sides had hashed a
        // different K. RFC 8731 and OpenSSH both take the raw output of the
        // scalar multiplication and put it in an mpint as it is -- the bytes,
        // not the number they would be in the other order.
        //
        // The hybrid is draft-ietf-sshm-mlkem-hybrid-kex, as OpenSSH does it:
        // our reply is the ML-KEM ciphertext and then our X25519 point, and
        // the shared secret is SHA-256 of the ML-KEM secret followed by the
        // X25519 one -- encoded as a STRING, not an mpint. The encoding is
        // what the hash and the keys are made from, so a wrong one is a
        // failed exchange and not a subtle one.
        static uint8_t qs[MLKEM_CT + 32];
        uint32_t qslen = 32;
        uint8_t kmp[40];
        wr_t kw = { kmp, sizeof kmp, 0, false };
        if (conn->kex_alg == KEX_MLKEM) {
            uint8_t ss[MLKEM_SS], both[MLKEM_SS + 32], k[32];
            if (PQCLEAN_MLKEM768_CLEAN_crypto_kem_enc(qs, ss, qc) != 0) goto out;
            memcpy(qs + MLKEM_CT, qsb, 32);
            qslen = MLKEM_CT + 32;
            memcpy(both, ss, MLKEM_SS);
            memcpy(both + MLKEM_SS, kb, 32);
            if (mbedtls_sha256(both, sizeof both, k, 0) != 0) goto out;
            w_strn(&kw, k, 32);
            memset(ss, 0, sizeof ss);
            memset(both, 0, sizeof both);
            memset(k, 0, sizeof k);
        } else {
            memcpy(qs, qsb, 32);
            w_mpint(&kw, kb, 32);
        }

        uint8_t ks[128], sig[128];
        const uint32_t kslen = host_key_blob(ks, sizeof ks);
        if (!kslen) goto out;
        say_hex("Q_C ", qx, 32);                // the X25519 half
        say_hex("Q_S ", qsb, 32);
        say_hex("K   ", kb, 32);
        say_hex("K_S ", ks, kslen);

        // The exchange hash: everything both sides have said, in order, so
        // that a man in the middle cannot have changed any of it. The versions
        // and the KEXINITs are in it already: take_version, on_kexinit.
        uint8_t h[32];
        mbedtls_sha256_context *c = &conn->u.kex.said;
        hash_string(c, ks, kslen);
        hash_string(c, qc, qclen);
        hash_string(c, qs, qslen);
        mbedtls_sha256_update(c, kmp, kw.n);
        mbedtls_sha256_finish(c, h);
        mbedtls_sha256_free(c);

        say_hex("H   ", h, 32);
        memcpy(conn->session_id, h, 32);

        const uint32_t siglen = host_sign(h, sig, sizeof sig);
        if (!siglen) { say("sshd: the host key would not sign\r\n"); goto out; }

        static uint8_t out_pkt[1536];         // the hybrid's reply is 1.3 kB
        wr_t w = { out_pkt, sizeof out_pkt, 0, false };
        w_byte(&w, MSG_KEX_ECDH_REPLY);
        w_strn(&w, ks, kslen);
        w_strn(&w, qs, qslen);
        w_strn(&w, sig, siglen);
        const uint8_t newkeys = MSG_NEWKEYS;
        if (w.over || !send_packet(conn, out_pkt, w.n) || !send_packet(conn, &newkeys, 1)) goto out;
        if (debugging) say_num("sshd: key exchange, ms", (int32_t)(ubiqos_ticks_now() - t0));

        // Six keys come out of this; an AEAD cipher uses four of them.
        uint8_t iv_c2s[12], iv_s2c[12], key_c2s[32], key_s2c[32];
        derive_key(conn, 'A', kmp, kw.n, h, iv_c2s, sizeof iv_c2s);
        derive_key(conn, 'B', kmp, kw.n, h, iv_s2c, sizeof iv_s2c);
        derive_key(conn, 'C', kmp, kw.n, h, key_c2s, sizeof key_c2s);
        derive_key(conn, 'D', kmp, kw.n, h, key_s2c, sizeof key_s2c);

        if (mbedtls_gcm_setkey(&conn->gcm_in, MBEDTLS_CIPHER_ID_AES, key_c2s, 256) != 0) goto out;
        if (mbedtls_gcm_setkey(&conn->gcm_out, MBEDTLS_CIPHER_ID_AES, key_s2c, 256) != 0) goto out;
        memcpy(conn->iv_in, iv_c2s, 12);
        memcpy(conn->iv_out, iv_s2c, 12);
        memset(key_c2s, 0, sizeof key_c2s);
        memset(key_s2c, 0, sizeof key_s2c);
        memset(kb, 0, sizeof kb);
        conn->enc_out = true;
        ok = true;
    }

out:
    mbedtls_ecp_group_free(&grp);
    mbedtls_mpi_free(&d);
    mbedtls_ecp_point_free(&qs); mbedtls_ecp_point_free(&qcp);
    mbedtls_ecp_point_free(&shared);
    return ok;
}

// --- WHO IS ASKING ----------------------------------------------------------
//
// The password is the one in the key store under ssh.password, and the kernel
// is what compares it: the candidate goes in, yes or no comes back, and this
// program never holds the real one. Every byte is looked at whatever the first
// one says, so the time it takes says nothing.

static bool password_ok(const uint8_t *p, uint32_t n) {
    ubiqos_keyreq_t r;
    memset(&r, 0, sizeof r);
    strcpy(r.name, KEY_PASSWORD);
    if (n > sizeof r.value) return false;
    memcpy(r.value, p, n);
    r.len = n;
    const int32_t rc = ubiqos_key_op(UBIQOS_KEY_OP_MATCH, &r);
    memset(r.value, 0, sizeof r.value);
    return rc == 0;
}

// No free guessing rate: a wrong password is answered a second later. The
// second is everybody's -- the next wrong one, on any connection, is answered a
// second after that -- or four connections would be four times the guesses.
static uint32_t refuse_next;

static void refuse_auth(conn_t *c) {
    uint8_t b[64];
    wr_t w = { b, sizeof b, 0, false };
    w_byte(&w, MSG_USERAUTH_FAILURE);
    w_str(&w, "password");
    w_byte(&w, 0);
    send_packet(c, b, w.n);
}

static void on_auth(conn_t *c, const uint8_t *p, uint32_t n) {
    c->since = ubiqos_ticks_now();
    if (p[0] == MSG_SERVICE_REQUEST) {
        rd_t r = { p, n, 1, false };
        uint32_t sl;
        const uint8_t *s = r_str(&r, &sl);
        if (!r_is(s, sl, "ssh-userauth")) { disconnect(c, 7, "only ssh-userauth"); return; }
        uint8_t b[64];
        wr_t w = { b, sizeof b, 0, false };
        w_byte(&w, MSG_SERVICE_ACCEPT);
        w_str(&w, "ssh-userauth");
        send_packet(c, b, w.n);
        return;
    }
    if (p[0] != MSG_USERAUTH_REQUEST) return;

    rd_t r = { p, n, 1, false };
    uint32_t ul, svl, ml;
    r_str(&r, &ul);                              // the user name, which we do not use
    r_str(&r, &svl);
    const uint8_t *method = r_str(&r, &ml);
    if (!r_is(method, ml, "password")) { refuse_auth(c); return; }

    r_byte(&r);                                  // FALSE: not a change of password
    uint32_t pl;
    const uint8_t *pw = r_str(&r, &pl);
    if (!r.over && password_ok(pw, pl)) {
        const uint8_t ok = MSG_USERAUTH_SUCCESS;
        say("sshd: let in\r\n");
        send_packet(c, &ok, 1);
        enter(c, ST_SESSION);
        return;
    }
    say("sshd: wrong password\r\n");
    const uint32_t now = ubiqos_ticks_now();
    if ((int32_t)(refuse_next - now) < 0 || refuse_next - now > 60000) refuse_next = now;
    refuse_next += 1000;
    c->refuse = true;
    c->refuse_at = refuse_next;
}

// --- THE CHANNEL --------------------------------------------------------------

uint32_t chan_room(const conn_t *c) {
    // Whole packets only: a channel that sent whatever there was room for at
    // that moment would answer a busy network with ever smaller pieces.
    if (c->gone || c->chan == CH_NONE || tx_free(c) < PKT_MAX) return 0;
    uint32_t n = c->chan_window < c->chan_packet ? c->chan_window : c->chan_packet;
    return n < DATA_MAX ? n : DATA_MAX;
}

bool chan_send(conn_t *c, const void *p, uint32_t n) {
    if (!n) return true;
    if (n > chan_room(c)) return false;
    uint8_t b[16];
    wr_t w = { b, sizeof b, 0, false };
    w_byte(&w, MSG_CHANNEL_DATA);
    w_u32(&w, c->chan_id);
    w_u32(&w, n);
    c->chan_window -= n;
    return send_parts(c, b, w.n, p, n);
}

void inq_take(conn_t *c, uint32_t n) {
    c->inq_at += n;
    c->credit += n;
    if (c->inq_at == c->inq_n) c->inq_at = c->inq_n = 0;
}

// The window reopens by what has been taken, a quarter of it at a time: a
// packet back for every key was as much work as the key.
static void give_credit(conn_t *c) {
    if (c->chan == CH_NONE || c->credit < c->inq_cap / 4 || tx_free(c) < 128) return;
    uint8_t b[16];
    wr_t w = { b, sizeof b, 0, false };
    w_byte(&w, MSG_CHANNEL_WINDOW_ADJUST);
    w_u32(&w, c->chan_id);
    w_u32(&w, c->credit);
    c->credit = 0;
    send_packet(c, b, w.n);
}

// Typed, or sent: into the queue. It used to be pushed straight into the shell
// whether it had room or not, and a busy shell stopped sshd dead; now the
// client may send no more than fits here, and one that does is not keeping to
// the window it was given.
static void queue_input(conn_t *c, const uint8_t *d, uint32_t n) {
    if (n > c->inq_cap - c->inq_n) {
        memmove(c->inq, c->inq + c->inq_at, c->inq_n - c->inq_at);
        c->inq_n -= c->inq_at;
        c->inq_at = 0;
    }
    if (n > c->inq_cap - c->inq_n) { disconnect(c, 2, "more than the window"); return; }
    if (c->chan != CH_SHELL) {
        memcpy(c->inq + c->inq_n, d, n);
        c->inq_n += n;
        return;
    }
    for (uint32_t i = 0; i < n; i++) {
        // Ctrl-C is the kernel's to decide, as it is on a console: a command in
        // front is ended and the key is gone; nothing in front, or a program
        // like Atto that took the key for itself, and it is passed on as input.
        // It was sent inside the window like any byte, so it is given back too.
        if (d[i] == 3 && ubiqos_interrupt(c->pair) == 1) {
            c->credit++;
            c->intr_echo = true;
            continue;
        }
        c->inq[c->inq_n++] = d[i];
    }
}

// --- THE SHELL --------------------------------------------------------------
//
// The same two pipes netcon uses. A process with a pipe on descriptor 0 cannot
// tell it from a serial port, so `sh` needs to know nothing about any of this.
//
// The shell gets a TERMINAL, not two pipes: 0, 1 and 2 all name one end of a
// two-way pair, and the other end is this program. That is what the console
// gives a shell on the screen, and programs rely on it -- `more` prints its
// prompt on descriptor 2 and reads the key from descriptor 2, and with a pipe
// there it printed on the board's own screen and waited for the board's own
// keyboard.
static bool start_shell(conn_t *c) {
    int32_t pair[2];                             // pair[0] is ours, pair[1] the shell's
    if (ubiqos_pipepair(pair) < 0) return false;

    // Borrowed for the moment of the exec, as `sh` itself does for `>`.
    const int32_t s0 = ubiqos_dup(UBIQOS_STDIN, -1);
    const int32_t s1 = ubiqos_dup(UBIQOS_STDOUT, -1);
    const int32_t s2 = ubiqos_dup(UBIQOS_STDERR, -1);
    ubiqos_dup(pair[1], UBIQOS_STDIN);
    ubiqos_dup(pair[1], UBIQOS_STDOUT);
    ubiqos_dup(pair[1], UBIQOS_STDERR);
    c->shell_pid = ubiqos_exec("sh", "");
    ubiqos_dup(s0, UBIQOS_STDIN);
    ubiqos_dup(s1, UBIQOS_STDOUT);
    ubiqos_dup(s2, UBIQOS_STDERR);
    ubiqos_close(s0);
    ubiqos_close(s1);
    ubiqos_close(s2);

    // Our copy of the shell's end. It has to go, or closing the connection
    // leaves the shell with a writer that never stops writing.
    ubiqos_close(pair[1]);
    if (c->shell_pid < 0) { ubiqos_close(pair[0]); return false; }
    c->pair = pair[0];
    return true;
}

static bool shell_alive(const conn_t *c) {
    for (uint32_t s = 0; s < UBIQOS_PS_SLOTS; s++) {
        ubiqos_psinfo_t p;
        if (ubiqos_psinfo(s, &p) != 0) continue;
        if ((int32_t)p.pid == c->shell_pid) return p.state != UBIQOS_PS_ZOMBIE;
    }
    return false;
}

// A newline on its own moves down but not back: the console's driver turns LF
// into CR LF and a pipe does not, so a shell whose output looks right on the
// screen comes out as a staircase over the network. This is what a pty layer
// does, and it is the whole of what one would be needed for here.
static uint32_t crlf(const uint8_t *in, uint32_t n, uint8_t *out, uint32_t cap) {
    uint32_t k = 0;
    uint8_t prev = 0;
    for (uint32_t i = 0; i < n && k + 2 <= cap; i++) {
        if (in[i] == '\n' && prev != '\r') out[k++] = '\r';
        out[k++] = in[i];
        prev = in[i];
    }
    return k;
}

// Give the shell what it has room for, and never wait for it.
//
// A resized window is kept as a size and not as bytes: dragging a window sends
// a report for every step, and only the last one matters, so a burst of them
// becomes one line into the shell -- and only between whole pieces of input,
// never in the middle of an arrow key's escape sequence.
static bool feed_shell(conn_t *c) {
    bool given = false;
    while (inq_have(c)) {
        const int32_t k = ubiqos_write_some(c->pair, inq_ptr(c), inq_have(c));
        if (k <= 0) break;
        inq_take(c, (uint32_t)k);
        given = true;
    }
    if (!inq_have(c) && c->size_pending) {
        char rep_[32];
        const int k = snprintf(rep_, sizeof rep_, "\x1b[8;%lu;%lut",
                               (unsigned long)c->size_rows, (unsigned long)c->size_cols);
        // All of it or none: half a report in the shell's input is worse than
        // a late one, and the next pass will try again.
        if (k > 0 && ubiqos_writable(c->pair) > 0
            && ubiqos_write_some(c->pair, rep_, (uint32_t)k) == k)
            c->size_pending = false;
    }
    // How long a key takes to be answered, printed at the end of a session by
    // `sshd -d`, because "it feels slow" is where a fix starts, not where it is
    // proved. From the LATEST key, not the first one not yet answered: a key
    // the shell says nothing to -- Ctrl-U, which it ignored -- otherwise had
    // its clock run on until the next key was answered, and reported a 300 ms
    // key that was really a 0.3 s pause in the typing.
    if (given) c->lat_fed = ubiqos_ticks_now();
    return given;
}

static void end_channel(conn_t *c, bool exited);

static bool shell_step(conn_t *c) {
    bool moved = false;
    // Anything the shell has said goes out first, so that a prompt appears
    // without waiting for the next keystroke. Bounded: a `cat` of something
    // long is one client's, and the others have keys to be answered.
    for (uint32_t i = 0; i < 16 && chan_room(c) >= 256 && ubiqos_readable(c->pair) > 0; i++) {
        uint8_t out[512], wire[1024];
        const uint32_t room = chan_room(c) / 2;
        const int32_t got = ubiqos_read(c->pair, out, room < sizeof out ? room : sizeof out);
        if (got <= 0) break;
        if (c->lat_fed) {
            const uint32_t ms = ubiqos_ticks_now() - c->lat_fed;
            c->lat_sum += ms;
            c->lat_n++;
            if (ms > c->lat_max) c->lat_max = ms;
            c->lat_fed = 0;
        }
        c->st_out += (uint32_t)got;
        const uint32_t k = crlf(out, (uint32_t)got, wire, sizeof wire);
        if (!chan_send(c, wire, k)) { c->gone = true; return true; }
        tx_flush(c);
        moved = true;
    }
    if (c->intr_echo && chan_room(c) >= 4) {
        // What a terminal shows for the key, as the console does.
        c->intr_echo = false;
        chan_send(c, "^C\r\n", 4);
    }
    if (feed_shell(c)) moved = true;
    // Whether the shell is still there costs a look through every process
    // slot, so it is asked when there is nothing else to do, and not every time.
    if (!moved && ++c->idle >= 20) {
        c->idle = 0;
        if (tx_free(c) >= 512 && !shell_alive(c)) { end_channel(c, true); moved = true; }
    }
    return moved;
}

// --- OPENING AND CLOSING --------------------------------------------------------

// What the channel was for is over. Its number is not used again, so whatever
// the client says about it after this is about nothing and is passed over; the
// connection stays, for another channel or for the client to close.
static void end_channel(conn_t *c, bool exited) {
    if (c->chan == CH_NONE) return;
    if (c->chan == CH_SHELL) {
        // Closing our end is how the shell is asked to leave: its input has no
        // writer left, which reads as the end of the file.
        // Everything the session started goes with it -- see ubiqos_hangup.
        // Killing the shell alone left an Atto from a closed window running.
        ubiqos_hangup(c->pair);
        ubiqos_close(c->pair);
        if (debugging) {
            ubiqos_line_t l;
            ubiqos_line_reset(&l);
            ubiqos_line_str(&l, "sshd: ");
            ubiqos_line_u32(&l, c->lat_n);
            ubiqos_line_str(&l, " keys answered, average ");
            ubiqos_line_u32(&l, c->lat_n ? c->lat_sum / c->lat_n : 0);
            ubiqos_line_str(&l, " ms, worst ");
            ubiqos_line_u32(&l, c->lat_max);
            ubiqos_line_str(&l, " ms; ");
            ubiqos_line_u32(&l, c->st_out);
            ubiqos_line_str(&l, " bytes out\r\n");
            ubiqos_line_flush(UBIQOS_STDOUT, &l);
        }
    }
    sftp_end(c);
    c->chan = CH_NONE;
    if (c->gone) return;

    uint8_t b[64];
    wr_t w = { b, sizeof b, 0, false };
    if (exited) {
        w_byte(&w, MSG_CHANNEL_REQUEST);
        w_u32(&w, c->chan_id);
        w_str(&w, "exit-status");
        w_byte(&w, 0);
        w_u32(&w, 0);
        send_packet(c, b, w.n);
        w.n = 0;
        w_byte(&w, MSG_CHANNEL_EOF);
        w_u32(&w, c->chan_id);
        send_packet(c, b, w.n);
        w.n = 0;
    }
    w_byte(&w, MSG_CHANNEL_CLOSE);
    w_u32(&w, c->chan_id);
    send_packet(c, b, w.n);
}

static void open_channel(conn_t *c, rd_t *r) {
    uint32_t tl;
    const uint8_t *type = r_str(r, &tl);
    const uint32_t sender = r_u32(r), window = r_u32(r), packet = r_u32(r);
    if (r->over) { disconnect(c, 2, "a channel request cut short"); return; }
    uint8_t b[64];
    wr_t w = { b, sizeof b, 0, false };
    const bool session = r_is(type, tl, "session");
    if (!session || c->chan != CH_NONE) {
        w_byte(&w, MSG_CHANNEL_OPEN_FAILURE);
        w_u32(&w, sender);
        w_u32(&w, session ? 4 : 3);              // no room, or no such type
        w_str(&w, session ? "one channel at a time" : "only a session");
        w_str(&w, "");
        send_packet(c, b, w.n);
        return;
    }
    c->chan = CH_OPEN;
    c->chan_ours++;
    c->chan_id = sender;
    c->chan_window = window;
    c->chan_packet = packet;
    c->chan_eof = false;
    c->inq = c->u.shellq;
    c->inq_cap = SHELL_QUEUE;
    c->inq_at = c->inq_n = c->credit = 0;
    c->size_pending = c->intr_echo = false;
    c->lat_fed = c->lat_n = c->lat_sum = c->lat_max = c->st_out = 0;
    w_byte(&w, MSG_CHANNEL_OPEN_CONFIRMATION);
    w_u32(&w, sender);
    w_u32(&w, c->chan_ours);
    w_u32(&w, SHELL_QUEUE);
    w_u32(&w, DATA_MAX);
    send_packet(c, b, w.n);
}

static void channel_request(conn_t *c, rd_t *r) {
    uint32_t tl;
    const uint8_t *type = r_str(r, &tl);
    const uint8_t want_reply = r_byte(r);
    bool ok = false;
    if (r_is(type, tl, "pty-req")) ok = true;
    else if (r_is(type, tl, "window-change")) {
        // The window at the other end was resized. There is no signal to send
        // and no terminal driver to tell, so it goes to the shell's side IN
        // BAND, as exactly what a terminal says when it is asked its size:
        // ESC [ 8 ; rows ; cols t. The shell takes its width from it, curses
        // turns it into KEY_RESIZE and Atto redraws, and the prompts that keep
        // secrets skip it like any other escape sequence -- see ubiqos_esc_skip.
        const uint32_t cols = r_u32(r);
        const uint32_t rows = r_u32(r);
        if (c->chan == CH_SHELL && !r->over && cols >= 20 && rows >= 4
            && cols <= 1000 && rows <= 1000) {
            c->size_rows = rows;
            c->size_cols = cols;
            c->size_pending = true;
        }
        ok = true;                               // and no reply: it never wants one
    }
    else if (c->chan != CH_OPEN) ok = false;     // it is something already
    else if (r_is(type, tl, "shell")) {
        ok = start_shell(c);
        if (ok) c->chan = CH_SHELL;
        say(ok ? "sshd: a shell for the session\r\n" : "sshd: the shell would not start\r\n");
    }
    else if (r_is(type, tl, "subsystem")) {
        uint32_t nl;
        const uint8_t *name = r_str(r, &nl);
        ok = r_is(name, nl, "sftp") && sftp_start(c);
        if (ok) { c->chan = CH_SFTP; say("sshd: sftp for the session\r\n"); }
    }
    if (!want_reply) return;
    uint8_t b[16];
    wr_t w = { b, sizeof b, 0, false };
    w_byte(&w, ok ? MSG_CHANNEL_SUCCESS : MSG_CHANNEL_FAILURE);
    w_u32(&w, c->chan_id);
    send_packet(c, b, w.n);
}

// Everything after the login.
static void on_session(conn_t *c, const uint8_t *p, uint32_t n) {
    rd_t r = { p, n, 1, false };
    switch (p[0]) {
    case MSG_CHANNEL_OPEN:
        open_channel(c, &r);
        return;
    case MSG_GLOBAL_REQUEST: {
        // Port forwarding, which we do not do, and OpenSSH's keepalive, which
        // only wants an answer and does not mind which.
        uint32_t tl;
        r_str(&r, &tl);
        const uint8_t no = MSG_REQUEST_FAILURE;
        if (r_byte(&r)) send_packet(c, &no, 1);
        return;
    }
    case MSG_KEXINIT:
        // New keys in the middle of a session. OpenSSH asks after 64 GB, so it
        // is a client told to by its settings (RekeyLimit); waiting for an
        // answer that never comes would look like a hang.
        say("sshd: the client wants new keys, which this does not do\r\n");
        disconnect(c, 3, "no rekeying here; set RekeyLimit to none");
        return;
    case MSG_CHANNEL_WINDOW_ADJUST: case MSG_CHANNEL_DATA: case MSG_CHANNEL_EOF:
    case MSG_CHANNEL_CLOSE: case MSG_CHANNEL_REQUEST:
        break;
    default:
        return;
    }

    // About a channel: ours, or one that is over.
    if (r_u32(&r) != c->chan_ours || c->chan == CH_NONE || r.over) return;
    switch (p[0]) {
    case MSG_CHANNEL_REQUEST:
        channel_request(c, &r);
        return;
    case MSG_CHANNEL_WINDOW_ADJUST: {
        const uint32_t more = r_u32(&r);
        c->chan_window = more > 0xffffffffu - c->chan_window ? 0xffffffffu : c->chan_window + more;
        return;
    }
    case MSG_CHANNEL_DATA: {
        uint32_t dl;
        const uint8_t *d = r_str(&r, &dl);
        if (r.over || !dl) return;
        queue_input(c, d, dl);
        if (c->chan == CH_SHELL && !c->gone) feed_shell(c);   // now, not on the next pass
        return;
    }
    case MSG_CHANNEL_EOF:
        // For a shell the end of its input is the end of it. For files there
        // may be a good deal still to answer.
        if (c->chan == CH_SFTP) c->chan_eof = true;
        else end_channel(c, true);
        return;
    case MSG_CHANNEL_CLOSE:
        end_channel(c, false);
        return;
    default:
        return;
    }
}

// --- ONE CONNECTION, FROM HELLO TO GOODBYE ----------------------------------

static void on_packet(conn_t *c, const uint8_t *p, uint32_t n) {
    if (p[0] == MSG_DISCONNECT) {
        // Before there are keys it is a complaint, and worth reading.
        if (c->state < ST_AUTH) {
            rd_t r = { p, n, 1, false };
            r_u32(&r);
            uint32_t wl;
            const uint8_t *why = r_str(&r, &wl);
            char txt[160];
            uint32_t k = 0;
            while (k < wl && k < sizeof txt - 1) { txt[k] = (char)why[k]; k++; }
            txt[k] = 0;
            say("sshd: the client said: ");
            say(txt);
            say("\r\n");
        }
        c->gone = true;
        return;
    }
    if (p[0] == MSG_IGNORE || p[0] == MSG_DEBUG || p[0] == MSG_UNIMPLEMENTED) return;

    switch (c->state) {
    case ST_KEXINIT: on_kexinit(c, p, n); return;
    case ST_ECDH:    on_ecdh(c, p, n); return;
    case ST_NEWKEYS:
        if (p[0] != MSG_NEWKEYS) {
            say_num("sshd: expected NEWKEYS, got message", (int32_t)p[0]);
            c->gone = true;
            return;
        }
        c->enc_in = true;
        say(c->kex_alg == KEX_MLKEM ? "sshd: keys agreed, mlkem768x25519-sha256\r\n"
                                    : "sshd: keys agreed, curve25519-sha256\r\n");
        enter(c, ST_AUTH);
        return;
    case ST_AUTH:    on_auth(c, p, n); return;
    default:         on_session(c, p, n); return;
    }
}

// The client's version line, when all of it is here. The standard's 255, at most.
#define VERSION_MAX 256u
static bool take_version(conn_t *c) {
    const uint32_t have = c->rx_n - c->rx_at;
    const uint8_t *p = c->rx + c->rx_at;
    uint32_t n = 0;
    while (n < have && p[n] != '\n') n++;
    if (n == have) {
        if (have >= VERSION_MAX) c->gone = true;
        return false;
    }
    c->rx_at += n + 1;
    if (n && p[n - 1] == '\r') n--;
    if (n < 7 || n >= VERSION_MAX || memcmp(p, "SSH-2.0", 7) != 0) {
        say("sshd: not SSH-2.0\r\n");
        c->gone = true;
        return false;
    }
    mbedtls_sha256_init(&c->u.kex.said);
    mbedtls_sha256_starts(&c->u.kex.said, 0);
    hash_string(&c->u.kex.said, p, n);
    hash_string(&c->u.kex.said, VERSION, (uint32_t)strlen(VERSION));

    // KEXINIT both ways. Ours has to be kept until the client's is in the hash.
    wr_t w = { c->u.kex.ours, sizeof c->u.kex.ours, 0, false };
    kexinit_payload(&w);
    c->u.kex.ours_n = w.n;
    if (w.over) { c->gone = true; return false; }
    send_packet(c, c->u.kex.ours, w.n);
    enter(c, ST_KEXINIT);
    return true;
}

// Everything that can be done for one client now. True if anything was.
static bool step(conn_t *c) {
    bool moved = tx_flush(c);
    const uint32_t now = ubiqos_ticks_now();

    if (c->refuse && (int32_t)(now - c->refuse_at) >= 0) {
        c->refuse = false;
        if (++c->tries >= 6) { disconnect(c, 14, "too many passwords"); return true; }
        refuse_auth(c);
        c->since = now;
        moved = true;
    }

    // What has arrived. A packet is only opened while there is room for the
    // longest answer to one, and while no wrong password is being paid for.
    for (uint32_t i = 0; i < 8 && !c->gone && !c->refuse && tx_free(c) >= TX_ANSWER; i++) {
        if (c->state == ST_VERSION) {
            if (take_version(c)) { moved = true; continue; }
        } else {
            uint32_t n;
            const uint8_t *p = open_packet(c, &n);
            if (p) { on_packet(c, p, n); moved = true; continue; }
        }
        if (c->gone || !rx_fill(c)) break;
        moved = true;
    }

    if (!c->gone && c->chan == CH_SHELL) moved |= shell_step(c);
    if (!c->gone && c->chan == CH_SFTP) {
        if (sftp_step(c)) moved = true;
        else if (c->chan_eof && sftp_idle(c)) { end_channel(c, true); moved = true; }
    }
    if (!c->gone) give_credit(c);
    if (!c->gone) moved |= tx_flush(c);

    if (!c->gone && c->state < ST_SESSION
        && ubiqos_ticks_now() - c->since > (c->state == ST_AUTH ? 60000u : 10000u)) {
        say(c->state == ST_NEWKEYS
                ? "sshd: nothing came back where NEWKEYS should have been --\r\n"
                  "      the client did not like the key exchange\r\n"
                : "sshd: the client went quiet before it was let in\r\n");
        c->gone = true;
    }
    return moved;
}

// --- EVERYBODY ----------------------------------------------------------------

// Each client costs what a conn_t is, about 14 kB, taken when it arrives and
// given back when it goes -- so a board with no PSRAM that has room for one
// serves one. Four is what the pipes allow: a shell takes two of the kernel's
// eight, and somebody will want to type `a | b`.
#define CLIENTS 4
static conn_t *clients[CLIENTS];

static bool welcome(int32_t sock) {
    for (uint32_t i = 0; i < CLIENTS; i++) {
        if (clients[i]) continue;
        conn_t *c = ubiqos_alloc_bulk(sizeof *c);
        if (!c) return false;
        memset(c, 0, sizeof *c);
        c->sock = sock;
        c->rx_at = c->rx_n = RX_HEAD;
        c->heard = ubiqos_ticks_now();
        mbedtls_gcm_init(&c->gcm_in);
        mbedtls_gcm_init(&c->gcm_out);
        enter(c, ST_VERSION);
        // The version line. Both sides send theirs without waiting for the other's.
        memcpy(tx_take(c, sizeof VERSION + 1), VERSION, sizeof VERSION - 1);
        memcpy(c->tx + sizeof VERSION - 1, "\r\n", 2);
        clients[i] = c;
        say("sshd: a client\r\n");
        return true;
    }
    return false;
}

static void farewell(uint32_t i) {
    conn_t *c = clients[i];
    end_channel(c, false);
    ubiqos_sock_close(c->sock);
    mbedtls_gcm_free(&c->gcm_in);
    mbedtls_gcm_free(&c->gcm_out);
    memset(c, 0, sizeof *c);                     // keys were in it
    ubiqos_free(c);
    clients[i] = NULL;
    say("sshd: gone\r\n");
}

// Somebody at the door and no room. A Mac that was closed, or carried out of
// range, never says goodbye, and its connection looks like one where nobody is
// typing -- so those that have been quiet are asked whether they are there, and
// after five seconds the one quietest longest that did not answer makes way.
// Only then: a session nobody else needs the place of may sleep all night.
static int32_t waiting = -1;
static uint32_t waiting_since;

static void at_the_door(int32_t sock) {
    if (welcome(sock)) return;
    uint32_t n = 0;
    for (uint32_t i = 0; i < CLIENTS; i++) {
        conn_t *c = clients[i];
        if (!c) continue;
        n++;
        if (c->state != ST_SESSION || tx_free(c) < 128) continue;
        uint8_t b[64];
        wr_t w = { b, sizeof b, 0, false };
        w_byte(&w, MSG_GLOBAL_REQUEST);
        w_str(&w, "keepalive@openssh.com");
        w_byte(&w, 1);
        send_packet(c, b, w.n);
    }
    if (!n) {
        say("sshd: no memory for a client\r\n");
        ubiqos_sock_close(sock);
        return;
    }
    waiting = sock;
    waiting_since = ubiqos_ticks_now();
}

static void mind_the_door(void) {
    if (welcome(waiting)) { waiting = -1; return; }
    if (ubiqos_ticks_now() - waiting_since < 5000) return;
    uint32_t oldest = CLIENTS;
    for (uint32_t i = 0; i < CLIENTS; i++) {
        if (!clients[i] || (int32_t)(clients[i]->heard - waiting_since) >= 0) continue;
        if (oldest == CLIENTS || (int32_t)(clients[i]->heard - clients[oldest]->heard) < 0) oldest = i;
    }
    if (oldest < CLIENTS) {
        say("sshd: one that no longer answers makes way\r\n");
        clients[oldest]->gone = true;
        farewell(oldest);
        if (welcome(waiting)) { waiting = -1; return; }
    }
    say("sshd: no room for another client\r\n");
    ubiqos_sock_close(waiting);
    waiting = -1;
}

static void serve(int32_t server) {
    uint32_t asked = 0, last = ubiqos_ticks_now();
    for (;;) {
        bool moved = false;
        uint32_t n = 0;
        for (uint32_t i = 0; i < CLIENTS; i++) {
            if (!clients[i]) continue;
            n++;
            if (step(clients[i])) moved = true;
            if (clients[i]->gone) farewell(i);
        }
        const uint32_t now = ubiqos_ticks_now();
        if (waiting >= 0) mind_the_door();
        else if (!n || now - asked >= 50) {
            asked = now;
            const int32_t sock = ubiqos_sock_accept(server);
            if (sock >= 0) { at_the_door(sock); moved = true; }
        }
        if (moved) { last = now; continue; }
        // The wait is what an answer may be late by, and what looking costs the
        // rest of the board: short while somebody is typing, or a program on
        // the far side sends one small question after another, and longer once
        // nothing has happened for a while.
        ubiqos_sleep(!n ? 100 : now - last < 2000 ? 2 : 10);
    }
}

int main(int argc, char **argv) {
    if (ubiqos_help(argc, argv,
            "usage: sshd [port]\n\n"
            "A shell over SSH, and the files: ssh, sftp, scp and sshfs, up to\n"
            "four clients at a time. curve25519-sha256, an ecdsa-sha2-nistp256\n"
            "host key, aes256-gcm, and a password checked against the key store.\n\n"
            "The store must be unlocked: the host key is kept there, and so is\n"
            "the password, under 'ssh.password' -- set it with 'key set\n"
            "ssh.password' before the first connection. The host key is made on\n"
            "the first run and kept, so a client's memory of it stays right.\n\n"
            "Ed25519 is not available -- mbedTLS has no Edwards curves -- so a\n"
            "client that offers only ed25519 host keys is told to allow ecdsa.\n\n"
            "This is not an audited SSH server. Your own network, not the\n"
            "internet.\n"))
        return 0;

    uint32_t port = DEFAULT_PORT;
    for (int i = 1; i < argc; i++)
        if (argv[i][0] == '-' && argv[i][1] == 'd' && !argv[i][2]) debugging = true;
    if (argc > 1) {
        uint32_t v = 0;
        for (const char *p = argv[1]; *p >= '0' && *p <= '9'; p++) v = v * 10 + (uint32_t)(*p - '0');
        if (v) port = v;
    }

    bool testing = false;
    for (int i = 1; i < argc; i++)
        if (argv[i][0] == '-' && argv[i][1] == 't' && !argv[i][2]) { testing = true; debugging = true; }

    mbedtls_entropy_init(&entropy);
    mbedtls_ctr_drbg_init(&drbg);
    mbedtls_entropy_add_source(&entropy, trng_source, NULL, 32, MBEDTLS_ENTROPY_SOURCE_STRONG);
    static const char pers[] = "ubiqos sshd";
    const int seeded = mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &entropy,
                                             (const unsigned char *)pers, sizeof pers - 1);
    if (seeded != 0) {
        // The first malloc takes the whole heap from the pool, and the entropy
        // pool's hashing is what asks first -- so a pool too short for the heap
        // shows up here, and used to be reported as the generator's fault.
        say(seeded == MBEDTLS_ERR_MD_ALLOC_FAILED
                ? "sshd: no room in the memory pool for its 8 kB heap\r\n"
                : "sshd: no entropy\r\n");
        return 0;
    }

    if (testing) { crypto_selftest(); return 0; }

    if (!host_key_load()) return 1;
    host_key_selftest();

    int32_t server = ubiqos_sock_listen_on(UBIQOS_NET_LWIP, (uint16_t)port);
    for (uint32_t waited = 0; server < 0 && waited < NET_WAIT_S; waited++) {
        ubiqos_sleep(1000);
        server = ubiqos_sock_listen_on(UBIQOS_NET_LWIP, (uint16_t)port);
    }
    if (server < 0) {
        {
            // The stack knows why and has always known: 10 is a full socket
            // table, 20 and up are lwIP's own bind errors -- 28 is the port
            // already being in use. Printing "would not" and stopping there
            // sent two people looking in the wrong place, twice.
            const int32_t why = ubiqos_syscall(SYS_MEMINFO, UBIQOS_MEM_SOCKETS, 102, 0);
            ubiqos_line_t l;
            ubiqos_line_reset(&l);
            ubiqos_line_str(&l, "sshd: the network stack would not take port ");
            ubiqos_line_u32(&l, port);
            ubiqos_line_str(&l, why == 10 ? " -- no free socket" :
                                why == 28 ? " -- something else is on it" : " -- reason ");
            if (why != 10 && why != 28) ubiqos_line_u32(&l, (uint32_t)why);
            ubiqos_line_str(&l, "\r\n");
            ubiqos_line_flush(UBIQOS_STDOUT, &l);
        }
        return 1;
    }

    say_num("sshd: listening on port", (int32_t)port);

    // Both names, as a Mac that takes logins has it: the second is what programs
    // that move files look for. ("_sftp" is an older protocol, on port 115.)
    ubiqos_sock_announce(server, "_ssh._tcp");
    ubiqos_sock_announce(server, "_sftp-ssh._tcp");

    serve(server);
}
