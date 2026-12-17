// ESP-Hosted's SPI full-duplex transport, host side.
//
// The ESP32-C6 stopped being a TCP/IP stack on 10 September 2026 and became a
// radio. What crosses this bus is not sockets any more but frames: Ethernet
// frames on one interface number and RPC on another. See docs/esp-hosted.
//
// --- WHY THIS HAS A THREAD --------------------------------------------------
//
// Every exchange is a FIXED 1600 bytes, whatever the payload, because the
// co-processor arms its SPI slave for that much and a shorter clocking leaves
// it half fed. At 8 MHz that is 1.6 milliseconds.
//
// A driver's read and write are called from the trap handler, with interrupts
// off. Sixteen hundred microseconds there would starve the display and the USB
// controller, which is the rule kernel/syscalls.c states and this would break
// more thoroughly than anything yet. So the transaction happens in a kernel
// thread of this driver's own -- the shape modules/wifilib already uses for
// the same reason -- and read and write only move bytes to and from rings,
// which is short enough for a trap.
//
// --- HOW THE CO-PROCESSOR ASKS ----------------------------------------------
//
// Two pins, both driven by the C6:
//
//   HANDSHAKE (GP3)   high when it has armed its SPI and may be clocked
//   DATA READY (GP23) high when what it has armed is real rather than a dummy
//
// The host clocks a transaction when HANDSHAKE is high AND either DATA READY
// is high or the host itself has something to send. Any other moment is an
// interrupt to ignore. Because the exchange is full duplex, one transaction
// carries a frame each way, and when either side has nothing it sends a dummy:
// interface type ESP_MAX_IF, length zero.
//
// This polls both pins on the millisecond tick rather than taking an interrupt
// on HANDSHAKE. That is a first version and it is honest about it: a tick is
// 1600 bytes of headroom at this clock, which is plenty to bring the link up
// and not enough to run a network at speed. The interrupt is the next thing.
//
// --- THE PINS ARE SHARED ----------------------------------------------------
//
// GP23 is DATA READY here and the C6's download strap in modules/esplink, and
// GP3 was WiFiNINA's ACK. Nothing is claimed twice: the NINA driver is only
// linked when somebody types `wifi`, and espflash only drives GP23 while it is
// resetting the chip. Running either while this is up would be running two
// drivers against one chip, which no amount of pin ownership would make sane.
#include <stdint.h>
#include <stdbool.h>
#include "../../common/modules.h"   // ubiqos_sleep, which yields
#include "hardware/spi.h"
#include "hardware/structs/spi.h"
#include "hardware/gpio.h"
#include "hardware/dma.h"
#include "hardware/structs/dma.h"

static const ubiqos_kernel_api_t *K;

#define UBIQOS_PRIO_EH 21          // just under the filesystem, just over a shell

// Not a choice: it is the size the co-processor arms its slave for.
#define EH_BUF 1600u

// The V1 header, which is what the link speaks until somebody negotiates V2.
// Twelve bytes, little-endian, and byte 0 carries two fields.
#define HDR_V1 12u
#define HDR_V2 20u
#define V2_MAGIC 0xe9u

#define IF_STA      1u             // network frames, plain Ethernet
#define IF_SERIAL   3u             // the RPC control plane
#define IF_HCI      4u             // Bluetooth HCI, when the firmware has a controller
#define IF_PRIV     5u
#define IF_MAX      8u             // the dummy's interface type

// --- THE HANDSHAKE ----------------------------------------------------------
//
// The co-processor announces itself and then WAITS. Espressif's own note is
// blunt about it -- "getting this right is the whole game; if it does not
// complete, feature debugging is premature" -- and it is exactly the mistake
// that was made here first: an RPC request went out before the host had
// answered the announcement, the chip took the frame and said nothing, and
// there was nothing wrong with the frame at all.
//
// The answer is a private event of the same type, carrying type/length/value
// triplets. Only four are sent, and what is LEFT OUT matters more:
//
//   0x1A, the RPC version, is a strict match on the far side and a mismatch
//   calls abort() -- the chip reboots. Not sending it leaves the version the
//   chip already advertised, which is the one we want.
//
//   0x23, the RPC version ack, reads anything that is not V3 as V1 and would
//   talk us down a protocol.
//
// Neither is needed: the chip configures its RPC endpoints when it has had any
// init event at all from the host.
#define PRIV_EVENT_INIT   0x22u
#define PRIV_PKT_EVENT    0x33u    // header byte 11; 0x01 would mean a command

#define TLV_HOST_CAPS     0x44u
#define TLV_RCVD_CHIP_ID  0x45u
#define TLV_THROTTLE_HIGH 0x47u
#define TLV_THROTTLE_LOW  0x48u

static uint32_t pin_sck, pin_mosi, pin_miso, pin_cs, pin_hs, pin_dr;

// --- WHY THESE ARE NOT STATICS ----------------------------------------------
//
// A driver module's own memory is in the module pool, which is PSRAM, and DMA
// to PSRAM is not reliably visible to the CPU on this machine -- the SD driver
// bounces through SRAM for exactly this reason. K->driver_alloc gives SRAM
// that belongs to the driver rather than to whichever process happened to
// start it, and K->dma_safe is asked rather than assumed, because the library
// that does the DMA is not the one that knows the memory map.
static uint8_t *txbuf;
static uint8_t *rxbuf;
static volatile bool tx_pending;   // txbuf holds something worth sending

// --- WHY DMA -----------------------------------------------------------------
//
// The exchange is always exactly 1600 bytes. There is no escaping and no
// framing on this wire -- the length lives in the header, not in the stream --
// so the transfer size is known before it starts, which is what makes a DMA
// possible at all. That is the difference between this and the SLIP the ROM
// loader speaks over UART, where a byte can become two and nobody can say how
// many are coming.
//
// It matters because the alternative is measured: spi_write_read polls a byte
// at a time and held 534 microseconds of CPU at priority 21, ABOVE THE SHELL,
// for every frame. The thread now starts the transfer and sleeps, and the tick
// that wakes it is the one it was going to wait for anyway.
// A frame on its way out, built by a write and picked up by the thread. It is
// staged rather than written into txbuf directly because txbuf may be under a
// DMA at the moment somebody writes, and a trap does not wait for anything.
static uint8_t *stage;
static volatile uint32_t stage_len;

// The link's own reply to the announcement, owed as soon as one arrives.
static volatile bool want_hello;
static uint8_t chip_id;

// Control-plane frames in, four deep.
//
// It was one deep, on the reasoning that a request gets one answer. That was
// wrong, and wrong in a way that looked like a timeout: the chip pushes EVENTS
// on the same interface -- the radio started, a station connected -- and one
// arriving between a response and the reader taking it overwrote the response.
// WifiStart appeared to go unanswered for ten seconds while its reply had been
// sitting there and been replaced by the event it caused.
#define INBOX_SLOTS 4u

static uint8_t *inbox;                          // INBOX_SLOTS frames, EH_BUF each
static volatile uint16_t inbox_used[INBOX_SLOTS];
static volatile uint32_t inbox_head, inbox_tail;
static volatile uint32_t inbox_lost;

// --- THE DATA PLANE ---------------------------------------------------------
//
// Station frames are ordinary Ethernet and go to lwIP, which lives in the USB
// task and may be touched from nowhere else. So they are queued here and the
// kernel takes them from there on its own terms -- see kernel/lwipnet.c. Eight
// deep, because these arrive in bursts of whatever the air was carrying and a
// tick is a long time on a network.
// Bluetooth HCI in, eight packets deep. Allocated on the first packet out --
// the Fruit Jam's firmware has no controller and never sends one, and its SRAM
// is not to be spent on a queue that stays empty. A packet arriving before that
// is dropped: nobody has asked for Bluetooth yet.
#define HCI_SLOTS 8u
#define HCI_MAX   264u                          // an LE report is at most 255 and the header
static uint8_t *hcibox;
static volatile uint16_t hcibox_used[HCI_SLOTS];
static volatile uint32_t hcibox_head, hcibox_tail;
static volatile uint32_t hcibox_lost;

#define NET_SLOTS 8u

static uint8_t *netbox;                         // NET_SLOTS frames, EH_BUF each
static volatile uint16_t netbox_used[NET_SLOTS];
static volatile uint32_t netbox_head, netbox_tail;
static volatile uint32_t netbox_lost;

// Frames out, four deep.
//
// It was one, on the same reasoning as the control plane's: one request, one
// answer, and lwIP will retry what is refused. That reasoning is wrong for
// data. TCP sends a window at a time -- a four kilobyte page is three
// segments back to back -- and a refusal is not a pause, it is a LOST segment
// that waits for a retransmission timeout measured in seconds. httpd sent its
// headers over the air and then nothing at all, while the same page over USB
// took sixty-one milliseconds, and this was the difference.
#define NET_TX_SLOTS 4u

static uint8_t *netstage;                       // NET_TX_SLOTS frames, EH_BUF each
static volatile uint16_t nettx_used[NET_TX_SLOTS];
static volatile uint32_t nettx_queued_us_slot[NET_TX_SLOTS];
static volatile uint32_t nettx_head, nettx_tail;
static volatile uint32_t nettx_refused;

// The station's own address, which this driver does not ask for and only
// keeps: it takes a control-plane RPC to fetch, and that lives in ehrpc.
static uint8_t sta_mac[6];
static volatile bool sta_mac_known;

// What the transfer now on the wire is carrying. Decided when it starts and
// read when it finishes, because those are a tick apart.
enum { SENT_DUMMY, SENT_HELLO, SENT_CONTROL, SENT_NET };
static uint32_t sent_kind;

static int32_t dma_tx = -1, dma_rx = -1;
static bool in_flight;
static uint32_t started_us;
static uint32_t cpu_us;   // what transact_start spent, added to in finish

static ubiqos_eh_stats_t stats;
static volatile bool running;

// --- THE WIRE ---------------------------------------------------------------

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }

// A plain 16-bit sum of every byte, wrapping, with the checksum field itself
// counted as zero. Not a CRC, and not worth mistaking for one: it catches a
// bit flip and would not notice two that cancel. SPI has no error detection of
// its own, which is the only reason it is here at all.
static uint16_t frame_checksum(const uint8_t *buf, uint16_t len, uint16_t at)
{
    uint16_t sum = 0;
    for (uint16_t i = 0; i < len; i++) {
        sum += (i == at || i == at + 1) ? 0 : buf[i];
    }
    return sum;
}

// What the host sends when it has nothing: a well-formed frame that says so.
// Zeroes would read as interface type 0, which is ESP_INVALID_IF and means
// something different -- "this is broken" rather than "this is empty".
// The host's half of the handshake, built where the transfer buffer is safe to
// touch -- which is the thread and nowhere else.
static void build_hello(void)
{
    uint8_t *p = txbuf + HDR_V1;
    uint32_t n = 0;

    p[n++] = PRIV_EVENT_INIT;
    p[n++] = 0;                                  // length, filled in below

    p[n++] = TLV_HOST_CAPS;     p[n++] = 1; p[n++] = 0;
    p[n++] = TLV_RCVD_CHIP_ID;  p[n++] = 1; p[n++] = chip_id;
    // Flow control off. The chip only throttles when the host asks it to, and
    // a host that has not measured its own buffers has no business naming a
    // percentage.
    p[n++] = TLV_THROTTLE_HIGH; p[n++] = 1; p[n++] = 0;
    p[n++] = TLV_THROTTLE_LOW;  p[n++] = 1; p[n++] = 0;

    p[1] = (uint8_t)(n - 2);

    for (uint32_t i = 0; i < HDR_V1; i++) txbuf[i] = 0;
    txbuf[0] = IF_PRIV;
    txbuf[11] = PRIV_PKT_EVENT;                  // not a command: an event
    put16(txbuf + 2, (uint16_t)n);
    put16(txbuf + 4, HDR_V1);
    put16(txbuf + 6, frame_checksum(txbuf, (uint16_t)(HDR_V1 + n), 6));
}

static void build_dummy(void)
{
    for (uint32_t i = 0; i < HDR_V1; i++) txbuf[i] = 0;
    txbuf[0] = (uint8_t)(IF_MAX | (0xf << 4));    // if_type, and if_num 0xF
    put16(txbuf + 2, 0);                          // no payload
    put16(txbuf + 4, HDR_V1);                     // where a payload would start
    put16(txbuf + 6, frame_checksum(txbuf, HDR_V1, 6));
}

// Select, arm both channels, and go. Returns at once: the wire takes 400
// microseconds at 32 MHz and the CPU spends none of them here.
static void transact_start(void)
{
    spi_inst_t *spi = (spi_inst_t*)K->spi;
    volatile void *dr = &spi_get_hw(spi)->dr;

    dma_channel_config tc = dma_channel_get_default_config((uint)dma_tx);
    channel_config_set_transfer_data_size(&tc, DMA_SIZE_8);
    channel_config_set_dreq(&tc, spi_get_dreq(spi, true));
    channel_config_set_read_increment(&tc, true);
    channel_config_set_write_increment(&tc, false);
    dma_channel_configure((uint)dma_tx, &tc, dr, txbuf, EH_BUF, false);

    dma_channel_config rc = dma_channel_get_default_config((uint)dma_rx);
    channel_config_set_transfer_data_size(&rc, DMA_SIZE_8);
    channel_config_set_dreq(&rc, spi_get_dreq(spi, false));
    channel_config_set_read_increment(&rc, false);
    channel_config_set_write_increment(&rc, true);
    dma_channel_configure((uint)dma_rx, &rc, rxbuf, dr, EH_BUF, false);

    uint32_t t0 = (uint32_t)K->time_us();
    started_us = t0;
    K->gpio_put(pin_cs, 0);
    // Both in one write, so the receive side is armed before a byte can
    // arrive. Started separately, the first bytes clocked in have nowhere to
    // go and the whole frame is one short for ever after.
    dma_start_channel_mask((1u << dma_tx) | (1u << dma_rx));
    in_flight = true;
    cpu_us = (uint32_t)K->time_us() - t0;
}

// True when the wire is finished with, either way.
static bool transact_finish(void)
{
    uint32_t t0 = (uint32_t)K->time_us();
    bool busy = dma_channel_is_busy((uint)dma_tx) || dma_channel_is_busy((uint)dma_rx);
    uint32_t took = t0 - started_us;

    if (busy) {
        // Ten milliseconds is twenty times what this can honestly take. A
        // transfer still running then is not slow, it is stuck, and leaving
        // chip select low for ever would take the link with it.
        if (took < 10000u) return false;
        hw_clear_bits(&dma_hw->ch[dma_tx].al1_ctrl, DMA_CH0_CTRL_TRIG_EN_BITS);
        hw_clear_bits(&dma_hw->ch[dma_rx].al1_ctrl, DMA_CH0_CTRL_TRIG_EN_BITS);
        stats.dma_timeouts++;
    }

    K->gpio_put(pin_cs, 1);
    in_flight = false;

    stats.transactions++;
    stats.wall_us = took;
    if (took > stats.worst_wall_us) stats.worst_wall_us = took;

    // The two stretches the processor was actually in this code: arming the
    // channels, and noticing they were done. Everything between was the DMA's.
    uint32_t cpu = cpu_us + ((uint32_t)K->time_us() - t0);
    stats.cpu_us = cpu;
    if (cpu > stats.worst_cpu_us) stats.worst_cpu_us = cpu;
    return true;
}

// The ICMP type of an Ethernet frame carrying IPv4 ICMP, or -1. Enough to
// time a ping at the bus -- see ping_out_us in common/ubiqos_abi.h.
static int icmp_type(const uint8_t *f, uint32_t n)
{
    if (n < 14u + 20u + 1u || f[12] != 0x08u || f[13] != 0x00u) return -1;
    const uint32_t ihl = (f[14] & 0x0fu) * 4u;
    if (f[14 + 9] != 1u || n < 14u + ihl + 1u) return -1;
    return f[14 + ihl];
}

static uint32_t ping_sent_us;       // our echo request left; 0 when none is out
static uint32_t ping_came_us;       // theirs arrived; 0 when answered

// --- WHAT THE CO-PROCESSOR SAYS UNASKED ------------------------------------
//
// The chip pushes events on the control interface as things happen, and one of
// them matters more than all the rest: the station losing its access point.
// ESP-Hosted's co-processor then stops handing received frames to the host and
// does NOT join again by itself -- in its own words that is the host's job --
// and says so with Event_StaDisconnected.
//
// Nothing here listened. The join set "joined" once and nothing ever unset it,
// so when the house mesh was restarted on 1 Oct 2026 all three boards went on
// believing they were on it, with leases from a router that no longer
// remembered them, deaf on their WiFi until somebody restarted them. A phone
// on the same network had simply joined again and asked for a new address.
//
// Read here, as the frame comes in, and only read: the frame still goes to the
// inbox, where a process asking its own questions through /dev/eh may be
// waiting for the frame after it. The radio thread acts on it -- see
// watch_link.
#define RPC_EVENT              3u
#define EVENT_STA_DISCONNECTED 776u        // Event_StaDisconnected, rpc_v2.proto

static volatile bool sta_lost;
static volatile uint32_t lost_reason;   // the chip's wifi_err_reason_t, 0 for none told
static volatile int32_t  lost_rssi;     // the signal when it went, 0 for none told
static volatile bool cp_restarted;
static uint32_t hellos;

// Whether the announcement has been answered since this driver started. Until
// it has, a control frame waits: sent earlier, the chip takes it and never
// answers (see THE HANDSHAKE). A restarted host meets a chip that tears its
// radio down and announces itself again, and the first RPC is queued within
// a quarter of a second of boot -- at 120 MHz the announcement used to win
// that race by luck, at 240 it lost it every time.
static bool hello_answered;
static uint32_t get_varint(const uint8_t *p, uint32_t len, uint32_t *at);

static void watch_event(const uint8_t *f, uint32_t len)
{
    uint32_t p = 0;
    if (len < 6 || f[p++] != 0x01u) return;             // TLV_EPNAME
    const uint32_t eplen = (uint32_t)f[p] | ((uint32_t)f[p + 1] << 8);
    p += 2 + eplen;
    if (p + 3 > len || f[p++] != 0x02u) return;          // TLV_DATA
    uint32_t dlen = (uint32_t)f[p] | ((uint32_t)f[p + 1] << 8);
    p += 2;
    if (p > len) return;
    if (p + dlen > len) dlen = len - p;
    const uint8_t *b = f + p;

    // The type and the id are the first two fields, both varints.
    uint32_t at = 0, type = 0, id = 0;
    for (int fields = 0; fields < 2 && at < dlen; fields++) {
        const uint32_t tag = get_varint(b, dlen, &at);
        if ((tag & 7u) != 0) return;
        const uint32_t v = get_varint(b, dlen, &at);
        if ((tag >> 3) == 1)      type = v;
        else if ((tag >> 3) == 2) id = v;
    }
    if (type != RPC_EVENT || id != EVENT_STA_DISCONNECTED) return;

    // And why: Rpc.event_sta_disconnected (776) holds sta_disconnected (2),
    // which holds reason (4) and rssi (5). Skipped past whatever else comes.
    lost_reason = 0;
    lost_rssi = 0;
    while (at < dlen) {
        const uint32_t tag = get_varint(b, dlen, &at);
        if ((tag & 7u) == 0) { (void)get_varint(b, dlen, &at); continue; }
        if ((tag & 7u) != 2) break;
        const uint32_t n = get_varint(b, dlen, &at);
        if (n > dlen - at) break;
        if ((tag >> 3) == EVENT_STA_DISCONNECTED) {
            const uint8_t *e = b + at;
            for (uint32_t ea = 0; ea < n; ) {
                const uint32_t et = get_varint(e, n, &ea);
                if ((et & 7u) == 0) { (void)get_varint(e, n, &ea); continue; }
                if ((et & 7u) != 2) break;
                const uint32_t en = get_varint(e, n, &ea);
                if (en > n - ea) break;
                if ((et >> 3) == 2) {
                    const uint8_t *d = e + ea;
                    for (uint32_t da = 0; da < en; ) {
                        const uint32_t dt = get_varint(d, en, &da);
                        if ((dt & 7u) == 0) {
                            const uint32_t v = get_varint(d, en, &da);
                            if ((dt >> 3) == 4) lost_reason = v;
                            else if ((dt >> 3) == 5) lost_rssi = (int32_t)v;
                        } else if ((dt & 7u) == 2) {
                            da += get_varint(d, en, &da);
                        } else {
                            break;
                        }
                    }
                }
                ea += en;
            }
        }
        at += n;
    }
    sta_lost = true;
}

// The reasons the chip gives most, in words: ESP-IDF's wifi_err_reason_t,
// which takes 802.11's own reason codes and adds its own from 200 up. The
// rest are said as the number, to be looked up. What matters most is who
// broke it off: the access point sending us away (3), the chip leaving (8 --
// `ehrpc drop` gives it), or nothing heard from the access point at all (200).
static const char *reason_words(uint32_t r)
{
    switch (r) {
    case 1:   return "unspecified";
    case 2:   return "authentication expired";
    case 3:   return "the access point deauthenticated us";
    case 4:   return "disassociated for inactivity";
    case 5:   return "the access point has too many stations";
    case 6:   return "not authenticated";
    case 7:   return "not associated";
    case 8:   return "disassociated, leaving";
    case 15:  return "the 4-way handshake timed out";
    case 34:  return "too many frames unacknowledged";
    case 39:  return "timeout";
    case 200: return "no beacons heard from the access point";
    case 201: return "no access point found";
    case 202: return "authentication failed";
    case 203: return "association failed";
    case 204: return "handshake timed out";
    case 205: return "connection failed";
    case 206: return "the access point's clock was reset";
    case 207: return "roaming";
    case 209: return "SA query timed out";
    default:  return 0;
    }
}

static void take_frame(void)
{
    uint16_t hdr, len, off, sum, want;
    uint8_t iftype;

    // Which header this is, from byte 0, because the two layouts are not
    // interchangeable and a raw cast to the wrong one reads length out of the
    // middle of something else.
    if (rxbuf[0] == V2_MAGIC) {
        hdr    = HDR_V2;
        iftype = (uint8_t)(rxbuf[4] & 0x3f);
        off    = le16(rxbuf + 8);
        len    = le16(rxbuf + 10);
        sum    = le16(rxbuf + 12);
        want   = 12;
    } else {
        hdr    = HDR_V1;
        iftype = (uint8_t)(rxbuf[0] & 0x0f);
        len    = le16(rxbuf + 2);
        off    = le16(rxbuf + 4);
        sum    = le16(rxbuf + 6);
        want   = 6;
    }

    // The dummy is recognised BEFORE the header is checked, and that order is
    // not cosmetic. A dummy says only "nothing this time" -- interface type
    // ESP_MAX_IF and length zero -- and nothing promises its offset field says
    // twelve. Checking the offset first counted every one of them as a broken
    // header, which is how the very first exchange of the link came to be
    // reported as a fault.
    if (iftype == IF_MAX || len == 0) { stats.dummies++; return; }

    if (off != hdr || (uint32_t)len + hdr > EH_BUF) {
        stats.bad_header++;
        if (!stats.bad_seen) {
            for (int i = 0; i < 12; i++) stats.first_bad[i] = rxbuf[i];
            stats.bad_seen = 1;
        }
        return;
    }

    if (sum != frame_checksum(rxbuf, (uint16_t)(hdr + len), want)) {
        stats.bad_checksum++;
        return;
    }

    stats.frames++;
    if (iftype < 9) stats.by_if[iftype]++;

    if (iftype == IF_STA) {
        const int t = icmp_type(rxbuf + hdr, len);
        if (t == 0 && ping_sent_us) {
            const uint32_t us = (uint32_t)K->time_us() - ping_sent_us;
            stats.ping_out_us = us;
            if (!stats.best_ping_out_us || us < stats.best_ping_out_us) stats.best_ping_out_us = us;
            ping_sent_us = 0;
        } else if (t == 8) {
            ping_came_us = (uint32_t)K->time_us();
        }

        uint32_t next = (netbox_head + 1u) % NET_SLOTS;
        if (next == netbox_tail) { netbox_lost++; return; }
        uint16_t n = len > EH_BUF ? EH_BUF : len;
        uint8_t *slot = netbox + netbox_head * EH_BUF;
        for (uint16_t i = 0; i < n; i++) slot[i] = rxbuf[hdr + i];
        netbox_used[netbox_head] = n;
        netbox_head = next;
        return;
    }

    // The type byte comes first in the payload in this direction, so the
    // packet is kept exactly as it came: already H4.
    if (iftype == IF_HCI) {
        if (!hcibox) return;
        uint32_t next = (hcibox_head + 1u) % HCI_SLOTS;
        if (next == hcibox_tail) { hcibox_lost++; return; }
        uint16_t n = len > HCI_MAX ? HCI_MAX : len;
        uint8_t *slot = hcibox + hcibox_head * HCI_MAX;
        for (uint16_t i = 0; i < n; i++) slot[i] = rxbuf[hdr + i];
        hcibox_used[hcibox_head] = n;
        hcibox_head = next;
        return;
    }

    if (iftype == IF_SERIAL) {
        watch_event(rxbuf + hdr, len);
        uint32_t next = (inbox_head + 1u) % INBOX_SLOTS;
        if (next == inbox_tail) { inbox_lost++; return; }   // full: keep the old
        uint16_t n = len > EH_BUF ? EH_BUF : len;
        uint8_t *slot = inbox + inbox_head * EH_BUF;
        for (uint16_t i = 0; i < n; i++) slot[i] = rxbuf[hdr + i];
        inbox_used[inbox_head] = n;
        inbox_head = next;
    }

    // The announcement is answered, and the answer is what opens the link.
    if (iftype == IF_PRIV && len >= 2 && rxbuf[hdr] == PRIV_EVENT_INIT) {
        // The chip id it just told us, handed straight back: the far side
        // compares it with its own and complains if they differ, which is a
        // cheap check that the two ends are talking about the same chip.
        chip_id = 0;
        for (uint16_t i = 2; i + 2u <= len; ) {
            if (rxbuf[hdr + i] == 0x12u) { chip_id = rxbuf[hdr + i + 2]; break; }
            i += 2u + rxbuf[hdr + i + 1];
        }
        want_hello = true;
        // The chip says hello once, when it starts. A second hello is a chip
        // that has started again -- its WiFi, and its Bluetooth, back to
        // nothing -- and the radio thread has to set it all up anew. See
        // rejoin.
        if (++hellos > 1) cp_restarted = true;
    }

    // The one frame kept whole, because it is the one that says the link came
    // up: the co-processor announces itself on the private interface with its
    // capabilities, and that announcement is the whole point of this step.
    if (iftype == IF_PRIV) {
        uint16_t n = len > sizeof(stats.last_priv) ? (uint16_t)sizeof(stats.last_priv) : len;
        for (uint16_t i = 0; i < n; i++) stats.last_priv[i] = rxbuf[hdr + i];
        stats.last_priv_len = n;
    }
}

static void eh_thread(void)
{
    build_dummy();

    for (;;) {
        // ubiqos_sleep, NOT K->sleep_ms, and the sleep is first with no path
        // around it. This wedged the board twice in one afternoon and both
        // times for a reason modules/wifilib already had written down.
        //
        // The first time the sleep was at the bottom and a `continue` skipped
        // it, so that a burst could be taken as a burst. With handshake and
        // data ready both stuck high that is back-to-back 1.6 ms transactions
        // at priority 21, and the shell at 16 never runs again.
        //
        // The second time the sleep was unconditional and it still wedged,
        // because K->sleep_ms is the SDK's, which BUSY-WAITS. A kernel thread
        // that spins never reaches the scheduler: it is only preempted where
        // it makes a system call. wifilib.c:98 says so in as many words --
        // "seconds of spinning is exactly what froze the machine when
        // sleep_ms was used instead of ubiqos_sleep" -- and I had read that
        // file the same morning, for the pin numbers.
        //
        // One transaction per tick is 1600 bytes a millisecond, which is 1.6
        // megabytes a second and more than this link will ever carry. There is
        // nothing to buy by going faster and a working machine to lose.
        ubiqos_sleep(1);

        // A transfer already going is finished before another is thought
        // about. It costs a tick to notice, which is the same tick this loop
        // was going to spend asleep, so the exchange is two ticks and no CPU
        // rather than one tick and half a millisecond of it.
        if (in_flight) {
            if (!transact_finish()) continue;
            switch (sent_kind) {
            case SENT_HELLO:
                stats.sent++; want_hello = false; hello_answered = true; build_dummy();
                break;
            case SENT_CONTROL:
                stats.sent++; tx_pending = false; build_dummy();
                break;
            case SENT_NET: {
                stats.sent++;
                uint32_t waited = (uint32_t)K->time_us() - nettx_queued_us_slot[nettx_tail];
                stats.txwait_us = waited;
                if (waited > stats.worst_txwait_us) stats.worst_txwait_us = waited;
                const int t = icmp_type(netstage + nettx_tail * EH_BUF + HDR_V1,
                                        nettx_used[nettx_tail] - HDR_V1);
                if (t == 8) {
                    ping_sent_us = (uint32_t)K->time_us();
                } else if (t == 0 && ping_came_us) {
                    const uint32_t us = (uint32_t)K->time_us() - ping_came_us;
                    stats.ping_in_us = us;
                    if (us > stats.worst_ping_in_us) stats.worst_ping_in_us = us;
                    ping_came_us = 0;
                }
                nettx_tail = (nettx_tail + 1u) % NET_TX_SLOTS;
                build_dummy();
                break;
            }
            default:
                break;                        // a dummy: nothing to tick off
            }
            sent_kind = SENT_DUMMY;
            take_frame();
            continue;
        }

        // The co-processor decides when. Clocking a slave that has not armed
        // itself reads nothing and, worse, leaves it out of step with the host
        // for every transaction after.
        if (!K->gpio_get(pin_hs)) {
            stats.hs_low++;
            if (nettx_tail != nettx_head || tx_pending || want_hello) stats.turns_blocked++;
            continue;
        }
        stats.hs_high++;

        // How long since the co-processor last offered a turn. This is the
        // number the round-trip time kept pointing at and nothing measured: a
        // hundred milliseconds of latency with a sub-millisecond send queue
        // has to be waiting for something, and this says whether it is this.
        {
            static uint32_t last_offer_us;
            uint32_t now = (uint32_t)K->time_us();
            if (last_offer_us) {
                uint32_t gap = now - last_offer_us;
                stats.turn_gap_us = gap;
                if (gap > stats.worst_turn_gap_us) stats.worst_turn_gap_us = gap;
            }
            last_offer_us = now;
        }

        if (nettx_tail != nettx_head || tx_pending || want_hello) stats.turns_ready++;
        bool net_waiting = nettx_tail != nettx_head;

        // DATA READY is counted and NOT obeyed, and that is the whole of the
        // performance of this link.
        //
        // The protocol says to transfer when the handshake is high and either
        // data ready is high or the host has something of its own. That is
        // written for a host that takes an INTERRUPT on those pins, which is
        // what Espressif's own documentation tells you to do. This one polls
        // them on the millisecond tick, and data ready turns out to be a
        // pulse: during a flood of four hundred pings it was high on 489 polls
        // out of 21621, two per cent, while the handshake was high on 83.
        //
        // So we caught about one offer in forty and the co-processor's queue
        // overflowed behind it. Twelve exchanges a second under load, seventy
        // eight per cent of the pings lost, and a round trip that got WORSE
        // the busier the link was -- which is the signature of a queue and was
        // never the radio or the air, whatever the earlier notes here said.
        //
        // A transfer with nothing in it costs 1600 bytes of DMA and about a
        // microsecond of processor. Clocking the bus whenever the chip says it
        // is armed, and letting the empty ones be empty, is the cheaper
        // mistake by a very long way.
        bool theirs = K->gpio_get(pin_dr);
        if (theirs) stats.dr_high++; else stats.dr_low++;
        (void)net_waiting;

        // What goes out with it, and the handshake goes first: nothing the
        // host has to say is heard until the announcement has been answered.
        // Either way txbuf is complete before the DMA can look at it, because
        // all three of these happen here and nowhere else.
        // The handshake first, then control, then data. A network frame is the
        // one of the three that can wait: nothing else moves until the link is
        // configured, and a late packet is a slow network rather than a broken
        // one.
        // WHICH of the three went out is decided here and remembered, because
        // the bookkeeping happens a tick later and the world moves in between.
        //
        // It used to decide again at the end, by asking the same questions in
        // the same order -- and a control frame queued while a network frame
        // was on the wire got marked as sent without ever having been sent.
        // The symptom was "connect got no answer": the request had been ticked
        // off and never left. The busier the data plane, the likelier it was.
        if (want_hello) {
            build_hello();
            sent_kind = SENT_HELLO;
        } else if (tx_pending && hello_answered) {
            for (uint32_t i = 0; i < stage_len; i++) txbuf[i] = stage[i];
            sent_kind = SENT_CONTROL;
        } else if (net_waiting) {
            const uint8_t *slot = netstage + nettx_tail * EH_BUF;
            uint32_t k = nettx_used[nettx_tail];
            for (uint32_t i = 0; i < k; i++) txbuf[i] = slot[i];
            sent_kind = SENT_NET;
        } else {
            sent_kind = SENT_DUMMY;
        }
        transact_start();
    }
}

// --- JOINING A NETWORK ------------------------------------------------------
//
// The whole sequence lives here rather than in a program, and the reason is
// the password. /sd/config.txt holds one, the kernel reads that file itself
// and will not hand the bytes to a process -- so a program cannot build the
// message that carries it, and the message has to be built where the password
// already is. modules/wifilib has had exactly this arrangement since the NINA
// days: the caller asks to join, not to be told the password.
//
// It also makes the difference between a board that joins its network at boot
// and one that needs somebody at the keyboard. That turned out to matter more
// than it looked: the co-processor watches the host and tears its radio down
// when the host restarts, so a UbiqOS reboot leaves the radio uninitialised
// however long it had been connected.
//
// This runs in a thread of its own. esp_wifi_init alone takes several seconds
// and the transport thread must keep turning while it does.

#define RPC_REQ      1u
#define RPC_RESP     2u
#define RESP_OFFSET  256u

#define REQ_GET_MAC     257u
#define REQ_SET_MODE    260u
#define REQ_SET_PS      270u
#define REQ_SET_PROTOCOL 297u
#define REQ_WIFI_INIT   278u
#define REQ_WIFI_START  280u
#define REQ_WIFI_CONNECT 282u
#define REQ_WIFI_SET_CONFIG 284u
#define REQ_STA_GET_AP_INFO 294u
#define REQ_SCAN_START      286u
#define REQ_SCAN_AP_NUM     288u
#define REQ_SCAN_AP_RECORD  351u    // one at a time; see the scan below

#define WIFI_INIT_MAGIC 0x1f2f3f4fu
#define WIFI_MODE_STA   1u
#define WIFI_IF_STA     0u          // an INTERFACE, where station is 0
#define WIFI_PROTOCOL_11B 0x1u     // esp_wifi_types.h
#define WIFI_PROTOCOL_11G 0x2u
#define WIFI_PROTOCOL_11N 0x4u

// protocomm's serial framing, which wraps every RPC:
//   [0x01][ep_len:2 LE]["RPCRsp"][0x02][data_len:2 LE][protobuf]
#define TLV_EPNAME 0x01u
#define TLV_DATA   0x02u

static int32_t eh_write(const uint8_t *buf, uint32_t len);
static int32_t eh_read(uint8_t *buf, uint32_t len);

// When a process last put a question to the chip, so that the radio thread's
// own checking keeps out of the way: an RPC starts by emptying the inbox, and
// the answer it would throw away might be somebody else's.
static volatile uint32_t user_wrote_us;

static volatile uint32_t join_state;            // UBIQOS_SS_EH_JOINED's answer
static char join_creds[100];
static volatile bool join_wanted;
static volatile bool join_stay;                 // and not to be given up
static volatile bool in_background;             // see until_joined
static bool join_running;
static bool radio_started;                      // esp_wifi_start has been run
static bool configured;                         // and knows the network to join
static bool hushed;                             // the log has heard this one already

// The scan's side of the same thread. A scan and a join never run at once:
// both are RPC sequences that take seconds, and the thread does one thing.
#define SCAN_MAX 12
static volatile bool     scan_wanted;
static volatile uint32_t scan_state;            // UBIQOS_SCAN_*
static volatile uint32_t scan_found;
static ubiqos_eh_ap_t    scan_list[SCAN_MAX];

static uint32_t put_varint(uint8_t *p, uint32_t v) {
    uint32_t n = 0;
    while (v >= 0x80u) { p[n++] = (uint8_t)(v | 0x80u); v >>= 7; }
    p[n++] = (uint8_t)v;
    return n;
}

static uint32_t put_field(uint8_t *p, uint32_t field, uint32_t v) {
    uint32_t n = put_varint(p, field << 3);     // wire type 0, a varint
    return n + put_varint(p + n, v);
}

static uint32_t put_bytes(uint8_t *p, uint32_t field, const uint8_t *b, uint32_t len) {
    uint32_t n = put_varint(p, (field << 3) | 2u);
    n += put_varint(p + n, len);
    for (uint32_t i = 0; i < len; i++) p[n + i] = b[i];
    return n + len;
}

// A varint, of which the low thirty-two bits are kept.
//
// Every byte of it is consumed, however many there are. protobuf writes a
// NEGATIVE int32 as ten bytes -- the sign extended to sixty-four -- and an
// earlier version of this stopped after five, leaving the rest to be read as
// the next field. Nothing noticed while the only fields read were small and
// positive; an access point's rssi is neither.
static uint32_t get_varint(const uint8_t *p, uint32_t len, uint32_t *at) {
    uint32_t v = 0, shift = 0;
    while (*at < len) {
        uint8_t b = p[(*at)++];
        if (shift < 32) v |= (uint32_t)(b & 0x7fu) << shift;
        if (!(b & 0x80u)) break;
        shift += 7;
    }
    return v;
}

// One RPC out and its answer back. Returns the chip's esp_err_t, or -1 for no
// answer at all -- a different failure, and worth telling apart.
static int32_t rpc_full(uint32_t msg_id, const uint8_t *body, uint32_t body_len,
                        uint32_t ms, uint8_t *mac_out,
                        uint8_t *pl_out, uint32_t pl_cap, uint32_t *pl_len) {
    // Anything already waiting is not the answer to a question not yet asked.
    while (inbox_tail != inbox_head) inbox_tail = (inbox_tail + 1u) % INBOX_SLOTS;

    static uint8_t inner[320];
    uint32_t n = 0;
    n += put_field(inner + n, 1, RPC_REQ);
    n += put_field(inner + n, 2, msg_id);
    n += put_field(inner + n, 3, 1);            // uid, echoed back
    n += put_bytes(inner + n, msg_id, body, body_len);

    static const char ep[] = "RPCRsp";
    static uint8_t out[400];
    uint32_t w = 0;
    out[w++] = TLV_EPNAME; out[w++] = 6; out[w++] = 0;
    for (int i = 0; i < 6; i++) out[w++] = (uint8_t)ep[i];
    out[w++] = TLV_DATA; out[w++] = (uint8_t)n; out[w++] = (uint8_t)(n >> 8);
    for (uint32_t i = 0; i < n; i++) out[w++] = inner[i];

    while (tx_pending) ubiqos_sleep(2);         // one control frame at a time
    if (eh_write(out, w) < 0) return -1;

    // Read until the answer to THIS question arrives. The chip pushes events
    // on the same interface whenever they happen, and one of them is as likely
    // to land in the middle of a request as not.
    for (uint32_t waited = 0; waited < ms; waited += 5) {
        if (inbox_tail == inbox_head) { ubiqos_sleep(5); continue; }

        static uint8_t rsp[512];
        int32_t got = eh_read(rsp, sizeof(rsp));
        if (got < 10) continue;

        uint32_t p = 0;
        if (rsp[p++] != TLV_EPNAME) continue;
        uint32_t eplen = (uint32_t)rsp[p] | ((uint32_t)rsp[p + 1] << 8);
        p += 2 + eplen;
        if (p + 3 > (uint32_t)got || rsp[p++] != TLV_DATA) continue;
        uint32_t dlen = (uint32_t)rsp[p] | ((uint32_t)rsp[p + 1] << 8);
        p += 2;
        if (p + dlen > (uint32_t)got) continue;

        const uint8_t *b = rsp + p;
        uint32_t at = 0, type = 0, id = 0, result = 0;
        const uint8_t *payload = 0; uint32_t payload_len = 0;
        while (at < dlen) {
            uint32_t tag = get_varint(b, dlen, &at);
            uint32_t field = tag >> 3, wire = tag & 7u;
            if (!field) break;
            if (wire == 0) {
                uint32_t v = get_varint(b, dlen, &at);
                if (field == 1) type = v;
                else if (field == 2) id = v;
            } else if (wire == 2) {
                uint32_t k = get_varint(b, dlen, &at);
                if (at + k > dlen) break;
                if (field >= 256u) { payload = b + at; payload_len = k; }
                at += k;
            } else break;
        }
        if (type != RPC_RESP || id != msg_id + RESP_OFFSET) continue;

        // The answer as it arrived, for a caller that wants more out of it
        // than one number -- a scan's list of access points, say.
        if (pl_out && pl_len) {
            uint32_t k = payload_len < pl_cap ? payload_len : pl_cap;
            for (uint32_t i = 0; i < k; i++) pl_out[i] = payload[i];
            *pl_len = k;
        }

        // An ACTION answers int32 resp = 1. A GETTER puts what it was asked
        // for there and its result at field 2, which is the opposite way round
        // and has to be read that way.
        uint32_t q = 0;
        while (payload && q < payload_len) {
            uint32_t tag = get_varint(payload, payload_len, &q);
            uint32_t field = tag >> 3, wire = tag & 7u;
            if (!field) break;
            if (wire == 0) {
                uint32_t v = get_varint(payload, payload_len, &q);
                if (field == 1 && !mac_out) result = v;
                if (field == 2 && mac_out)  result = v;
            } else if (wire == 2) {
                uint32_t k = get_varint(payload, payload_len, &q);
                if (q + k > payload_len) break;
                if (field == 1 && mac_out && k == 6)
                    for (int i = 0; i < 6; i++) mac_out[i] = payload[q + i];
                q += k;
            } else break;
        }
        return (int32_t)result;
    }
    return -1;
}

static int32_t rpc(uint32_t msg_id, const uint8_t *body, uint32_t body_len,
                   uint32_t ms, uint8_t *mac_out) {
    return rpc_full(msg_id, body, body_len, ms, mac_out, 0, 0, 0);
}

static bool rpc_ok(const char *what, uint32_t msg_id, const uint8_t *body,
                   uint32_t len, uint32_t ms) {
    int32_t r = rpc(msg_id, body, len, ms, 0);
    if (r == 0) return true;
    if (hushed) return false;
    K->print("wifi: ");
    K->print(what);
    if (r < 0) K->print(" got no answer\n");
    else { K->print(" failed, "); K->print_u32((uint32_t)r); K->print("\n"); }
    return false;
}

// The radio's scratch buffer. One thread builds requests, so there is one.
static uint8_t rbody[400];

// Up as far as a radio goes without a network: initialised, in station mode,
// not asleep. The joining needed this first and so does the scan, which is
// why it is here rather than inside either of them.
static bool radio_prepare(void)
{
    uint8_t *body = rbody;
    uint32_t n;

    // esp_wifi_init's configuration, every field of it: the far side
    // starts from its own defaults and then overwrites all of them with
    // what arrives, so a field left out is a zero rather than a default.
    {
        uint8_t c[128];
        uint32_t k = 0;
        k += put_field(c + k,  1, 20);      // static rx buffers
        k += put_field(c + k,  2, 64);      // dynamic rx
        k += put_field(c + k,  3, 1);       // tx buffers are dynamic
        k += put_field(c + k,  5, 64);      // dynamic tx
        k += put_field(c + k,  8, 1);       // AMPDU rx
        k += put_field(c + k,  9, 1);       // AMPDU tx
        // NVS OFF, and it was on.
        //
        // esp_wifi writes the network's configuration to the
        // co-processor's NVS partition at every SetConfig, and after a day
        // of joining and rejoining that partition stopped being usable:
        // esp_wifi_init began answering 4353, which is 0x1101,
        // ESP_ERR_NVS_NOT_INITIALIZED. The radio would not start at all.
        //
        // We have nothing to remember. The SSID and the password come off
        // the card at every boot, so a copy in the chip's flash is a second
        // source of truth that can only ever disagree -- and, as it turned
        // out, can break the first one.
        k += put_field(c + k, 11, 0);       // no NVS
        k += put_field(c + k, 13, 32);      // block-ack window
        k += put_field(c + k, 15, 752);     // beacon length
        k += put_field(c + k, 16, 32);      // management buffers
        k += put_field(c + k, 19, 7);       // espnow peers
        k += put_field(c + k, 20, WIFI_INIT_MAGIC);
        n = put_bytes(body, 1, c, k);
    }
    if (!rpc_ok("starting the radio", REQ_WIFI_INIT, body, n, 15000)) return false;

    n = put_field(body, 1, WIFI_MODE_STA);
    if (!rpc_ok("station mode", REQ_SET_MODE, body, n, 5000)) return false;

    // 802.11b/g/n, and NOT 802.11ax, which the C6 offers by default and the
    // house router accepted. With it every round trip had a floor of 67 ms,
    // twenty pings a second queued up past a full second, and an ssh session
    // was treacle. Without it the floor is 11 ms and the average 17 -- what
    // every other station on the same network gets -- and a hundred pings a
    // second go through without a loss. Measured at this bus, not guessed:
    // ehstat's ping timing put 97 of the 99 ms outside this host, and
    // `ehrpc phy` said 802.11ax when it was slow and 802.11n when it was not.
    //
    // Why ax costs that here is not known; the power-save setting below was
    // ruled out long before. It buys nothing on a link whose SPI carries a
    // few megabits, so it goes. Set before the join, which is where the
    // protocol is negotiated.
    n = put_field(body, 1, WIFI_IF_STA);
    n += put_field(body + n, 2, WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N);
    if (!rpc_ok("802.11b/g/n", REQ_SET_PROTOCOL, body, n, 5000)) return false;

    // Power save off. esp_wifi_init leaves the station asleep between DTIM
    // beacons, which put 232 milliseconds on a ping that takes 74 without.
    //
    // Refused, not fatal: with a Bluetooth controller beside the radio ESP-IDF
    // will not let WiFi stay awake -- the two share it -- and a firmware that
    // has one answers this with an error. WiFi works all the same, slower.
    n = put_field(body, 1, 0);                  // WIFI_PS_NONE
    if (!rpc_ok("power save off", REQ_SET_PS, body, n, 5000) && !hushed)
        K->print("wifi: so the radio sleeps between beacons -- a Bluetooth controller shares it\n");
    return true;
}

// --- THE SCAN ---------------------------------------------------------------
//
// The co-processor already knows how: esp_wifi_scan_start and its results are
// part of the RPC this firmware serves, so nothing had to be added to the
// chip. What is here is the asking.
//
// The records come back ONE AT A TIME. esp_wifi_scan_get_ap_records hands over
// the whole list in a single reply, and a dozen access points do not fit in
// the frame this driver reads into -- and that reply also frees the list, so a
// truncated one cannot be asked for again. The singular call gives the next
// record each time, which keeps every reply small and costs an RPC per network.
static void parse_ap(const uint8_t *p, uint32_t len, ubiqos_eh_ap_t *out)
{
    uint32_t at = 0;
    while (at < len) {
        uint32_t tag = get_varint(p, len, &at);
        uint32_t field = tag >> 3, wire = tag & 7u;
        if (!field) break;
        if (wire == 0) {
            uint32_t v = get_varint(p, len, &at);
            if (field == 3) out->channel = v;
            else if (field == 5) out->rssi = (int32_t)v;   // negative, sign extended
            else if (field == 6) out->auth = v;
        } else if (wire == 2) {
            uint32_t k = get_varint(p, len, &at);
            if (at + k > len) break;
            if (field == 1 && k == 6)
                for (uint32_t i = 0; i < 6; i++) out->bssid[i] = p[at + i];
            else if (field == 2) {
                uint32_t c = k < sizeof(out->ssid) - 1 ? k : sizeof(out->ssid) - 1;
                for (uint32_t i = 0; i < c; i++) out->ssid[i] = (char)p[at + i];
                out->ssid[c] = 0;
            }
            at += k;
        } else break;
    }
}

// The record sits at field 2 of an answer that carries one -- the scan's next
// record and the station's own access point alike; field 1 is the result,
// which rpc_full has already read.
static void parse_reply_ap(const uint8_t *pl, uint32_t pl_len, ubiqos_eh_ap_t *ap)
{
    uint32_t at = 0;
    while (at < pl_len) {
        uint32_t tag = get_varint(pl, pl_len, &at);
        uint32_t field = tag >> 3, wire = tag & 7u;
        if (!field) break;
        if (wire == 0) { get_varint(pl, pl_len, &at); continue; }
        if (wire != 2) break;
        uint32_t k = get_varint(pl, pl_len, &at);
        if (at + k > pl_len) break;
        if (field == 2) parse_ap(pl + at, k, ap);
        at += k;
    }
}

static void do_scan(void)
{
    uint8_t *body = rbody;
    uint32_t n;

    scan_found = 0;
    scan_state = UBIQOS_SCAN_RUNNING;

    if (!radio_started) {
        if (!radio_prepare()) { scan_state = UBIQOS_SCAN_FAILED; return; }
        if (!rpc_ok("start", REQ_WIFI_START, body, 0, 15000)) {
            scan_state = UBIQOS_SCAN_FAILED;
            return;
        }
        radio_started = true;
    }

    // block = true, so the answer arrives when the scan is over rather than
    // when it has begun; config_set = 0 leaves the chip its own defaults,
    // which is every channel, actively.
    n = put_field(body, 2, 1);
    n += put_field(body + n, 3, 0);
    if (!rpc_ok("the scan", REQ_SCAN_START, body, n, 20000)) {
        scan_state = UBIQOS_SCAN_FAILED;
        return;
    }

    for (uint32_t i = 0; i < SCAN_MAX; i++) {
        uint8_t pl[256];
        uint32_t pl_len = 0;
        if (rpc_full(REQ_SCAN_AP_RECORD, body, 0, 5000, 0, pl, sizeof(pl), &pl_len) != 0)
            break;                      // the list is out, which is not a failure

        ubiqos_eh_ap_t *ap = &scan_list[i];
        for (uint32_t k = 0; k < sizeof(*ap); k++) ((uint8_t*)ap)[k] = 0;
        ap->index = i;
        parse_reply_ap(pl, pl_len, ap);
        if (!ap->ssid[0]) continue;     // hidden: no name to choose it by
        scan_found = i + 1;
    }

    scan_state = UBIQOS_SCAN_DONE;

    // The first one, and after that only when there has come to be something
    // in earshot or nothing: `wifi auto keep` looks once a minute for as long
    // as there is no network, and the log has better uses.
    static int32_t said = -1;
    const int32_t any = scan_found != 0;
    if (any == said) return;
    said = any;
    K->print("wifi: the scan found ");
    K->print_u32(scan_found);
    K->print("\n");
}

// --- STAYING JOINED ---------------------------------------------------------
//
// What a phone does when its access point goes: join again, and let DHCP ask
// afresh. The event above says when; and every half minute, when nobody else
// is talking to the chip, it is asked which access point it is on, for an
// event that went astray. Two misses in a row and the network is taken as gone.
//
// The network interface follows join_state -- see kernel/ehnet.c -- and takes
// the link down while this is not 2, which stops DHCP and gives the default
// route back to the cable; and up again after, with a fresh DHCP request and
// mDNS announcing itself again.
static bool join_full(bool quiet);
static bool learn_mac(void);

#define CHECK_EVERY_US   30000000u
#define USER_QUIET_US    10000000u

// On an access point, or put there: 1 once the chip says which one, 0 when not
// yet, and -1 when the chip has forgotten everything -- its WiFi not
// initialised, or not started, which is a chip that has restarted underneath
// us. 0x3001 and 0x3002 are ESP_ERR_WIFI_NOT_INIT and _NOT_STARTED.
static int associate(void)
{
    uint8_t body[4];
    if (rpc(REQ_STA_GET_AP_INFO, body, 0, 4000, 0) == 0) return 1;      // still on one
    sta_lost = false;
    const int32_t r = rpc(REQ_WIFI_CONNECT, body, 0, 15000, 0);
    if (r == 0x3001 || r == 0x3002) return -1;
    if (r != 0) return 0;
    for (int tries = 0; tries < 40; tries++) {
        ubiqos_sleep(500);
        if (join_wanted) return 0;
        if (rpc(REQ_STA_GET_AP_INFO, body, 0, 4000, 0) == 0) return 1;
    }
    return 0;
}

// Which node. In a mesh every node carries the same name and only the BSSID
// tells them apart, so it goes on every "joined" line: that is what shows
// which node a board was on when it was sent away. On 4 Dec 2026 all three
// C6 boards were being disassociated with reason 34 every few hours, each on
// its own schedule, and the log could not say by which node. The channel says
// which radio, and the signal is the one at the moment of joining.
//
// The line is put together first and printed in one call. Printed in pieces
// around the RPC, the kernel's own "interface up" line -- it follows
// join_state, which is already 2 -- landed in the middle of it.
static uint32_t put_str(char *o, uint32_t at, const char *s)
{
    while (*s) o[at++] = *s++;
    return at;
}

static uint32_t put_dec(char *o, uint32_t at, uint32_t v)
{
    char d[10];
    uint32_t n = 0;
    do { d[n++] = (char)('0' + v % 10u); v /= 10u; } while (v);
    while (n) o[at++] = d[--n];
    return at;
}

static void say_joined(const char *what)
{
    char line[96];
    uint32_t at = put_str(line, 0, what);

    uint8_t body[4], pl[256];
    uint32_t pl_len = 0;
    if (rpc_full(REQ_STA_GET_AP_INFO, body, 0, 4000, 0, pl, sizeof(pl), &pl_len) == 0) {
        ubiqos_eh_ap_t ap;
        for (uint32_t k = 0; k < sizeof(ap); k++) ((uint8_t *)&ap)[k] = 0;
        parse_reply_ap(pl, pl_len, &ap);

        static const char hex[] = "0123456789abcdef";
        at = put_str(line, at, " to ");
        for (int i = 0; i < 6; i++) {
            line[at++] = hex[ap.bssid[i] >> 4];
            line[at++] = hex[ap.bssid[i] & 15u];
            if (i < 5) line[at++] = ':';
        }
        at = put_str(line, at, ", channel ");
        at = put_dec(line, at, ap.channel);
        if (ap.rssi < 0) {
            at = put_str(line, at, ", signal -");
            at = put_dec(line, at, (uint32_t)-ap.rssi);
            at = put_str(line, at, " dBm");
        }
    }
    line[at++] = '\n';
    line[at] = 0;
    K->print(line);
}

// A process with a question of its own in the air is let finish: an RPC starts
// by emptying the inbox, and the answer thrown away would be somebody else's.
// Ten seconds at most -- one that goes on asking does not stop the radio.
static void let_others_finish(void)
{
    for (int i = 0; i < 100 && user_wrote_us; i++) {
        if ((uint32_t)K->time_us() - user_wrote_us > 2000000u) return;
        ubiqos_sleep(100);
    }
}

// Until it is on the network, or somebody asks for another one instead. The
// wait between attempts doubles to a minute, and the log hears about the first
// failure and every tenth after it, not each one.
//
// Nobody asked for these attempts, so somebody who does ask goes first: while
// in_background is set a join is taken even though one is being tried, and
// every wait in here looks for it. `between` is what UBIQOS_SS_EH_JOINED says
// while waiting: still trying for a network that was lost, which is what its
// watchers have always seen, and failed for one never reached, so that a
// program waiting for the first join to be over is not kept waiting.
//
// join_state is written before join_wanted is looked at and never after it:
// a request that lands in between has set it to 1 itself, and must keep it.
static void until_joined(const char *what, uint32_t between)
{
    uint32_t wait_s = 5, attempts = 0;
    in_background = true;
    while (!join_wanted) {
        attempts++;
        hushed = attempts > 1 && attempts % 10 != 0;
        join_state = 1;
        let_others_finish();

        // A chip that has started again is set up from the beginning. It was
        // only asked to connect, and answered "not initialised" once a minute
        // for two hours: on 3 Oct 2026 both Challengers' C6 restarted when the
        // Mac they hung from was unplugged, and neither came back.
        int got = cp_restarted || !configured ? -1 : associate();
        if (got < 0) {
            if (configured && !hushed)
                K->print("wifi: the radio has started again; setting it up from the beginning\n");
            cp_restarted = false;
            got = join_full(true) ? 1 : 0;
        }
        if (got > 0 && !sta_mac_known) got = learn_mac() ? 1 : 0;
        if (got > 0) {
            sta_lost = false;
            join_state = 2;
            if (join_wanted) { join_state = 1; break; }
            say_joined(what);
            break;
        }

        join_state = between;
        if (join_wanted) { join_state = 1; break; }
        if (!hushed) {
            K->print("wifi: not on the network yet; trying every ");
            K->print_u32(wait_s < 60 ? wait_s * 2 : 60);
            K->print(" s\n");
        }
        for (uint32_t s = 0; s < wait_s && !join_wanted; s++) {
            if (scan_wanted) { scan_wanted = false; do_scan(); }
            ubiqos_sleep(1000);
        }
        if (wait_s < 60) wait_s *= 2;
    }
    hushed = false;
    in_background = false;
}

static void rejoin(void)
{
    join_state = 1;
    K->print("wifi: the network went away");
    if (lost_reason) {
        // Why, as the chip said it in the event: whether the access point
        // sent us away or simply stopped being heard is the first question
        // after a drop, and nothing but the event can answer it.
        const char *w = reason_words(lost_reason);
        K->print(" (reason ");
        K->print_u32(lost_reason);
        if (w) { K->print(", "); K->print(w); }
        if (lost_rssi) {
            K->print("; signal ");
            if (lost_rssi < 0) { K->print("-"); K->print_u32((uint32_t)-lost_rssi); }
            else K->print_u32((uint32_t)lost_rssi);
            K->print(" dBm");
        }
        K->print(")");
        lost_reason = 0;
        lost_rssi = 0;
    }
    K->print("; joining it again\n");
    until_joined("wifi: joined again", 1);
}

static void watch_link(void)
{
    static uint32_t checked_us, misses;
    if (join_state != 2) { checked_us = 0; misses = 0; return; }
    if (sta_lost || cp_restarted) { misses = 0; rejoin(); return; }

    const uint32_t now = (uint32_t)K->time_us();
    if (!checked_us) { checked_us = now | 1u; return; }
    if (now - checked_us < CHECK_EVERY_US) return;
    checked_us = now | 1u;
    if (user_wrote_us && now - user_wrote_us < USER_QUIET_US) return;

    uint8_t body[4];
    if (rpc(REQ_STA_GET_AP_INFO, body, 0, 4000, 0) == 0) { misses = 0; return; }
    if (++misses < 2) return;
    misses = 0;
    rejoin();
}

static void join_thread(void);

// The thread is made the first time somebody asks, not at boot: a machine
// that never uses its radio should not carry a stack for it.
static bool start_radio_thread(void)
{
    if (join_running) return true;
    if (K->kernel_thread(join_thread, 3072, UBIQOS_PRIO_EH) < 0) {
        K->print("wifi: could not start the radio thread\n");
        return false;
    }
    join_running = true;
    return true;
}

// The whole of joining, from a radio that knows nothing: initialised, put in
// station mode, told the network, started, connected, and asked until it is on
// an access point. What a first join does, and what a rejoin does after the
// chip has started again. Quiet leaves out the line for a network that did
// not answer, which a rejoin trying once a minute would otherwise repeat.
static bool join_full(bool quiet)
{
    uint8_t *body = rbody;
    uint32_t n = 0;

    configured = false;
    if (!radio_prepare()) return false;

    {
        const char *ssid = join_creds;
        uint32_t slen = 0;
        while (ssid[slen] && slen < 32) slen++;
        const char *pass = join_creds + slen + 1;
        uint32_t plen = 0;
        while (pass[plen] && plen < 64) plen++;

        uint8_t sta[160];
        uint32_t sn = 0;
        sn += put_bytes(sta + sn, 1, (const uint8_t*)ssid, slen);
        sn += put_bytes(sta + sn, 2, (const uint8_t*)pass, plen);

        uint8_t cfg[200];
        uint32_t cn = put_bytes(cfg, 2, sta, sn);   // wifi_config's station half

        n = 0;
        n += put_field(body + n, 1, WIFI_IF_STA);
        n += put_bytes(body + n, 2, cfg, cn);

        bool ok = rpc_ok("the network", REQ_WIFI_SET_CONFIG, body, n, 8000);
        for (uint32_t i = 0; i < sizeof(sta); i++) sta[i] = 0;
        for (uint32_t i = 0; i < sizeof(cfg); i++) cfg[i] = 0;
        for (uint32_t i = 0; i < sizeof(rbody); i++) body[i] = 0;
        if (!ok) return false;
    }

    if (!rpc_ok("start", REQ_WIFI_START, body, 0, 15000)) return false;
    radio_started = true;
    configured = true;
    if (!rpc_ok("connect", REQ_WIFI_CONNECT, body, 0, 15000)) return false;

    // And then ASK, because connect does not answer the question.
    //
    // esp_wifi_connect returns as soon as it has started trying; whether
    // it worked arrives later as an event. The first version reported
    // "joined" the moment that call returned zero, and said it just as
    // cheerfully for a network called nosuchnetwork with a made-up
    // password. A status line that says joined when it is not is worse
    // than no status line.
    //
    // WifiStaGetApInfo is the direct question -- which access point am I
    // on -- and it answers with an error until there is one.
    {
        bool associated = false;
        for (int tries = 0; tries < 40 && !associated; tries++) {
            ubiqos_sleep(500);
            if (join_wanted) return false;      // somebody asked for another
            if (rpc(REQ_STA_GET_AP_INFO, body, 0, 4000, 0) == 0) associated = true;
        }
        if (!associated) {
            if (!quiet) K->print("wifi: it did not join that network\n");
            return false;
        }
    }

    if (!learn_mac()) return false;
    sta_lost = false;               // the attempts on the way may have said so
    return true;
}

// Its own address last, because the network interface cannot be built
// without it: the co-processor turns 802.11 into 802.3 using the
// address the access point knows, and a netif with any other discards
// everything meant for the machine it is part of.
static bool learn_mac(void)
{
    uint8_t mac[6];
    const uint32_t n = put_field(rbody, 1, WIFI_IF_STA);
    if (rpc(REQ_GET_MAC, rbody, n, 8000, mac) < 0 || !mac[0]) {
        if (!hushed) K->print("wifi: the chip would not give its address\n");
        return false;
    }
    for (int i = 0; i < 6; i++) sta_mac[i] = mac[i];
    sta_mac_known = true;
    return true;
}

static void join_thread(void)
{
    for (;;) {
        while (!join_wanted && !scan_wanted) { ubiqos_sleep(50); watch_link(); }
        if (scan_wanted) { scan_wanted = false; let_others_finish(); do_scan(); continue; }
        const bool stay = join_stay;
        join_wanted = false;

        if (join_full(false)) {
            join_state = 2;
            say_joined("wifi: joined");
        } else if (stay) {
            until_joined("wifi: joined", 3);
        } else {
            join_state = 3;
        }
    }
}

// --- THE DEVICE -------------------------------------------------------------

static int32_t eh_configure(const void *config, uint32_t size)
{
    if (size < sizeof(ubiqos_ehspi_config_t)) return -1;
    const ubiqos_ehspi_config_t *c = (const ubiqos_ehspi_config_t*)config;

    pin_sck  = c->sck_pin;  pin_mosi = c->mosi_pin;
    pin_miso = c->miso_pin; pin_cs   = c->cs_pin;
    pin_hs   = c->handshake_pin;
    pin_dr   = c->data_ready_pin;

    K->spi_init(K->spi, c->baud_rate);

    // Mode 3, which the co-processor's own log states and does not negotiate:
    // clock idles high and data is sampled on the second edge. spi_init leaves
    // mode 0, and the two differ by exactly the transaction that reads as
    // plausible rubbish rather than failing.
    spi_hw_t *hw = spi_get_hw((spi_inst_t*)K->spi);
    hw->cr1 &= ~SPI_SSPCR1_SSE_BITS;
    hw->cr0 |= SPI_SSPCR0_SPO_BITS | SPI_SSPCR0_SPH_BITS;
    hw->cr1 |= SPI_SSPCR1_SSE_BITS;

    K->gpio_set_function(pin_sck,  UBIQOS_GPIO_FUNC_SPI);
    K->gpio_set_function(pin_mosi, UBIQOS_GPIO_FUNC_SPI);
    K->gpio_set_function(pin_miso, UBIQOS_GPIO_FUNC_SPI);

    // Chip select by hand, as the NINA driver did on these same pins: the
    // hardware's own select drops between bytes and this slave wants one long
    // assertion around the whole 1600.
    K->gpio_init(pin_cs);
    K->gpio_set_dir(pin_cs, true);
    K->gpio_put(pin_cs, 1);

    K->gpio_init(pin_hs);
    K->gpio_set_dir(pin_hs, false);
    K->gpio_init(pin_dr);
    K->gpio_set_dir(pin_dr, false);

    // The SSP has to be told to raise its DMA requests; nothing else does it.
    hw->dmacr = SPI_SSPDMACR_TXDMAE_BITS | SPI_SSPDMACR_RXDMAE_BITS;

    if (running) return 0;

    txbuf = (uint8_t*)K->driver_alloc(EH_BUF);
    rxbuf = (uint8_t*)K->driver_alloc(EH_BUF);
    stage = (uint8_t*)K->driver_alloc(EH_BUF);
    inbox = (uint8_t*)K->driver_alloc(EH_BUF * INBOX_SLOTS);
    netbox = (uint8_t*)K->driver_alloc(EH_BUF * NET_SLOTS);
    netstage = (uint8_t*)K->driver_alloc(EH_BUF * NET_TX_SLOTS);
    if (!txbuf || !rxbuf || !stage || !inbox || !netbox || !netstage) {
        K->print("eh: no SRAM for the transfer buffers\n");
        return -1;
    }
    if (!K->dma_safe(txbuf) || !K->dma_safe(rxbuf)) {
        // Asked rather than assumed. driver_alloc gives SRAM today; the day it
        // gives something else, this says so instead of transferring into
        // memory the CPU cannot see afterwards.
        K->print("eh: the transfer buffers are not memory DMA may touch\n");
        return -1;
    }

    dma_tx = K->dma_claim_channel();
    dma_rx = K->dma_claim_channel();
    if (dma_tx < 0 || dma_rx < 0) {
        K->print("eh: no DMA channel to be had\n");
        return -1;
    }

    if (K->kernel_thread(eh_thread, 2048, UBIQOS_PRIO_EH) < 0) {
        K->print("eh: could not start the transport thread\n");
        return -1;
    }
    running = true;

    K->print("  eh driver: SPI mode 3, ");
    K->print_u32(c->baud_rate / 1000000u);
    K->print(" MHz, handshake GP");
    K->print_u32(pin_hs);
    K->print(", data ready GP");
    K->print_u32(pin_dr);
    K->print("\n");
    return 0;
}

static int32_t eh_open(void)  { return running ? 0 : -1; }
static int32_t eh_close(void) { return 0; }

// A write is one RPC message, and the driver puts the frame round it.
//
// The interface number is not in the bytes and does not need to be: this
// device carries the control plane and nothing else. Network frames will not
// come through here at all -- they belong to lwIP, which lives in the USB task
// and may not be touched from a process.
//
// One frame at a time. A second write while the first is still on its way is
// refused rather than queued, because the caller is a process that can wait
// and a queue here would be a queue nobody asked for.
static int32_t eh_write(const uint8_t *buf, uint32_t len)
{
    if (!running || tx_pending) return -1;
    if (len + HDR_V1 > EH_BUF) return -1;

    for (uint32_t i = 0; i < HDR_V1; i++) stage[i] = 0;
    stage[0] = IF_SERIAL;                     // if_num 0, which is all there is
    put16(stage + 2, (uint16_t)len);
    put16(stage + 4, HDR_V1);
    for (uint32_t i = 0; i < len; i++) stage[HDR_V1 + i] = buf[i];
    put16(stage + 6, frame_checksum(stage, (uint16_t)(HDR_V1 + len), 6));

    stage_len = HDR_V1 + len;
    tx_pending = true;
    return (int32_t)len;
}

// The same, from a process: noted, so that watch_link waits its turn.
static int32_t eh_user_write(const uint8_t *buf, uint32_t len)
{
    user_wrote_us = (uint32_t)K->time_us() | 1u;
    return eh_write(buf, len);
}

// One frame per read, because a frame is the unit here and two of them run
// together are not a longer frame.
static int32_t eh_read(uint8_t *buf, uint32_t len)
{
    if (inbox_tail == inbox_head) return 0;
    const uint8_t *slot = inbox + inbox_tail * EH_BUF;
    uint32_t have = inbox_used[inbox_tail];
    uint32_t n = have > len ? len : have;
    for (uint32_t i = 0; i < n; i++) buf[i] = slot[i];
    inbox_tail = (inbox_tail + 1u) % INBOX_SLOTS;   // last, and only here
    return (int32_t)n;
}

static int32_t eh_readable(void) { return inbox_tail != inbox_head ? 1 : 0; }

static int32_t eh_getstat(uint32_t code, void *data, uint32_t len)
{
    if (code == UBIQOS_SS_EH_HCI_RX) {
        if (!hcibox || hcibox_tail == hcibox_head) return 0;
        const uint8_t *slot = hcibox + hcibox_tail * HCI_MAX;
        uint32_t have = hcibox_used[hcibox_tail];
        if (have > len) have = len;
        uint8_t *out = (uint8_t*)data;
        for (uint32_t i = 0; i < have; i++) out[i] = slot[i];
        hcibox_tail = (hcibox_tail + 1u) % HCI_SLOTS;
        return (int32_t)have;
    }

    if (code == UBIQOS_SS_EH_RX) {
        if (netbox_tail == netbox_head) return 0;          // nothing waiting
        const uint8_t *slot = netbox + netbox_tail * EH_BUF;
        uint32_t have = netbox_used[netbox_tail];
        if (have > len) have = len;
        uint8_t *out = (uint8_t*)data;
        for (uint32_t i = 0; i < have; i++) out[i] = slot[i];
        netbox_tail = (netbox_tail + 1u) % NET_SLOTS;      // last, and only here
        return (int32_t)have;
    }

    if (code == UBIQOS_SS_EH_JOINED) {
        if (len < sizeof(uint32_t)) return -1;
        *(uint32_t*)data = join_state;
        return 0;
    }

    if (code == UBIQOS_SS_EH_SCAN) {
        if (len < sizeof(uint32_t)) return -1;
        *(uint32_t*)data = scan_state;
        return 0;
    }

    // One access point of the last scan. The caller says which; -1 says that
    // is past the end, which is how a list with no count at the front is read.
    if (code == UBIQOS_SS_EH_SCAN_AP) {
        if (len < sizeof(ubiqos_eh_ap_t)) return -1;
        ubiqos_eh_ap_t *out = (ubiqos_eh_ap_t*)data;
        if (scan_state != UBIQOS_SCAN_DONE || out->index >= scan_found) return -1;
        const uint8_t *from = (const uint8_t*)&scan_list[out->index];
        uint8_t *to = (uint8_t*)out;
        for (uint32_t i = 0; i < sizeof(*out); i++) to[i] = from[i];
        return 0;
    }

    if (code == UBIQOS_SS_EH_MAC) {
        if (len < 6 || !sta_mac_known) return -1;
        uint8_t *out = (uint8_t*)data;
        for (int i = 0; i < 6; i++) out[i] = sta_mac[i];
        return 0;
    }

    if (code != UBIQOS_SS_EH_STATS || len < sizeof(ubiqos_eh_stats_t)) return -1;
    // Byte by byte, and not a struct assignment. The compiler turns that into
    // a call to memcpy, and a module links no C library -- the failure is a
    // dangerous relocation at link time, which at least says so early.
    const uint8_t *from = (const uint8_t*)&stats;
    uint8_t *to = (uint8_t*)data;
    for (uint32_t i = 0; i < sizeof(stats); i++) to[i] = from[i];
    return 0;
}

static int32_t eh_setstat(uint32_t code, const void *data, uint32_t len)
{
    if (code == UBIQOS_SS_EH_MAC) {
        if (len < 6) return -1;
        const uint8_t *in = (const uint8_t*)data;
        for (int i = 0; i < 6; i++) sta_mac[i] = in[i];
        sta_mac_known = true;
        return 0;
    }

    // Start a scan. It runs in the radio's thread, because it takes seconds
    // and a trap may not: this returns the moment the thread has been asked.
    if (code == UBIQOS_SS_EH_SCAN) {
        if (join_state == 1 || scan_state == UBIQOS_SCAN_RUNNING) return -1;
        if (!start_radio_thread()) return -1;
        scan_state = UBIQOS_SCAN_RUNNING;      // from THIS moment, as with joining
        scan_wanted = true;
        return 0;
    }

    if (code == UBIQOS_SS_EH_JOIN || code == UBIQOS_SS_EH_JOIN_STAY) {
        if (len < 3 || len > sizeof(join_creds)) return -1;
        // Already trying -- unless it is trying by itself, see until_joined.
        // That one looks at join_wanted and gives way.
        if (join_wanted || (join_state == 1 && !in_background)) return -1;
        const char *in = (const char*)data;
        for (uint32_t i = 0; i < len; i++) join_creds[i] = in[i];
        join_creds[sizeof(join_creds) - 1] = 0;

        if (!start_radio_thread()) return -1;
        join_stay = code == UBIQOS_SS_EH_JOIN_STAY;
        // Trying, from THIS moment -- not from whenever the thread next looks.
        //
        // The thread wakes on a fifty millisecond poll and set the state there,
        // so a second attempt after a failure left the old answer standing for
        // those fifty milliseconds, and the caller read it and reported the new
        // attempt as failed before it had begun. Ulf's word for it was
        // "direkt", which is what said it was this and not the join.
        join_state = 1;
        join_wanted = true;
        return 0;
    }

    // Out the other way the type byte does NOT travel in the payload: it goes
    // in the header's last byte, where a private frame's event type goes, and
    // the co-processor puts the two back together for its controller.
    if (code == UBIQOS_SS_EH_HCI_TX) {
        if (len < 2u || len - 1u + HDR_V1 > EH_BUF) return -1;
        if (!hcibox) {
            hcibox = (uint8_t*)K->driver_alloc(HCI_MAX * HCI_SLOTS);
            if (!hcibox) return -1;
        }
        uint32_t next = (nettx_head + 1u) % NET_TX_SLOTS;
        if (next == nettx_tail) { nettx_refused++; return -1; }
        const uint8_t *in = (const uint8_t*)data;
        uint8_t *slot = netstage + nettx_head * EH_BUF;
        for (uint32_t i = 0; i < HDR_V1; i++) slot[i] = 0;
        slot[0] = IF_HCI;
        put16(slot + 2, (uint16_t)(len - 1u));
        put16(slot + 4, HDR_V1);
        slot[11] = in[0];                               // the H4 type
        for (uint32_t i = 1; i < len; i++) slot[HDR_V1 + i - 1u] = in[i];
        put16(slot + 6, frame_checksum(slot, (uint16_t)(HDR_V1 + len - 1u), 6));
        nettx_used[nettx_head] = (uint16_t)(HDR_V1 + len - 1u);
        nettx_queued_us_slot[nettx_head] = (uint32_t)K->time_us();
        nettx_head = next;
        return (int32_t)len;
    }

    if (code == UBIQOS_SS_EH_TX) {
        uint32_t next = (nettx_head + 1u) % NET_TX_SLOTS;
        if (next == nettx_tail) { nettx_refused++; return -1; }   // genuinely full
        if (len + HDR_V1 > EH_BUF) return -1;
        const uint8_t *in = (const uint8_t*)data;

        uint8_t *slot = netstage + nettx_head * EH_BUF;
        for (uint32_t i = 0; i < HDR_V1; i++) slot[i] = 0;
        slot[0] = IF_STA;
        put16(slot + 2, (uint16_t)len);
        put16(slot + 4, HDR_V1);
        for (uint32_t i = 0; i < len; i++) slot[HDR_V1 + i] = in[i];
        put16(slot + 6, frame_checksum(slot, (uint16_t)(HDR_V1 + len), 6));

        nettx_used[nettx_head] = (uint16_t)(HDR_V1 + len);
        nettx_queued_us_slot[nettx_head] = (uint32_t)K->time_us();
        nettx_head = next;
        return (int32_t)len;
    }
    return -1;
}

static bool eh_init_module(const ubiqos_kernel_api_t *api)
{
    if (!api || api->abi != UBIQOS_KERNEL_API_ABI) return false;
    K = api;
    return true;
}

const ubiqos_driver_module_t ubiqos_driver = {
    .abi = UBIQOS_DRIVER_ABI,
    .reserved = 0,
    .init = eh_init_module,
    .ops = {
        .module_name = "ehspi",
        .configure = eh_configure,
        .open = eh_open, .write = eh_user_write, .read = eh_read,
        .readable = eh_readable,
        .close = eh_close,
        .getstat = eh_getstat, .setstat = eh_setstat,
    },
};
