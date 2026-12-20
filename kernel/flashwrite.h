#ifndef UBIQOS_FLASHWRITE_H
#define UBIQOS_FLASHWRITE_H

#include <stdint.h>
#include <stdbool.h>

// Erase one sector of the flash the machine runs from, and program the first
// bytes of it. A NULL image erases and writes nothing back. False when core 1
// would not stand aside, and then nothing was touched. The image must be in
// SRAM: PSRAM shares the flash's bus.
bool ubiqos_flash_write_sector(uint32_t offset, const uint8_t *data, uint32_t bytes);

// Core 1 calls this in its loop, and says first that it is running.
void ubiqos_flash_park_here(void);
extern volatile bool ubiqos_flash_core1_running;

#endif
