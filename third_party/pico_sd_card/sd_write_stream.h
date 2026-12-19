// LOCAL: not upstream's. What the data state machine is fed to write sectors.
//
// Everything a write says on the data line is laid out here by the processor,
// as one run of words for one DMA channel: the start bit, the data, the CRC and
// the end bit, and between them the instructions that let go of the line, take
// down the card's answer and wait out its busy. Upstream did it with a chain of
// five DMA transfers per sector and the DMA's sniffer for the CRC, and never let
// go of the line at all -- so the card's answer was talked over, and the next
// sector was sent into a card still busy with the last.
//
// It is in a header of its own because tools/sd_host runs it on a Mac, against
// the real PIO program and a card made of Python.
#ifndef UBIQOS_SD_WRITE_STREAM_H
#define UBIQOS_SD_WRITE_STREAM_H

#include <stdbool.h>
#include <stdint.h>

// Fourteen idle bits, a start bit, the data, sixteen of CRC and an end bit: the
// idle ones make it a whole number of words, which the next instruction needs.
#define SD_STREAM_IDLE  14u
#define SD_STREAM_BITS  (SD_STREAM_IDLE + 1u + 4096u + 16u + 1u)
#define SD_STREAM_WORDS (3u + SD_STREAM_BITS / 32u + 1u)      // of one sector

#define sd_stream_cmd(state, half) ((uint32_t)(pio_encode_jmp(state) << 16u) | (half))
#define sd_stream_do(instruction)  sd_stream_cmd(sd_cmd_or_dat_offset_state_inline_instruction, (instruction))

static uint32_t *sd_stream_sector(uint32_t *p, const uint8_t *b)
{
    *p++ = sd_stream_do(pio_encode_set(pio_pins, 0xf));
    *p++ = sd_stream_do(pio_encode_set(pio_pindirs, 0xf));
    *p++ = sd_stream_cmd(sd_cmd_or_dat_offset_state_send_block, SD_STREAM_BITS - 1u);

    // The data begins in the middle of the first word and everything after it is
    // as much askew, which is why it is copied rather than pointed at. It had to
    // be anyway when it came from PSRAM.
    uint32_t before = 0x7ffeu;                                // fourteen idle bits and the start bit
    uint32_t crc = 0;
    for (uint32_t i = 0; i < 128; i++, b += 4) {
        for (uint32_t k = 0; k < 4; k++)
            crc = (crc << 8u ^ crc_itu_t_table[(crc >> 8u ^ b[k]) & 0xffu]) & 0xffffu;
        const uint32_t w = (uint32_t)b[0] << 24u | (uint32_t)b[1] << 16u | (uint32_t)b[2] << 8u | b[3];
        *p++ = before << 17u | w >> 15u;
        before = w;
    }
    *p++ = before << 17u | crc << 1u | 1u;

    *p++ = sd_stream_do(pio_encode_wait_pin(true, 0));        // until it is no longer busy
    return p;
}

static uint32_t *sd_stream_end(uint32_t *p)
{
    *p++ = sd_stream_do(pio_encode_jmp(sd_cmd_or_dat_offset_no_arg_state_wait_high));
    return p;
}

// What the card said of a sector, out of the thirty-two bits that followed it:
// the line high for a bit or two, a start bit, then three that are the answer.
#define SD_ANSWER_TAKEN   2u
#define SD_ANSWER_BAD_CRC 5u
#define SD_ANSWER_FAILED  6u
#define SD_ANSWER_NONE    8u

static uint32_t sd_stream_answer(uint32_t w)
{
    for (uint32_t i = 0; i < 8; i++, w <<= 1u)
        if (!(w & 0x80000000u)) return w >> 28u;              // the start bit is the fourth, and zero
    return SD_ANSWER_NONE;
}

#endif
