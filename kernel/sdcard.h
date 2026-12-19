#ifndef UBIQOS_SDCARD_H
#define UBIQOS_SDCARD_H

#include <stdint.h>
#include <stdbool.h>

// SD cards in SPI mode. The Fruit Jam has the card on SPI0: SCK GP34, MOSI
// GP35, MISO GP36, CS GP39, and card detect on GP33.
//
// SPI mode is slower than SDIO but needs no PIO and no four-bit bus, which is
// ample for reading modules in.
//
// The driver itself is not here any more: it is modules/sdlib, a library
// module, and kernel/sdlink.c links it and keeps these names. See the note at
// the top of sdlink.c for why.

bool    ubiqos_sd_init(void);
bool    ubiqos_sd_read_block(uint32_t lba, uint8_t *buf);

// Write one 512-byte block. The card is polled until it releases the bus, so a
// caller that gets true can issue the next command straight away.
bool ubiqos_sd_write_block(uint32_t lba, const uint8_t *buf);

// Several in a row, which a card takes hardly longer over than one. Any
// alignment and any memory will do.
bool ubiqos_sd_write_blocks(uint32_t lba, const uint8_t *buf, uint32_t count);
// ubiqos_sd_present was here. GP33 is not connected on this board -- see the
// note at SD_DETECT_PIN in modules/sdlib/sdlib.c.

// Four-bit SDIO, asked for rather than assumed -- see the note in sdlib.c.
bool    ubiqos_sd_try_sdio(void);
bool    ubiqos_sd_is_sdio(void);

// True once the card has stopped answering. Cleared by mounting it again.
bool    ubiqos_sd_failed(void);

// The card has gone. Refuse both buses until something mounts again, and when
// it does, start from CMD0 rather than from what the last card was doing.
void    ubiqos_sd_forget(void);
#endif
