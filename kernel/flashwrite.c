#include "flashwrite.h"
#include "hardware/flash.h"
#include "hardware/sync.h"
#include "pico/platform.h"
#if !UBIQOS_CHIP_STM32
#include "hardware/structs/qmi.h"
#endif

// The one way the running kernel writes its own flash: the key store and the
// settings both come here.
//
// An erase takes tens of milliseconds, and for all of it the flash cannot be
// read -- so no instruction may be fetched from it. The kernel is linked
// copy_to_ram and runs from SRAM, which is most of the answer; the rest is
// core 1, which runs kernel code too and parks in a loop of its own, in RAM,
// while core 0 writes.

static volatile bool park_wanted;
static volatile bool parked;

void __not_in_flash_func(ubiqos_flash_park_here)(void)
{
    if (!park_wanted) return;
    parked = true;
    while (park_wanted) tight_loop_contents();
    parked = false;
}

// Set before core 1 is launched. A board whose second core never started has
// nothing to park, and that is not a reason to refuse to write.
volatile bool ubiqos_flash_core1_running;

static bool park_core1(void)
{
    if (!ubiqos_flash_core1_running) return true;
    park_wanted = true;
    for (uint32_t spins = 0; spins < 5000000u; spins++)
        if (parked) return true;
    park_wanted = false;
    return false;
}

static void release_core1(void)
{
    park_wanted = false;
    while (parked) tight_loop_contents();
}

// What the SDK leaves behind is the memory timing of the clock the chip booted
// at, 150 MHz, and not the one main.c's retime_qmi set for the clock it runs
// at: the flash's comes from the boot ROM's copy of boot2, the PSRAM's from
// what psram_init worked out before the clock was raised. At 240 MHz that
// samples PSRAM half a cycle early, and about one word in 70,000 then reads
// with a bit wrong, until the next boot -- on 20 Dec 2026 `key set` was
// followed within a second by sshd stopping on an instruction that was not
// there. So both are put back, after the erase and again after the program,
// before anything else can read either chip.
static void __not_in_flash_func(write_it)(uint32_t offset, const uint8_t *data, uint32_t bytes)
{
    const uint32_t st = save_and_disable_interrupts();
#if !UBIQOS_CHIP_STM32
    const uint32_t flash_timing = qmi_hw->m[0].timing;
    const uint32_t psram_timing = qmi_hw->m[1].timing;
#endif
    for (uint32_t step = 0; step < (data ? 2u : 1u); step++) {
        if (step == 0) flash_range_erase(offset, FLASH_SECTOR_SIZE);
        else           flash_range_program(offset, data, bytes);
#if !UBIQOS_CHIP_STM32
        qmi_hw->m[0].timing = flash_timing;
        qmi_hw->m[1].timing = psram_timing;
        __compiler_memory_barrier();
#endif
    }
    restore_interrupts(st);
}

bool ubiqos_flash_write_sector(uint32_t offset, const uint8_t *data, uint32_t bytes)
{
    if (!park_core1()) return false;
    write_it(offset, data, bytes);
    release_core1();
    return true;
}
