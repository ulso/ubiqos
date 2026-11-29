// hibouair -- scan for HibouAir sensors with a BleuIO dongle and list what
// they are measuring, one line per reading.
//
// Ctrl-C ends scanning.
//
// The dongle is an AT-command device on /dev/acm. Put into verbose mode it
// answers in JSON, which is why the parsing below looks for `"data":"` and not
// for a position in a line.
//
// A machine with no /dev/acm but a Bluetooth controller in its radio -- the
// Challenger's ESP32-C6 -- is heard through /dev/eh instead, as raw HCI: a
// passive scan, and each advertisement's manufacturer data handed to the same
// decoder. See run_hci.
//
// The sensors broadcast; nothing is connected to. Each advertisement carries
// manufacturer-specific data, and the layout of it is Smart Sensor Devices'
// own. It is not guessed here: it is taken from the parser in the
// pico-io-bridge Rust project, which has tests against captured frames.

#include <stdbool.h>
#include "../../common/ubiqos_stdio.h"
#include "../../common/ubiqos_hci.h"

// The reference HibouAir reader, and the SDK's worked example of one.
//
// New sensor models appear, and each may carry a beacon this does not decode
// yet. Such changes belong with whoever ships them, so an application built
// against the SDK carries its OWN reader under its own module name rather than
// waiting on this one -- see docs/the-sdk.md. What stays here is the version
// that is known to work against the sensors on the bench, which is what makes
// it useful to read.

#define AT_ECHO_OFF    "ATE0\r"
#define AT_VERBOSE_ON  "ATV1\r"
#define AT_CENTRAL     "AT+CENTRAL\r"

// Scan for advertisements containing this: the manufacturer-data AD type
// followed by Smart Sensor Devices' company id, little endian. Filtering in the
// dongle rather than here keeps everything else off the wire -- a room has
// thirty other beacons in it and each one would be a line to read and discard.
#define AT_SCAN        "AT+FINDSCANDATA=FF5B07\r"

#define CHUNK          128
#define LINE_MAX       224

// What the advertisement holds, once found.
#define HIBOU_COMPANY  0x075Bu
#define HIBOU_BEACON   0x05u        // the frame that carries readings; there is
                                    // another that alternates with it and does not
#define PULSE_ACM      1
#define PULSE_INTR     2   // ctrl-C, asked for with ubiqos_catch_intr
// Twenty, which is 1280 bytes of this module's data and four times what this
// flat holds. It was eight, which is the kind of number that works until the
// day somebody has nine -- and the ninth was dropped without a word, so the
// only symptom was a sensor missing from a web page.
#define MAX_SENSORS    20
#define REDRAW_MS      2000
// A sensor not heard for this long is taken off the table. Without it, one
// that was switched off stayed on every page with its last reading for as
// long as the scan ran: on the Challengers, a CO2/noise sensor unplugged in
// the evening was still there the next morning (29 Nov 2026). Five minutes,
// so that one that is only hard to hear does not come and go.
#define SILENT_MS      300000u

// The dongle is set up by commands it forgets, and one that has gone quiet for
// this long is set up again. Sensors advertise several times a second, so
// fifteen seconds of nothing is not a slow room -- see dongle_wake.
#define QUIET_MS       15000u

// Where the readings go for httpd, and the name they are written under first.
#define SENSORS_PATH "/tmp/sensors.json"
#define SENSORS_NEW  "/tmp/sensors.new"   // written, then renamed over SENSORS_PATH

// What a BleuIO is, by its USB id: both kinds, the Pro and the older one, are
// 2DCF:6002 when working. The older one comes up first as its own bootloader,
// 2DCF:6001, for some seconds; what was said to it then went to the bootloader.
#define BLEUIO_ID      0x2DCF6002u

// The board types, from dxbleuio/src/models/hibouair.rs. What a sensor does not
// have it reports as zero, which is why one of these will show CO2 0 for ever
// and it is not a fault.
//
// A table of characters and not a switch returning string literals. The switch
// is the first trap docs/writing-modules.md warns about and it caught this on
// the first build: the literals become a table of pointers, the linker writes
// absolute addresses into it, and the module is refused. Here the names are
// values inside the table itself, so they travel with it.
static const struct { uint8_t code; char name[10]; } board_types[] = {
    { 0x02, "temp/hum " }, { 0x03, "PM       " }, { 0x04, "CO2      " },
    { 0x05, "NO2 wifi " }, { 0x06, "CO2 batt " }, { 0x07, "NO2 lte  " },
    { 0x08, "PIR      " }, { 0x09, "CO2/noise" }, { 0x0A, "duo mstr " },
    { 0x0B, "duo slv  " }, { 0x14, "matrix   " },
};

static const char *board_type_name(uint8_t t)
{
    static const char unknown[10] = "unknown  ";
    for (uint32_t i = 0; i < sizeof(board_types) / sizeof(board_types[0]); i++)
        if (board_types[i].code == t)
            return board_types[i].name;
    return unknown;
}

// 0 = old, 1 = resistance, 2 = ppm, 3 = IAQ.
// 0 is an older encoding, 1 a gas resistance, 2 parts per million, 3 an air
// quality index -- and the same sensor sends different ones in successive
// advertisements, so the unit belongs to the reading rather than to the sensor.
static const char *voc_unit(uint8_t t)
{
    static const char units[4][4] = { "raw", "ohm", "ppm", "IAQ" };
    return units[t < 4 ? t : 0];
}

// Type 2 is hundredths of a ppm and every other type is a plain number. This
// printed the raw value for years: the dxbleuio parser divides by 100 there and
// nowhere else, and its test frame asserts 62 -> 0.62.
static void voc_text(char *out, uint32_t cap, uint32_t v, uint8_t type)
{
    if (type == 2)
        snprintf(out, cap, "%lu.%02lu %s", (unsigned long)(v / 100),
                 (unsigned long)(v % 100), voc_unit(type));
    else
        snprintf(out, cap, "%lu %s", (unsigned long)v, voc_unit(type));
}

typedef struct {
    uint32_t board;
    char     addr[20];
    uint8_t  type;
    uint8_t  voc_type;
    int32_t  temp;          // tenths
    uint32_t hum, bar, voc, pm1, pm25, pm10, co2;
    uint32_t als;               // ambient light, or a noise level byte-swapped
    uint32_t heard;             // ubiqos_ticks_now() at its latest beacon
    bool     used;
} sensor_t;
_Static_assert(sizeof(sensor_t) % 4 == 0, "drop_silent copies it in words");

// Eight kilobytes, because the table above is over a kilobyte and the default
// four have to hold the thread-local data AND the stack. Raising the number of
// sensors without raising this would have paid for the last of them with the
// stack, and a module's stack has no guard: it would have written through
// whatever sat under it and said nothing. Kept at eight after the table came
// back down to twenty -- what the stack actually needs has not been measured,
// and four kilobytes minus a kilobyte and a half is not where to find out.
UBIQOS_MEM_SIZE(8192);

__thread sensor_t sensors[MAX_SENSORS];
__thread uint32_t sensor_count;
__thread bool     said_full;
__thread uint32_t drawn_rows;

UBIQOS_LIBC_DEFINE

__thread uint8_t buf[CHUNK];
__thread char    line[LINE_MAX];
__thread uint32_t line_len;
__thread uint32_t dongle_heard;        // ticks at the dongle's last whole line
__thread bool     dongle_quiet;        // said so already
__thread uint32_t wakes_unanswered;    // set-ups sent since it last said anything
__thread bool     waiting_bleuio;      // nothing that is a BleuIO on the socket
__thread bool     said_no_reset;       // told the user this machine cannot reset it
__thread bool     via_radio;           // hearing through /dev/eh, not a BleuIO

/**
 * flush_input -- empty receive buffer.
 */
static int32_t flush_input(int32_t dev)
{
    while (ubiqos_readable(dev) > 0) {
        int32_t n = ubiqos_read(dev, buf, sizeof(buf));
        if (n < 0)
            return -1;
    }

    return 0;
}

/**
 * send_command -- send AT command to BLE dongle.
 */
static int32_t send_command(int32_t dev, const char *cmd)
{
    if (flush_input(dev) < 0)
        return -1;

    return write(dev, cmd, strlen(cmd));
}

// Is a BleuIO on the socket? A kernel from before UBIQOS_SS_ACM_ID cannot say,
// and then whatever is there is taken to be one, as it always was.
static bool bleuio_here(int32_t dev)
{
    uint32_t id = 0;
    if (ubiqos_getstat(dev, UBIQOS_SS_ACM_ID, &id, sizeof id) != 0) return true;
    return id == BLEUIO_ID;
}

// Ctrl-C ends a scan, and a carriage return after it ends the stray line a
// dongle that was not scanning would otherwise begin its next command with.
static void dongle_break(int32_t dev)
{
    write(dev, "\x03", 1);
    ubiqos_sleep(150);
    write(dev, "\r", 1);
    ubiqos_sleep(50);
}

// No echo, verbose, central, scanning. The scan command's write is the answer:
// it fails when there is nothing behind /dev/acm.
static int32_t dongle_setup(int32_t dev)
{
    send_command(dev, AT_ECHO_OFF);   ubiqos_sleep(200);
    send_command(dev, AT_VERBOSE_ON); ubiqos_sleep(200);
    send_command(dev, AT_CENTRAL);    ubiqos_sleep(400);
    flush_input(dev);
    line_len = 0;
    dongle_heard = ubiqos_ticks_now();
    return send_command(dev, AT_SCAN);
}

// The readings, gone. Nothing is scanning, and a page showing readings as old
// as they are ever going to get looks exactly like a page showing now.
static void forget_sensors(void)
{
    sensor_count = 0;
    ubiqos_fs_remove(SENSORS_PATH);
}

// A dongle that has said nothing for QUIET_MS is set up again -- unplugged and
// put back, or updated, it remembers nothing it was told.
//
// One that takes a set-up and answers not a word has stopped behind its USB
// side: the older BleuIO does that after hours, taking every command and
// answering none, and no command reaches anything that listens. The second
// such set-up asks the kernel to reset the USB bus, which brings it back. A
// machine that cannot -- PIO-USB with a hub, like the Fruit Jam, where the
// reset would take the keyboard along -- says once what is needed instead.
// Replugging the dongle is not always enough there: when another device is
// pulled out of the Fruit Jam, its CH334F hub can stop passing anything at
// all, and only taking the board's power away brings the hub back (seen
// 26 Nov 2026, Keybridge pulled, BleuIO silent, replugging it changed nothing).
static void dongle_wake(int32_t dev)
{
    if (!dongle_quiet) {
        printf("hibouair: nothing from the dongle for %lu s; setting it up again\n",
               (unsigned long)(QUIET_MS / 1000u));
        dongle_quiet = true;
    }
    if (++wakes_unanswered >= 2) {
        if (ubiqos_setstat(dev, UBIQOS_SS_ACM_RESET, 0, 0) == 0) {
            printf("hibouair: the dongle answers nothing; resetting its USB bus\n");
            wakes_unanswered = 0;
            dongle_heard = ubiqos_ticks_now();
            return;
        }
        if (!said_no_reset) {
            printf("hibouair: the dongle answers nothing, and this machine cannot reset\n"
                   "          it -- unplug it and put it back; if it still says nothing,\n"
                   "          take the power from the board for a moment\n");
            said_no_reset = true;
        }
    }
    dongle_break(dev);
    dongle_setup(dev);
}

static int hex_digit(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/**
 * find_payload -- locate the manufacturer data in a JSON line and unpack it.
 *
 * The line looks like {"S":2,"addr":"[1]DA:84:...","data":"0201061BFF5B07..."},
 * and d points at its "data" (see data_field). Inside the hex, FF5B07 marks
 * the start of what we want: the AD type followed by the company id. Returns
 * how many bytes were unpacked from the 5B onwards, or 0 if this line is not
 * one of ours.
 */
static uint32_t find_payload(const char *d, uint8_t *out, uint32_t max)
{
    d += 8;

    const char *m = strstr(d, "FF5B07");
    if (!m)
        return 0;
    m += 2;                         // step over the AD type; keep the company id

    uint32_t n = 0;
    while (n < max) {
        int hi = hex_digit(m[0]);
        int lo = hi < 0 ? -1 : hex_digit(m[1]);
        if (lo < 0)
            break;
        out[n++] = (uint8_t)((hi << 4) | lo);
        m += 2;
    }
    // The hex ends where the string does, or the line was cut inside it and
    // what follows belongs to somebody else.
    if (n < max && *m != '"')
        return 0;
    return n;
}

static uint32_t le16(const uint8_t *b, uint32_t at)
{
    return (uint32_t)b[at] | ((uint32_t)b[at + 1] << 8);
}

/**
 * remember -- decode one advertisement into the table.
 *
 * The field layout is from pico-io-bridge/src/bleuio.rs and the struct in
 * dxbleuio/src/models/hibouair.rs. Everything is little endian except the CO2
 * reading, which is not, and that is not a mistake here.
 */
static void remember(const uint8_t *b, uint32_t n, const char *addr)
{
    if (n < 26 || le16(b, 0) != HIBOU_COMPANY || b[2] != HIBOU_BEACON)
        return;                     // the other frame type, or not a HibouAir

    uint32_t board = ((uint32_t)b[4] << 16) | ((uint32_t)b[5] << 8) | b[6];

    sensor_t *e = 0;
    for (uint32_t i = 0; i < sensor_count; i++)
        if (sensors[i].board == board) { e = &sensors[i]; break; }
    if (!e) {
        if (sensor_count >= MAX_SENSORS) {
            // Once, and then never again: this runs for every beacon, and a
            // room full of sensors would otherwise fill the screen with it.
            if (!said_full) {
                said_full = true;
                printf("hibouair: more than %d sensors here; the rest are not shown\n",
                       MAX_SENSORS);
            }
            return;
        }
        e = &sensors[sensor_count++];
        e->board = board;
        e->used = true;
    }
    // Every time, not only the first: a sensor's address is whatever its
    // latest beacon came from, and one bad line must not stay on the screen.
    uint32_t i = 0;
    while (i < sizeof(e->addr) - 1 && addr[i]) { e->addr[i] = addr[i]; i++; }
    e->addr[i] = 0;

    e->type     = b[3];
    e->voc_type = b[25];
    e->temp     = (int32_t)(int16_t)le16(b, 11);
    e->bar      = le16(b, 9);
    e->hum      = le16(b, 13);
    e->voc      = le16(b, 15);
    e->pm1      = le16(b, 17);
    e->pm25     = le16(b, 19);
    e->pm10     = le16(b, 21);
    e->als      = le16(b, 7);
    e->co2      = ((le16(b, 23) & 0xffu) << 8) | (le16(b, 23) >> 8);
    e->heard    = ubiqos_ticks_now();
}

// Sensors not heard for SILENT_MS, gone from the table. The rest keep their
// order, so a row does not jump on the screen because another one left.
static void drop_silent(void)
{
    uint32_t now = ubiqos_ticks_now(), kept = 0;
    for (uint32_t i = 0; i < sensor_count; i++) {
        if (now - sensors[i].heard >= SILENT_MS)
            continue;
        if (kept != i) {
            // Word by word: a structure assignment is a call to memcpy, and a
            // module has none. Volatile, so that the loop is not turned back
            // into one.
            const uint32_t *from = (const uint32_t *)&sensors[i];
            volatile uint32_t *to = (volatile uint32_t *)&sensors[kept];
            for (uint32_t w = 0; w < sizeof(sensor_t) / 4; w++)
                to[w] = from[w];
        }
        kept++;
    }
    if (kept < sensor_count)
        said_full = false;      // there is room again, and it may fill again
    sensor_count = kept;
}

/**
 * redraw -- the whole table, in place.
 *
 * One line per sensor, rewritten where it stands rather than appended, because
 * a beacon that speaks ten times a second is a waterfall otherwise. The cursor
 * goes back up over what was printed last time; the console and the serial line
 * take the same escape sequence.
 */
// --- PUBLISHING ------------------------------------------------------------
// The sensors live in this process's memory and nothing else can see them, so
// a web page cannot show what the table shows. They are written out as JSON
// instead, to a file in /tmp -- which is a tmpfs in PSRAM, so this costs a copy
// and no card traffic.
//
// A file rather than a message interface, and the choice was Ulf's: it needs no
// IPC, it does not turn a command into a daemon that something must know how to
// ask, and the result can be read with cat. httpd then serves it as it serves
// any other file, which is why /api/sensors needed almost no code in the
// server.
//
// Written in place, because this filesystem has no rename. So a reader can in
// principle catch a half-written file -- the window is one truncate and a few
// hundred bytes into PSRAM, against a reader that asks every two seconds -- and
// the page treats a parse failure as "not this time" rather than as an error.
// Saying so is better than a comment claiming an atomicity that is not there.
//
// Two writers of this path would race. There is one scanner, because there is
// one dongle.

static void put_str(int32_t fd, const char *s)
{
    uint32_t n = 0;
    while (s[n]) n++;
    ubiqos_write(fd, s, n);
}

// A tenths-of-a-unit integer as a decimal with one place. Every reading the
// dongle gives arrives this way except CO2 and VOC, which are whole numbers.
// Offset 7 is light or noise, depending on the model. On the CO2/noise model
// (0x09) it is the sound amplitude, stored big-endian where everything else is
// little-endian, and the level is 20 log10(amplitude) dB SPL: 220265's beacon
// said 79 and 85 on 15 Sep 2026, which is 38.0 and 38.6 dB, and the HibouAir
// app said 39. On the other models it is read as light in lux, which was
// checked against the app on the PM model only. This used to go out as one
// field, alsNoise, and a model reading it called a noise sensor a light one.
#define BOARD_NOISE 0x09u

// log2(v) in 16.16 fixed point, as airview computes it: the integer part is the
// top bit, the fraction comes from squaring the remainder, a bit per round.
static uint64_t log2_16(uint32_t v)
{
    uint32_t n = 0, x = v;
    while (x > 1) { x >>= 1; n++; }
    uint64_t y = ((uint64_t)v << 16) >> n;      // 1.0 <= y < 2.0
    uint32_t frac = 0;
    for (uint32_t i = 0; i < 16; i++) {
        y = (y * y) >> 16;
        frac <<= 1;
        if (y >= (2u << 16)) { y >>= 1; frac |= 1u; }
    }
    return ((uint64_t)n << 16) | frac;
}

// 20 log10(v) in tenths of a dB: 200 / log2(10) = 60.206, as 3945660 in 16.16.
static uint32_t db_spl_tenths(uint32_t v)
{
    return (uint32_t)((log2_16(v) * 3945660u + (1ull << 31)) >> 32);
}

static void put_tenths(int32_t fd, int32_t v)
{
    char b[16];
    uint32_t n = 0;
    if (v < 0) { b[n++] = '-'; v = -v; }
    uint32_t whole = (uint32_t)v / 10, frac = (uint32_t)v % 10;
    char t[12]; uint32_t m = 0;
    do { t[m++] = (char)('0' + whole % 10); whole /= 10; } while (whole);
    while (m) b[n++] = t[--m];
    b[n++] = '.';
    b[n++] = (char)('0' + frac);
    ubiqos_write(fd, b, n);
}

static void put_u32(int32_t fd, uint32_t v)
{
    char t[12]; uint32_t m = 0;
    do { t[m++] = (char)('0' + v % 10); v /= 10; } while (v);
    char b[12]; uint32_t n = 0;
    while (m) b[n++] = t[--m];
    ubiqos_write(fd, b, n);
}

// Hundredths, as JSON's own decimal rather than a scaled integer.
static void put_tenths100(int32_t fd, uint32_t v)
{
    put_u32(fd, v / 100);
    ubiqos_write(fd, ".", 1);
    char b[2] = { (char)('0' + (v / 10) % 10), (char)('0' + v % 10) };
    ubiqos_write(fd, b, 2);
}

static bool publish_to(const char *path)
{
    int32_t fd = ubiqos_open_flags(path,
                                   UBIQOS_O_WRONLY | UBIQOS_O_CREAT | UBIQOS_O_TRUNC);
    if (fd < 0)
        return false;                // no /tmp is not a reason to stop scanning

    put_str(fd, "{\"sensors\":[");
    for (uint32_t i = 0; i < sensor_count; i++) {
        sensor_t *e = &sensors[i];
        if (i) put_str(fd, ",");
        put_str(fd, "{\"board\":\"");
        // The board number is hex everywhere else it is shown -- on the table,
        // on the dongle's own label -- so it is a string here rather than a
        // number a reader would have to know to format.
        {
            static const char hex[] = "0123456789ABCDEF";
            char h[6];
            for (int k = 0; k < 6; k++) h[k] = hex[(e->board >> (20 - 4 * k)) & 0xf];
            ubiqos_write(fd, h, 6);
        }
        put_str(fd, "\",\"addr\":\"");
        put_str(fd, e->addr);
        put_str(fd, "\",\"type\":\"");
        {
            // Trimmed: the table's names are padded to a fixed width so the
            // columns line up, and a page does its own alignment.
            const char *t = board_type_name(e->type);
            uint32_t n = 0, last = 0;
            while (t[n]) { if (t[n] != ' ') last = n + 1; n++; }
            ubiqos_write(fd, t, last);
        }
        put_str(fd, "\",\"temp\":");     put_tenths(fd, e->temp);
        put_str(fd, ",\"humidity\":");   put_tenths(fd, (int32_t)e->hum);
        put_str(fd, ",\"pressure\":");   put_tenths(fd, (int32_t)e->bar);
        put_str(fd, ",\"voc\":");
        // Hundredths when the unit is ppm, a plain number otherwise. A reader
        // of this had no way to know that and was told 62 for 0.62.
        if (e->voc_type == 2) put_tenths100(fd, e->voc);
        else                  put_u32(fd, e->voc);
        put_str(fd, ",\"vocUnit\":\"");  put_str(fd, voc_unit(e->voc_type));
        put_str(fd, "\",\"co2\":");      put_u32(fd, e->co2);
        put_str(fd, ",\"pm1\":");        put_tenths(fd, (int32_t)e->pm1);
        put_str(fd, ",\"pm25\":");       put_tenths(fd, (int32_t)e->pm25);
        put_str(fd, ",\"pm10\":");       put_tenths(fd, (int32_t)e->pm10);
        if (e->type == BOARD_NOISE) {
            const uint32_t amplitude = ((e->als & 0xffu) << 8) | (e->als >> 8);
            put_str(fd, ",\"noiseDbSpl\":");
            if (amplitude < 2) put_str(fd, "null");
            else               put_tenths(fd, (int32_t)db_spl_tenths(amplitude));
        } else {
            put_str(fd, ",\"lightLux\":");  put_u32(fd, e->als);
        }
        put_str(fd, "}");
    }
    put_str(fd, "],\"count\":");
    put_u32(fd, sensor_count);
    // What is doing the hearing, for the page to say: the same page is served
    // by a Fruit Jam with a dongle and by a Challenger with none.
    put_str(fd, via_radio ? ",\"source\":\"the radio's own Bluetooth\"}\n"
                          : ",\"source\":\"BleuIO scanner over the USB host\"}\n");
    ubiqos_close(fd);
    return true;
}

// Written under another name and renamed over the old one, so that httpd
// never reads it half written. In place it was rewritten with O_TRUNC, which
// removes the file first, and a poll landing in that moment was told nothing
// was scanning; one landing mid-write got a truncated answer. Renaming is one
// step for the filesystem server, and a reader sees the old file or the new.
// A /tmp that cannot rename gets the file written in place, as before.
static void publish(void)
{
    if (publish_to(SENSORS_NEW) && ubiqos_fs_rename(SENSORS_NEW, SENSORS_PATH) == 0)
        return;
    ubiqos_fs_remove(SENSORS_NEW);
    publish_to(SENSORS_PATH);
}

static void redraw(void)
{
    if (drawn_rows)
        printf("\x1b[%luA", (unsigned long)drawn_rows);

    printf("board   address            type       temp    humid   press     VOC        CO2   PM1/2.5\x1b[K\n");
    for (uint32_t i = 0; i < sensor_count; i++) {
        sensor_t *e = &sensors[i];
        char vt[16];
        voc_text(vt, sizeof vt, e->voc, e->voc_type);
        printf("%06lX  %-17s  %s  %ld.%ld C  %lu.%lu %%  %lu.%lu  %9s  %4lu  %lu.%lu/%lu.%lu\x1b[K\n",
               (unsigned long)e->board, e->addr, board_type_name(e->type),
               (long)(e->temp / 10), (long)(e->temp < 0 ? -(e->temp % 10) : e->temp % 10),
               (unsigned long)(e->hum / 10), (unsigned long)(e->hum % 10),
               (unsigned long)(e->bar / 10), (unsigned long)(e->bar % 10),
               vt,
               (unsigned long)e->co2,
               (unsigned long)(e->pm1 / 10),  (unsigned long)(e->pm1 % 10),
               (unsigned long)(e->pm25 / 10), (unsigned long)(e->pm25 % 10));
    }
    // Rows left from a longer table, when a sensor has dropped off it.
    printf("\x1b[J");
    drawn_rows = sensor_count + 1;
}

/**
 * take_address -- the sender's address out of the same JSON object, between
 * its start s and its "data" at end, without the [0]/[1] address-type prefix
 * the dongle puts in front of it.
 */
static void take_address(const char *s, const char *end, char *out, uint32_t max)
{
    out[0] = 0;
    const char *a = strstr(s, "\"addr\":\"");
    if (!a || a >= end)
        return;
    a += 8;
    if (a[0] == '[' && a[2] == ']')
        a += 3;

    uint32_t i = 0;
    while (i < max - 1 && a[i] && a[i] != '"') {
        out[i] = a[i];
        i++;
    }
    out[i] = 0;
}

/**
 * data_field -- the line's "data", and through obj the start of the JSON object
 * it is in. A line can hold the head of one advertisement and the whole of the
 * next: bytes lost on the way, or two programs reading the dongle at once, each
 * taking half of what it says. Read from the start of the line, the address
 * would be one sensor's and the readings another's -- 22008C was shown with
 * 22026A's address that way (27 Nov 2026). So both are taken from the object
 * that holds the data, and nothing before its brace is looked at.
 */
static const char *data_field(const char *s, const char **obj)
{
    // The last one: the end of a joined line is the advertisement that came
    // whole, and the head before it is what was cut.
    const char *d = 0;
    for (const char *f = strstr(s, "\"data\":\""); f; f = strstr(f + 1, "\"data\":\""))
        d = f;
    if (!d)
        return 0;
    const char *o = d;
    while (o > s && *o != '{')
        o--;
    if (*o != '{')
        return 0;
    *obj = o;
    return d;
}

/**
 * consume -- feed bytes in, and act on every complete line.
 */
static void consume(const uint8_t *p, uint32_t n)
{
    char addr[20];
    uint8_t payload[32];

    for (uint32_t i = 0; i < n; i++) {
        if (p[i] == '\r')
            continue;
        if (p[i] != '\n') {
            if (line_len < LINE_MAX - 1)
                line[line_len++] = (char)p[i];
            continue;
        }
        line[line_len] = 0;
        if (line_len) {
            dongle_heard = ubiqos_ticks_now();
            dongle_quiet = false;
            wakes_unanswered = 0;
            said_no_reset = false;
            const char *obj = 0;
            const char *d = data_field(line, &obj);
            uint32_t got = d ? find_payload(d, payload, sizeof(payload)) : 0;
            if (got) {
                take_address(obj, d, addr, sizeof(addr));
                remember(payload, got, addr);
            }
        }
        line_len = 0;
    }
}

// --- THE RADIO'S OWN CONTROLLER ---------------------------------------------
// Where the BleuIO filters in the dongle, this hears every advertiser in the
// room -- twenty reports a second on the bench -- and throws away what is not
// HibouAir's. Cheap: a report is a few bytes to look at, and the controller
// keeps no more than eight before the driver drops the rest.

static void hci_address(const uint8_t *a, char *out)
{
    static const char hex[] = "0123456789ABCDEF";
    char *o = out;
    for (int i = 5; i >= 0; i--) {             // the wire has it backwards
        *o++ = hex[a[i] >> 4];
        *o++ = hex[a[i] & 15];
        if (i) *o++ = ':';
    }
    *o = 0;
}

// Sensors advertise several times a second; a controller that has sent no
// report of theirs for this long has stopped scanning, not lost them all.
#define HCI_QUIET_MS 15000u
#define HCI_POLL_MS  50u    // the driver holds eight; twenty a second fill it in 400 ms

static void run_hci(bool quiet)
{
    int32_t dev = ubiqos_open("/dev/eh");
    bool waited = false;
    while (dev < 0) {
        if (!waited) printf("hibouair: no /dev/acm, and waiting for the radio on /dev/eh\n");
        waited = true;
        ubiqos_sleep(1000);
        dev = ubiqos_open("/dev/eh");
    }

    // Started at boot, this is here before the network: the key store opens
    // and `wifi auto` starts at the same moment as the boot script, and a join
    // not yet begun cannot be waited out by ubiqos_hci_power_on. So up to half
    // a minute for it to have happened, one way or the other; a board with no
    // network to join spends that once.
    for (int i = 0; i < 300; i++) {
        uint32_t state = 0;
        if (ubiqos_getstat(dev, UBIQOS_SS_EH_JOINED, &state, sizeof state) < 0 || state >= 2) break;
        ubiqos_sleep(100);
    }

    // A radio whose firmware has no Bluetooth controller -- a Challenger's C6
    // still on the AT firmware it shipped with -- is said once, with what to
    // do about it, and then asked again quietly once a minute. It said so every
    // ten seconds, twice, for as long as it ran; started at boot, that was the
    // console for ever, until somebody killed it.
    via_radio = true;
    ubiqos_hci_power_on(dev, false);
    if (ubiqos_hci_scan_start(dev) != 0) {
        printf("hibouair: the radio's Bluetooth will not scan. It needs UbiqOS's\n"
               "  ESP-Hosted with the Bluetooth controller -- see docs/challenger.md.\n"
               "  Asking again once a minute, without saying so.\n");
        do {
            ubiqos_sleep(60000);
            ubiqos_hci_power_on(dev, true);
        } while (ubiqos_hci_scan_start(dev) != 0);
        printf("hibouair: the radio's Bluetooth is up; scanning\n");
    }

    ubiqos_catch_intr(PULSE_INTR);
    if (!quiet) printf("scanning through the radio; ctrl-C to stop\n\n");

    uint32_t next_draw = ubiqos_ticks_now() + REDRAW_MS;
    uint32_t heard = ubiqos_ticks_now();
    uint32_t restarts = 0;          // scans started again with nothing heard
    uint8_t ev[UBIQOS_HCI_EVENT_MAX];
    char addr[20];

    for (;;) {
        // The driver cannot wake us for HCI, so this asks; the wait is a
        // receive rather than a sleep so that ctrl-C still gets through.
        ubiqos_msg_t m;
        if (ubiqos_receive_tmo(&m, HCI_POLL_MS) == 0 && m.type == PULSE_INTR) {
            ubiqos_hci_scan_stop(dev);
            if (!quiet) printf("\nhibouair: scan stopped\n");
            ubiqos_fs_remove(SENSORS_PATH);     // stale the moment it stops
            break;
        }

        int32_t n;
        while ((n = ubiqos_hci_recv(dev, ev, sizeof ev)) > 0) {
            ubiqos_hci_report_t r;
            if (!ubiqos_hci_report(ev, n, &r)) continue;
            uint32_t len = 0;
            const uint8_t *v = ubiqos_hci_ad(&r, 0xFF, &len);
            if (!v || len < 2 || le16(v, 0) != HIBOU_COMPANY) continue;
            heard = ubiqos_ticks_now();
            if (restarts) {
                printf("hibouair: hearing sensors again\n");
                restarts = 0;
            }
            hci_address(r.addr, addr);
            remember(v, len, addr);
        }

        // Nothing for a while: the scan is started again, and if the
        // controller will not take it, it is switched on first. A radio that
        // restarted underneath us -- the Challengers' C6 did, when the Mac
        // they hung from was unplugged -- comes back with its Bluetooth off,
        // and only starting the scan again left it off for two hours, with
        // this line on the console every fifteen seconds. Said the first time
        // and every tenth after it now, and once more when sensors are heard.
        if (ubiqos_ticks_now() - heard >= HCI_QUIET_MS) {
            if (restarts == 0 || restarts % 10 == 9)
                printf("hibouair: nothing heard for %lu s; starting the scan again\n",
                       (unsigned long)((restarts + 1) * (HCI_QUIET_MS / 1000u)));
            restarts++;
            forget_sensors();
            if (ubiqos_hci_scan_start(dev) != 0) {
                ubiqos_hci_power_on(dev, true);
                ubiqos_hci_scan_start(dev);
            }
            heard = ubiqos_ticks_now();
        }

        if ((int32_t)(ubiqos_ticks_now() - next_draw) >= 0) {
            drop_silent();
            if (!quiet) redraw();
            publish();
            next_draw = ubiqos_ticks_now() + REDRAW_MS;
        }
    }

    ubiqos_close(dev);
}

// How many other processes run this module. The table holds this one too,
// so one is taken off what is found.
static uint32_t others_running(void)
{
    static const char me[] = "hibouair";
    uint32_t n = 0;
    for (uint32_t slot = 0; slot < UBIQOS_PS_SLOTS; slot++) {
        ubiqos_psinfo_t p;
        if (ubiqos_psinfo(slot, &p) < 0 || p.state == UBIQOS_PS_ZOMBIE)
            continue;
        uint32_t k = 0;
        while (me[k] && p.name[k] == me[k]) k++;
        if (!me[k] && !p.name[k]) n++;
    }
    return n ? n - 1 : 0;
}

void module_main(int argc, char **argv)
{
    if (ubiqos_help(argc, argv,
            "usage: hibouair [-q]\n\n"
            "Scans for HibouAir sensors on the BleuIO dongle and shows a live\n"
            "table. Ctrl-C tells the dongle to stop and exits. A machine with no\n"
            "/dev/acm scans with its radio's own Bluetooth instead, over /dev/eh.\n\n"
            "Either way the readings are written to /tmp/sensors.json, which is\n"
            "what httpd serves at /api/sensors. -q draws no table, which is what\n"
            "it wants in the background: 'hibouair -q &'.\n\n"
            "A dongle that is not there yet is waited for, so this can be\n"
            "started from /sd/startup; one that goes quiet is set up again, and\n"
            "one that stops answering altogether has its USB bus reset where the\n"
            "machine can. 'kill hibouair' stops it.\n")) return;

    // Quiet is for the background. A table drawn by a process nobody is looking
    // at is not merely wasted -- it lands on whatever terminal the shell was
    // using, in the middle of somebody else's output.
    bool quiet = false;
    for (int i = 1; i < argc; i++)
        if (argv[i][0] == '-' && argv[i][1] == 'q' && !argv[i][2]) quiet = true;

    // One reader per dongle. A second one does not see what the first is told:
    // each read takes what is there, so both get halves of lines, and the
    // second's ctrl-C stops the scan under the first. The agent's `run
    // hibouair`, beside the one /sd/startup began, did exactly that.
    if (others_running() > 0) {
        printf("hibouair: already running, and that one has the dongle.\n"
               "Its readings are in %s; 'kill hibouair' stops it.\n", SENSORS_PATH);
        return;
    }

    int32_t dev = ubiqos_open("/dev/acm");
    if (dev < 0) {
        run_hci(quiet);
        return;
    }

    // The dongle may not be there yet. Started from /sd/startup, this runs
    // while the USB host is still finding what sits behind the hub, and an
    // older BleuIO spends its first seconds as its own bootloader. So it is
    // waited for, however long that takes -- a service that gave up would need
    // somebody to start it again by hand -- and nothing is said to the socket
    // until a BleuIO is in it. A write is what finally tells: /dev/acm opens
    // whether or not anything is plugged in, and a lone CR is one the dongle's
    // AT parser ignores.
    bool waited = false;
    while (!bleuio_here(dev) || write(dev, "\r", 1) < 0) {
        if (!waited) printf("hibouair: waiting for a BleuIO on /dev/acm\n");
        waited = true;
        ubiqos_sleep(500);
    }
    // One that has only just enumerated gets a moment before it is spoken to.
    if (waited)
        ubiqos_sleep(1000);

    if (dongle_setup(dev) < 0) {
        printf("hibouair: the dongle will not start scanning\n");
        return;
    }

    // Ctrl-C arrives as a pulse rather than ending the process, so the dongle
    // can be told to stop before we go. Killed outright it would keep scanning
    // and keep talking into a machine that is no longer listening -- and the
    // next program to open it would find a stream already running.
    ubiqos_catch_intr(PULSE_INTR);

    if (!quiet) printf("scanning; ctrl-C to stop\n\n");

    uint32_t next_draw = ubiqos_ticks_now() + REDRAW_MS;

    // Armed rather than polled: the process is off the run queue until the
    // dongle actually says something, instead of asking it every couple of
    // milliseconds and being told no.
    for (;;) {
        ubiqos_arm(dev, PULSE_ACM);

        // A second at most, so that a dongle that has gone away or gone quiet
        // is noticed even when it says nothing at all.
        ubiqos_msg_t m;
        int32_t from = ubiqos_receive_tmo(&m, 1000);

        if (from == 0 && m.type == PULSE_INTR) {
            // The dongle stops scanning on a bare Ctrl-C, the same key that
            // brought us here. Half a second is what the kernel allows before
            // it ends the process regardless, which is far more than this needs.
            static const char stop[] = "\x03";
            ubiqos_write(dev, stop, 1);
            ubiqos_sleep(100);
            if (!quiet) printf("\nhibouair: told the dongle to stop\n");
            // The readings are stale the moment the scan stops, and a page
            // showing yesterday's air as though it were now is worse than a
            // page showing nothing.
            ubiqos_fs_remove(SENSORS_PATH);
            break;
        }

        // A pulse says there WAS something to read when it was sent, not that
        // there still is. dongle_setup empties the dongle's answers itself,
        // and the pulse they raised is still queued when it returns: read on
        // it, and the read waits for the dongle's next line -- for ever in a
        // room with no sensor, with no wake, no publish and no clean stop on
        // ctrl-C in the meantime. Each such read also lets the arm raise the
        // next pulse, so one stale pulse is never used up. Ask first. airview
        // on the 4.3B froze its screen this way (a customer, 25 Nov 2026).
        if (from == 0 && ubiqos_readable(dev) > 0) {
            int32_t n = ubiqos_read(dev, buf, sizeof(buf));
            if (n < 0) {
                printf("hibouair: the dongle is gone\n");
                break;
            }
            if (n > 0)
                consume(buf, (uint32_t)n);
        }

        // Nothing is said to the socket while no BleuIO is in it -- pulled out,
        // being reset, or an older one in its bootloader -- and when one is
        // there again it is set up from the beginning.
        if (!bleuio_here(dev)) {
            if (!waiting_bleuio) {
                printf("hibouair: waiting for a BleuIO on /dev/acm\n");
                waiting_bleuio = true;
                forget_sensors();
            }
        } else if (waiting_bleuio) {
            printf("hibouair: a BleuIO is back; setting it up\n");
            waiting_bleuio = false;
            wakes_unanswered = 0;
            ubiqos_sleep(200);
            dongle_setup(dev);
        } else if (ubiqos_ticks_now() - dongle_heard >= QUIET_MS) {
            dongle_wake(dev);
        }

        // Redrawing on a timer rather than on every advertisement: four sensors
        // beaconing ten times a second would otherwise spend the whole console
        // on writing the same numbers again.
        if ((int32_t)(ubiqos_ticks_now() - next_draw) >= 0) {
            drop_silent();
            if (!quiet) redraw();
            publish();
            next_draw = ubiqos_ticks_now() + REDRAW_MS;
        }
    }

    ubiqos_disarm_all();
}
