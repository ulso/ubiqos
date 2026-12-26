// A FUNcube Dongle Pro+ on the USB host: 192,000 I/Q pairs a second, as the
// device "iq".
//
// The dongle is a sound card with a HID interface beside it. The samples come
// on an isochronous endpoint, 768 bytes in every 1 ms frame, which is half of
// everything full speed USB can carry. PIO-USB has no isochronous transfers
// and TinyUSB has no class driver that wants one here, so this file has both:
//
//  - ubiqos_iq_frame, called on core 1 right after PIO-USB has done the
//    frame's other work, asks for the one packet and takes it. No handshake
//    and no second try: that is what isochronous means. A packet that did not
//    come, or came with a bad checksum, is counted and becomes silence of the
//    same length, so the stream keeps its time.
//  - a TinyUSB class driver that claims the audio streaming interface and
//    remembers where the endpoint is. The endpoint is never opened in the
//    host stack, which would only try to poll it 64 bytes at a time.
//
// The samples go through eight packets of SRAM, which the frame interrupt
// fills, into 2 MB of PSRAM, which core 1's ordinary loop fills and a
// process on core 0 empties. 2.7 seconds is what the reader may be late by:
// a decoder behind it stops listening for a second or two while it decodes. Neither is taken before the first open, and both are kept after
// it: core 1 may be holding either.
//
// Tuning is 64-byte HID reports, one out and one back, and what is in them is
// not the kernel's business: UBIQOS_SS_IQ_REPORT carries them both ways.

#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include "pico/stdlib.h"
#include "hardware/sync.h"
#include "hardware/pio.h"
#include "pio_usb.h"
#include "pio_usb_ll.h"
#include "usb_crc.h"
#include "tusb.h"
#include "host/usbh_pvt.h"
#include "class/audio/audio.h"
#include "tlsf.h"
#include "usbiq.h"

// The pools themselves and not ubiqos_mem_alloc, which gives the memory to the
// process that is running and takes it back when that ends.
extern tlsf_pool_t ubiqos_mem_pool, ubiqos_bulk_pool;

#define IQ_VID           0x04d8u
#define IQ_PID           0xfb31u
#define IQ_FRAME_BYTES   768u           // 192 pairs of int16, what 1 ms is
#define IQ_PACKET_MAX    1023u          // the most full speed allows
#define IQ_SLOTS         8u
#define IQ_RING_BYTES    (2048u * 1024u)    // a power of two
#define IQ_WAKE_BYTES    4096u          // what a reader is woken for, 5 ms
#define IQ_READ_MOST     8192u          // copied with interrupts off, so not more

// The packet needs about 540 us of the frame. When the rest of the bus has
// used more than this, there is no room for it before the next one.
#define IQ_LATEST_US     420u

// A stream that has missed this many packets in a row is started again. The
// dongle has been seen to stop on its own, on another host.
#define IQ_RESTART_AFTER 250u

typedef struct {
    int16_t len;                         // -1 for a packet that did not come
    uint8_t data[2 + IQ_PACKET_MAX + 3]; // SYNC, PID, the samples, the CRC
} iq_slot_t;

static iq_slot_t *slots;                 // SRAM
static uint8_t   *ring;                  // PSRAM
static volatile uint32_t slot_in, slot_out;   // core 1's interrupt, core 1's loop
static volatile uint32_t ring_in, ring_out;   // core 1's loop, core 0

// Where the dongle is. Written on core 1.
static volatile uint8_t dev_addr;        // 0 when there is none
static uint8_t  itf_num, itf_alt, ep_num;
static volatile bool hid_there;
static uint8_t  hid_addr, hid_instance;

// want is core 0's: somebody has the device open. on is core 1's: the
// interface is switched on and the frame interrupt asks for packets.
static volatile bool want, on;
static bool     selecting;
static uint32_t select_after_ms;
static uint32_t missed_in_a_row;
static uint32_t frames_lost, frames_filled;   // never cleared, unlike count's

static ubiqos_iq_status_t count;         // the counters only

// One report each way. The flag is written last and cleared by the other side.
static uint8_t  report_out[64], report_in[64];
static volatile bool report_out_full, report_in_full;

// --- THE PACKET ------------------------------------------------------------
#pragma GCC push_options
#pragma GCC optimize("-O3")

// What the CRC register holds once a packet's own CRC has gone through it.
#define CRC16_RESIDUE 0xb001u

// One isochronous IN. The number of bytes of samples, or -1.
static int __no_inline_not_in_flash_func(iso_in)(pio_port_t *pp, iq_slot_t *slot)
{
    pio_usb_bus_prepare_receive(pp);
    pio_usb_bus_send_token(pp, USB_PID_IN, dev_addr, ep_num);
    pio_usb_bus_start_receive(pp);

    PIO const pio = pp->pio_usb_rx;
    uint const sm = pp->sm_rx;
    uint8_t *const data = slot->data;
    uint32_t n = 0;
    uint32_t crc = 0xffff;

    // Sixteen bit times is what a device may take to answer, 1.3 us.
    uint32_t start = get_time_us_32();
    while (!(pio->irq & IRQ_RX_START_MASK)) {
        if (get_time_us_32() - start > 3) goto out;
    }

    start = get_time_us_32();
    for (;;) {
        if (pio_sm_get_rx_fifo_level(pio, sm)) {
            uint8_t const b = (uint8_t)(pio_sm_get(pio, sm) >> 24);
            if (n < sizeof(slot->data)) data[n] = b;
            if (n >= 2) crc = (crc >> 8) ^ crc16_tbl[(crc ^ b) & 0xff];
            n++;
            start = get_time_us_32();
        } else if (pio->irq & IRQ_RX_COMP_MASK) {
            break;                       // the end of the packet
        } else if (get_time_us_32() - start > 7) {
            n = 0;                       // it stopped in the middle
            break;
        }
    }

out:
    pio_sm_set_enabled(pio, sm, false);
    if (n < 4 || n > sizeof(slot->data)) return -1;
    if (data[1] != USB_PID_DATA0 || crc != CRC16_RESIDUE) return -1;
    if ((n - 4) & 3u) return -1;         // not whole pairs
    return (int)(n - 4);
}

void __no_inline_not_in_flash_func(ubiqos_iq_frame)(uint32_t began)
{
    if (!on) return;

    uint32_t const used = get_time_us_32() - began;
    if (used > count.other_us_max) count.other_us_max = used;

    if (slot_in - slot_out >= IQ_SLOTS) { count.overruns++; frames_lost++; return; }

    iq_slot_t *s = &slots[slot_in % IQ_SLOTS];
    int n = -1;
    if (used > IQ_LATEST_US) count.late++;
    else n = iso_in(PIO_USB_PIO_PORT(0), s);

    if (n > 0) { count.packets++; missed_in_a_row = 0; }
    else {
        if (n == 0) { count.empty++; n = -1; }
        count.missed++;
        missed_in_a_row++;
    }
    s->len = (int16_t)n;
    __dmb();                             // the packet before the index
    slot_in++;

    uint32_t const all = get_time_us_32() - began;
    if (all > count.frame_us_max) count.frame_us_max = all;
}
#pragma GCC pop_options

// --- CORE 1'S LOOP ---------------------------------------------------------
static void ring_put(const uint8_t *from, uint32_t n)      // NULL: silence
{
    if (IQ_RING_BYTES - (ring_in - ring_out) < n) { count.dropped += n / 4u; return; }
    while (n) {
        uint32_t const at = ring_in % IQ_RING_BYTES;
        uint32_t part = IQ_RING_BYTES - at;
        if (part > n) part = n;
        if (from) { memcpy(ring + at, from, part); from += part; }
        else memset(ring + at, 0, part);
        __dmb();
        ring_in += part;
        n -= part;
    }
}

static void selected(tuh_xfer_t *xfer)
{
    selecting = false;
    if (xfer->daddr != dev_addr) return;
    bool const ok = xfer->result == XFER_RESULT_SUCCESS;
    if (ok) {
        missed_in_a_row = 0;
        frames_filled = frames_lost;
        __dmb();
        on = true;
    } else {
        count.refused++;
        select_after_ms = tusb_time_millis_api() + 100u;
    }
}

static void select_stream(void)
{
    if (selecting || (int32_t)(tusb_time_millis_api() - select_after_ms) < 0) return;
    // False while another control transfer is out. The next pass asks again.
    if (tuh_interface_set(dev_addr, itf_num, itf_alt, selected, 0)) selecting = true;
}

void ubiqos_iq_task(void)
{
    while (slot_out != slot_in) {
        __dmb();
        const iq_slot_t *s = &slots[slot_out % IQ_SLOTS];
        if (want) {
            if (s->len < 0) ring_put(NULL, IQ_FRAME_BYTES);
            else ring_put(s->data + 2, (uint32_t)s->len);
        }
        __dmb();
        slot_out++;
    }
    while (frames_filled != *(volatile uint32_t *)&frames_lost) {
        if (want) ring_put(NULL, IQ_FRAME_BYTES);
        frames_filled++;
    }

    if (dev_addr) {
        if (want && !on) select_stream();
        // Closed, it is not asked any more, and that is all. Alternate 0 is how
        // a sound card is told to be quiet, and this one takes it for good:
        // after it, alternate 1 gives empty packets, 42 times out of 42, until
        // the dongle loses its power -- a bus reset is not enough, and a reset
        // of this chip that leaves the port powered is only that. Not being
        // asked for a while does it no harm. Measured 26 Dec 2026.
        else if (!want && on) on = false;
        else if (on && missed_in_a_row > IQ_RESTART_AFTER) {
            on = false;                  // and the next pass switches it on again
            count.restarts++;
            select_after_ms = tusb_time_millis_api() + 20u;
        }
    }

    if (report_out_full && hid_there
        && tuh_hid_send_report(hid_addr, hid_instance, 0, report_out, sizeof(report_out))) {
        __dmb();
        report_out_full = false;
    }
}

// usbhost.c has the HID callbacks, because the keyboard's are the same ones.
static bool is_ours(uint8_t addr)
{
    uint16_t vid, pid;
    return tuh_vid_pid_get(addr, &vid, &pid) && vid == IQ_VID && pid == IQ_PID;
}

void ubiqos_iq_hid_mounted(uint8_t addr, uint8_t instance)
{
    if (!is_ours(addr)) return;
    hid_addr = addr;
    hid_instance = instance;
    hid_there = true;
}

void ubiqos_iq_hid_report(uint8_t addr, uint8_t instance, const uint8_t *report, uint16_t len)
{
    if (!hid_there || addr != hid_addr || instance != hid_instance) return;
    memset(report_in, 0, sizeof(report_in));
    memcpy(report_in, report, len < sizeof(report_in) ? len : sizeof(report_in));
    __dmb();
    report_in_full = true;
}

// --- THE CLASS DRIVER ------------------------------------------------------
static bool iq_init(void) { return true; }

// The audio streaming interface has two alternates. The first has no endpoint
// and is what the dongle starts in; the second has the one with the samples.
static bool iq_claim(uint8_t rhport, uint8_t addr, tusb_desc_interface_t const *itf, uint16_t max_len)
{
    (void)rhport;
    if (itf->bInterfaceClass != TUSB_CLASS_AUDIO
        || itf->bInterfaceSubClass != AUDIO_SUBCLASS_STREAMING
        || !is_ours(addr) || dev_addr) return false;

    uint8_t const *p = (uint8_t const *)itf, *const end = p + max_len;
    uint8_t alt = 0;
    for (; p < end && tu_desc_len(p); p = tu_desc_next(p)) {
        if (tu_desc_type(p) == TUSB_DESC_INTERFACE) {
            alt = ((tusb_desc_interface_t const *)p)->bAlternateSetting;
        } else if (tu_desc_type(p) == TUSB_DESC_ENDPOINT) {
            tusb_desc_endpoint_t const *e = (tusb_desc_endpoint_t const *)p;
            if (e->bmAttributes.xfer != TUSB_XFER_ISOCHRONOUS
                || tu_edpt_dir(e->bEndpointAddress) != TUSB_DIR_IN) continue;
            itf_num = itf->bInterfaceNumber;
            itf_alt = alt;
            ep_num = e->bEndpointAddress;
            return true;
        }
    }
    return false;
}

static bool iq_set_config(uint8_t addr, uint8_t itf)
{
    selecting = false;
    select_after_ms = tusb_time_millis_api();
    __dmb();
    dev_addr = addr;                     // from here it can be opened
    usbh_driver_set_config_complete(addr, itf);
    return true;
}

static bool iq_xfer(uint8_t addr, uint8_t ep, xfer_result_t result, uint32_t n)
{
    (void)addr; (void)ep; (void)result; (void)n;
    return true;                         // no transfer of ours goes this way
}

static void iq_gone(uint8_t addr)
{
    if (hid_there && addr == hid_addr) {
        hid_there = false;
        report_out_full = false;
    }
    if (dev_addr && addr == dev_addr) {
        on = false;
        dev_addr = 0;
    }
}

static usbh_class_driver_t const iq_class = {
    .name = "FUNcube", .init = iq_init, .deinit = iq_init, .open = iq_claim,
    .set_config = iq_set_config, .xfer_cb = iq_xfer, .close = iq_gone,
};

usbh_class_driver_t const *usbh_app_driver_get_cb(uint8_t *n)
{
    *n = 1;
    return &iq_class;
}

// --- THE DEVICE, ON CORE 0 -------------------------------------------------
static int32_t iq_open(void)
{
    if (!dev_addr || want) return -1;    // no dongle, or somebody has it
    if (!slots) slots = ubiqos_tlsf_malloc(ubiqos_mem_pool, IQ_SLOTS * sizeof(*slots));
    if (!ring && ubiqos_bulk_pool) ring = ubiqos_tlsf_malloc(ubiqos_bulk_pool, IQ_RING_BYTES);
    if (!slots || !ring) return -1;
    memset(&count, 0, sizeof(count));
    ring_out = ring_in;
    report_in_full = false;
    __dmb();
    want = true;
    return 0;
}

static int32_t iq_close(void) { want = false; return 0; }

static int32_t iq_write(const uint8_t *buf, uint32_t len) { (void)buf; (void)len; return -1; }

static int32_t iq_readable(void)
{
    if (!dev_addr) return 1;             // the end is always ready
    uint32_t const n = ring_in - ring_out;
    return n >= IQ_WAKE_BYTES ? (int32_t)n : 0;
}

static int32_t iq_read(uint8_t *buf, uint32_t len)
{
    uint32_t n = ring_in - ring_out;
    if (n < IQ_WAKE_BYTES && dev_addr) return 0;
    if (n > len) n = len;
    if (n > IQ_READ_MOST) n = IQ_READ_MOST;
    n &= ~3u;
    __dmb();
    for (uint32_t done = 0; done < n;) {
        uint32_t const at = ring_out % IQ_RING_BYTES;
        uint32_t part = IQ_RING_BYTES - at;
        if (part > n - done) part = n - done;
        memcpy(buf + done, ring + at, part);
        __dmb();
        ring_out += part;
        done += part;
    }
    return (int32_t)n;
}

// Unplugged, a read of nothing is the end and not a pause.
static int32_t iq_at_eof(void) { return !dev_addr; }

static int32_t iq_getstat(uint32_t code, void *data, uint32_t len)
{
    if (code == UBIQOS_SS_IQ_STATUS && len >= sizeof(ubiqos_iq_status_t)) {
        ubiqos_iq_status_t st = count;
        st.attached  = dev_addr != 0;
        st.streaming = on;
        st.waiting   = ring_in - ring_out;
        memcpy(data, &st, sizeof(st));
        return 0;
    }
    if (code == UBIQOS_SS_IQ_REPORT && len >= sizeof(report_in)) {
        if (!report_in_full) return -1;
        __dmb();
        memcpy(data, report_in, sizeof(report_in));
        report_in_full = false;
        return 0;
    }
    return -1;
}

static int32_t iq_setstat(uint32_t code, const void *data, uint32_t len)
{
    if (code != UBIQOS_SS_IQ_REPORT || len != sizeof(report_out)
        || !hid_there || report_out_full) return -1;
    report_in_full = false;
    memcpy(report_out, data, sizeof(report_out));
    __dmb();
    report_out_full = true;
    return 0;
}

const ubiqos_driver_t ubiqos_iq_driver = {
    .module_name = "iq",
    .open = iq_open, .write = iq_write, .read = iq_read, .close = iq_close,
    .readable = iq_readable, .at_eof = iq_at_eof,
    .getstat = iq_getstat, .setstat = iq_setstat,
};
