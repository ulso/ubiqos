// Lays out sectors as modules/sdlib does and writes the words, for card.py to
// send; or says what it makes of a card's answer. See README.md.
//   stream N < DATA > WORDS        stream answer HEX
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The three instructions the layout uses, as the SDK encodes them.
enum { pio_pins = 0, pio_pindirs = 4 };
static uint32_t pio_encode_jmp(uint32_t to) { return to; }
static uint32_t pio_encode_set(uint32_t dest, uint32_t v) { return 0xe000u | dest << 5u | v; }
static uint32_t pio_encode_wait_pin(int polarity, uint32_t pin) { return 0x2020u | (uint32_t)polarity << 7u | pin; }

#define PICO_NO_HARDWARE 1
#define __pio_const const
#include "sd_card.pio.h"
#include "../../third_party/pico_sd_card/crc-itu-t.h"
#include "../../third_party/pico_sd_card/sd_write_stream.h"

int main(int argc, char **argv)
{
    if (argc == 3) { printf("%u\n", sd_stream_answer((uint32_t)strtoul(argv[2], 0, 16))); return 0; }
    const int n = atoi(argv[1]);
    static uint8_t b[64 * 512 + 1];
    static uint32_t w[64 * SD_STREAM_WORDS + 1];
    if (n < 1 || n > 64 || fread(b + 1, 512, (size_t)n, stdin) != (size_t)n) return 1;   // from an odd address
    uint32_t *p = w;
    for (int i = 0; i < n; i++) p = sd_stream_sector(p, b + 1 + i * 512);
    p = sd_stream_end(p);
    if (p != w + (uint32_t)n * SD_STREAM_WORDS + 1) return 1;
    fwrite(w, 4, (size_t)(p - w), stdout);
    return 0;
}
