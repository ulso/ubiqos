#ifndef UBIQOS_INFLASH_H
#define UBIQOS_INFLASH_H

// Kernel code that stays in flash instead of being copied into SRAM with the
// rest: what a thread runs at boot or on a command, and never an interrupt.
// kernel/ld/section_copy_to_ram_rodata.incl has the rule and the reason.
//
// Writing the flash from such code is fine: ubiqos_flash_write_sector is in
// SRAM, and the flash answers again before it returns.
//
// The name is the file's, only to be recognised in the link map. On the Mac,
// where some of these files are tested, it is nothing.
#if defined(__ELF__)
#define UBIQOS_IN_FLASH(name) __attribute__((section(".text.flash." name)))
#else
#define UBIQOS_IN_FLASH(name)
#endif

#endif
