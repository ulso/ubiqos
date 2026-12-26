#ifndef UBIQOS_ABI_H
#define UBIQOS_ABI_H

#include <stdint.h>
// bool is a keyword only from C23 onwards, and this header is public: a
// module built to an older standard must still be able to include it.
#include <stdbool.h>

// The interface between the kernel and the modules. Everything both sides must
// agree on lives here and nowhere else -- the module format, the system call
// numbers and the calling convention.
//
// The numbers used to live in the kernel AND in every module, written out by
// hand in three places. A change in the kernel then produced no build error but
// an "unknown system call" at runtime, which is exactly the kind of silent
// drift an ABI exists to prevent.
//
// Once this stops moving, this file is what a UbiqOS SDK consists of: module
// development needs it, not the kernel sources.

// --- FORMAT VERSION -------------------------------------------------------
// Lives in the low byte of attr_rev. The kernel rejects modules built against
// another version rather than running them and failing somewhere obscure.
// Version 2 added the three tls_ fields; version 3 added the revision. Both
// changed the header's size and what the checksum covers, so an older module in
// a newer kernel is refused rather than misread.
// 10 on 7 Sep 2026: ubiqos_fsops_t gained rename. A module built against 9
// supplies a table one pointer short, and the kernel reading ops->rename off
// the end of it would follow whatever lay after -- which is exactly what the
// version is here to prevent. Old .mod files on the card are refused rather
// than trusted.
#define UBIQOS_ABI_VERSION    10

// --- MODULE HEADER --------------------------------------------------------
#define UBIQOS_SYNC_CODE      0x0509000B

// Attributes, in the high byte of attr_rev. The field already existed and held
// one bit; this is what an attributes byte is for, and OS-9 used its the same
// way, so nothing about the header's shape had to change.
#define UBIQOS_ATTR_REENTRANT 0x01
#define UBIQOS_ATTR_REALTIME  0x02   // keep this module's memory in SRAM

// This module cannot run where it lies and needs a copy of its own. It is set
// for anything with writable data, anything with relocations to apply, and
// anything with a .bss to zero -- three reasons for one answer, worked out when
// the module is built rather than three tests at load time.
//
// It is what lets a module be written as ordinary C. A static variable used to
// be refused, because one copy of the code in flash served every process and
// they would all have shared it; with a copy per process it is simply a
// variable. A module without this bit runs straight out of flash.
//
// Which, as the compiler builds them, is none: gcc reaches a string constant
// through an absolute address beside the code, so every program has a
// relocation or two and was copied into RAM whole to have them applied. With
// PSRAM that went unnoticed; on a board with only SRAM it is sshd's 185 kB of
// code sitting in memory the machine does not have. See the next bit.
#define UBIQOS_ATTR_PRIVATE   0x04

// Private only for its relocations: no writable data and no .bss, so once its
// addresses are fixed for where it lies it can run there. make_flash_image.py
// does exactly that for the modules it lays out in flash -- it knows each one's
// address -- and clears PRIVATE in the copy it writes, so the kernel runs it
// in place and gives it only its thread-local data and its stack. The same
// module off a card is still copied and relocated like any other: the
// relocations overwrite what they fix rather than adding to it, so applying
// them again for another address is correct whatever was there.
#define UBIQOS_ATTR_PLACEABLE 0x20

// A single-instance program whose writable data -- .data, .bss and whatever
// else the linker marked writable -- is one tail at the end of its image, after
// all of its code and constants. Such a module carries a ubiqos_split_t after
// its relocation table saying where that tail starts. make_flash_image.py can
// then give the tail a FIXED address in RAM, the data area the board sets aside
// (UBIQOS_FIXED_DATA_BASE in kernel/flashmod.h), fix the module's addresses
// accordingly -- code and constants where they lie in flash, data at that
// address -- and clear PRIVATE. The kernel copies only the tail when the
// process starts and runs the code in place: sshd's 190 kB of code stays in
// flash, and 22 kB of data is all it takes from RAM.
//
// One instance only, because there is one address: the module must not be
// re-entrant, and the kernel refuses a second instance as it always has. The
// same module off a card, or on a board with no such area, is copied and
// relocated whole like any other.
#define UBIQOS_ATTR_SPLIT     0x40

#define UBIQOS_SPLIT_MAGIC    0x54494c53u   // "SLIT", little endian
typedef struct {
    uint32_t magic;          // UBIQOS_SPLIT_MAGIC
    uint32_t data_offset;    // where the writable tail starts, from the header
    uint32_t data_addr;      // the fixed address it runs at; 0 until it is placed
    uint32_t reserved;
} ubiqos_split_t;

// Start this program when the system comes up, after the card's startup script
// if there is one. It is for an application in flash, which has to run whether
// or not a card is in the slot: a product whose screen stays on the boot text
// because somebody took the card out does not work. The program gets the
// console for output and no input, as the script does.
//
// No ABI version for it. A kernel that predates the bit ignores it, and a
// module that predates it has it clear.
#define UBIQOS_ATTR_AUTOSTART 0x08

// A data module that is plain data and not a device descriptor. At boot every
// data module in flash was taken for a descriptor and given to the I/O manager;
// one holding certificates would have been read as a device with a nonsense
// name. This bit says "leave me alone": a program reaches it with
// ubiqos_data_link instead. A kernel that predates it would misread such a
// module, which is why it ships with the kernel that knows it.
#define UBIQOS_ATTR_PLAIN     0x10

// Which machine the code in a module is for, in the high nibble of type_lang's
// low byte -- the language keeps the low nibble, as it did, and nothing has
// ever read more than four bits of it.
//
// Without this a module built for one architecture looks entirely valid to a
// kernel built for another: the sync word matches, the header checksum matches,
// and the first instruction is nonsense. The failure would arrive with nothing
// to connect it to its cause, which is the worst kind to leave lying about for
// a port that has not happened yet.
//
// It is derived from the object file rather than declared, so it cannot be
// stated wrongly. Zero means nobody said, and a module with code is refused for
// it; a data module has no instructions and is not asked.
#define UBIQOS_ARCH_NONE      0
#define UBIQOS_ARCH_RV32      1
#define UBIQOS_ARCH_ARM32     2   // Thumb-2, M-profile

#define UBIQOS_ARCH_OF(tl)    (((tl) >> 4) & 0x0f)
#define UBIQOS_LANG_OF(tl)    ((tl) & 0x0f)

#ifdef __riscv
#define UBIQOS_ARCH_HERE      UBIQOS_ARCH_RV32
#elif defined(__arm__) || defined(__thumb__)
#define UBIQOS_ARCH_HERE      UBIQOS_ARCH_ARM32
#else
#define UBIQOS_ARCH_HERE      UBIQOS_ARCH_NONE
#endif

// Type, in the high byte of type_lang.
#define UBIQOS_TYPE_PROGRAM   1
#define UBIQOS_TYPE_DRIVER    2
#define UBIQOS_TYPE_DATA      3   // no code, no entry point
#define UBIQOS_TYPE_LIBRARY   4   // code, but entered through a table rather
                                  // than at one point -- see exec_offset

// Everything the server asks of a volume. A volume that cannot do something
// leaves the pointer null and the request is refused -- /dev has only stat_nth,
// because a device is not a file you can write to by name.
//
// The signatures are FAT32's unchanged, so that filesystem needs no wrappers.
typedef struct {
    int32_t (*read_at)(const char *path, uint32_t offset, uint8_t *buf, uint32_t len);
    int32_t (*write_at)(const char *path, uint32_t offset, const uint8_t *buf, uint32_t len);
    bool    (*remove)(const char *path);
    // Another name for the same file, which on a real filesystem is an edit of
    // directory entries and moves no data. A volume that cannot do it leaves
    // this null and mv is refused there rather than quietly becoming cp and rm
    // -- which is a different operation with different failure modes.
    bool    (*rename)(const char *from, const char *to);
    bool    (*mkdir)(const char *path);
    bool    (*rmdir)(const char *path);
    int32_t (*stat_nth)(const char *dirpath, uint32_t index, char *name_out, uint32_t *size_out);
    // One named entry rather than the nth: attribute byte, or -1. This is what
    // lets a program ask how long a file is, which is what "a", SEEK_END and an
    // open that can refuse a missing file all wanted.
    int32_t (*stat)(const char *path, uint32_t *size_out);
    // Module scanning: find the nth file with this extension, then read it.
    bool    (*find_nth)(const char *ext_3, uint32_t index, char *name_out);
    int32_t (*read_file)(const char *name_83, uint8_t *buf, uint32_t max_len);
    // stat and stat_nth in one, and when the file was last changed: seconds UTC,
    // 0 when nothing knows. UBIQOS_FS_ITSELF for index is the path itself. A
    // volume without it has no times. At the end, and a volume is made with the
    // kernel it runs in, so no older table is read past its end.
    int32_t (*info)(const char *path, uint32_t index, char *name_out, uint32_t *size_out, uint32_t *mtime_out);
    // Say when it was changed; 0 for now.
    bool    (*touch)(const char *path, uint32_t utc);
} ubiqos_fsops_t;

// --- LIBRARY MODULES ------------------------------------------------------
// A module the kernel calls rather than runs. OS-9 had these as Sbrtn, and the
// reason is the same one: not everything that belongs in a system belongs in
// the part that must be resident from the first instruction.
//
// A program is entered once, at module_main, and owns a process. A library is
// entered many times, from whatever context the caller is in, and owns nothing.
// So exec_offset points at a table instead of at code, and the kernel checks
// the table before it trusts a single pointer in it.
//
// What this buys, and it is the reason wifi went first: a library is loaded
// where modules are loaded, which is PSRAM. Its code is not in SRAM at all, and
// the kernel image does not carry it.
#define UBIQOS_LIB_ABI 1

// The table at exec_offset. abi first so a mismatch is caught before anything
// is called; count second so a caller can ask for entry n and be told no.
typedef struct {
    uint32_t abi;       // UBIQOS_LIB_ABI
    uint32_t count;     // how many pointers follow
    void    *fn[];      // in the order the library documents
} ubiqos_lib_table_t;

// And what the kernel hands back, so a library can call home.
//
// A library runs in kernel context, so it cannot reach the kernel the way a
// program does -- there is no trap to take, and ecall from inside the kernel
// would be answering its own question. It gets addresses instead, in a table
// as versioned as its own. Twelve entries is what the wifi driver needed:
// four from the kernel, seven from the SDK's hardware layer, and strlen.
//
// Version 3 added what a driver that owns PIO and DMA needs -- the SD card
// driver -- and mem_alloc, which is SRAM and is the only memory a library may
// let DMA touch.
//
// Version 4 added the one-direction SPI transfers, so a driver can move a run
// of bytes in one transaction instead of one call per byte.
//
// Version 5 added clock_hz, because a PIO driver has to divide it.
//
// Version 6 added the I2C block and its three real functions.
//
// Version 7 added dma_claim_channel, so a driver can have one without guessing
// a number somebody else is using.
//
// Version 8 added driver_alloc, because mem_alloc belongs to a process and a
// driver's buffer does not.
//
// Version 9 added gpio_clock_out, so a driver can give a chip a real clock
// instead of asking it to make one.
//
// Version 10 added irq_install, so a driver can own an interrupt.
//
// Version 11 added the pin registry, so that two drivers cannot quietly want
// the same pin and a person can be told who has one.
//
// Version 12 added sd_write_blocks, for a filesystem with more than one sector
// to put in a row.
//
// Version 13 added the wall clock, for a filesystem that dates its files.
#define UBIQOS_KERNEL_API_ABI 13

// Pin function numbers, which are the SDK's and are passed straight through.
// Here so that a library needs no SDK header at all -- only this one.
#define UBIQOS_GPIO_FUNC_SPI  1u
#define UBIQOS_GPIO_IN        false
#define UBIQOS_GPIO_OUT       true

typedef struct {
    uint32_t abi;                     // UBIQOS_KERNEL_API_ABI

    void   (*print)(const char *s);
    void   (*print_u32)(uint32_t v);
    int32_t (*kernel_thread)(void (*entry)(void), uint32_t stack_bytes,
                             uint32_t priority);
    void  *(*bulk_alloc)(uint32_t bytes);   // from the pool modules come from

    // The hardware, reached through the kernel's copy of the SDK rather than
    // its own. There is one SPI block and one set of pins, and two
    // initialisations of them would be one too many -- and gpio_put and
    // gpio_get are inline in the SDK's headers, so passing them here is what
    // lets a library include nothing but this file.
    void    *spi;                     // the block a driver was given
    void   (*spi_init)(void *spi, uint32_t baud);
    void   (*spi_write_read)(void *spi, const uint8_t *out, uint8_t *in, uint32_t len);
    void   (*gpio_init)(uint32_t pin);
    void   (*gpio_set_function)(uint32_t pin, uint32_t fn);
    void   (*gpio_set_dir)(uint32_t pin, bool out);
    void   (*gpio_put)(uint32_t pin, bool value);
    bool   (*gpio_get)(uint32_t pin);
    void   (*gpio_set_pulls)(uint32_t pin, bool up, bool down);
    void   (*busy_wait_us)(uint64_t us);
    uint64_t (*time_us)(void);        // free-running, never wraps in any life here

    // The block device, for a filesystem library. Four calls is the whole of
    // what fat32 wanted from the kernel besides printing.
    bool   (*sd_init)(void);
    bool   (*sd_try_sdio)(void);
    bool   (*sd_read_block)(uint32_t lba, uint8_t *buf);
    bool   (*sd_write_block)(uint32_t lba, const uint8_t *buf);

    // --- version 3 ---------------------------------------------------------

    // SRAM, and the reason it is here rather than bulk_alloc is DMA. A library
    // lives in PSRAM, which sits behind the XIP cache on the QMI bus: what DMA
    // writes there is not reliably what the CPU reads back, and a DMA control
    // block read by the DMA engine out of PSRAM cannot even be bounced. So a
    // driver that does DMA allocates its buffers here and keeps its code where
    // every other library keeps it.
    void  *(*mem_alloc)(uint32_t bytes);

    // One character. It is here so that a library can carry its own printf --
    // the SD library does, because the small printf in the kernel existed for
    // the vendored driver alone and went with it.
    void   (*putc)(char c);

    // May DMA touch this memory? The library that does DMA is not the one that
    // knows the memory map, and the question is not "is it PSRAM": it is this,
    // and the kernel is free to answer it differently later.
    bool   (*dma_safe)(const void *p);

    // The rest of the SDK a PIO driver needs. Everything here is a real
    // function rather than an inline, so a library has no other way to reach
    // it -- the PIO and DMA registers themselves are fixed addresses and need
    // nothing.
    void   (*spi_set_baudrate)(void *spi, uint32_t baud);
    void   (*sleep_ms)(uint32_t ms);
    int32_t (*pio_add_program)(void *pio, const void *program);
    void   (*pio_sm_init)(void *pio, uint32_t sm, uint32_t initial_pc,
                          const void *config);
    void   (*pio_sm_set_pindirs_with_mask64)(void *pio, uint32_t sm,
                                             uint64_t values, uint64_t mask);
    void   (*pio_set_gpio_base)(void *pio, uint32_t base);

    // The UART, for the terminal driver. uart_putc_raw is inline in the SDK's
    // header and compiles into the module; this is the only real function it
    // needs.
    void   (*uart_init)(void *uart, uint32_t baud);

    // --- version 4 ---------------------------------------------------------

    // A run of bytes in one transaction rather than one call each.
    //
    // spi_write_read above takes both buffers and was used a byte at a time,
    // which made a four-kilobyte read four thousand calls through this table,
    // each a separate blocking transfer. These are the SDK's own one-direction
    // forms: spi_read repeats one byte on the wire rather than wanting a
    // filler buffer as long as the read, which for four kilobytes matters.
    void   (*spi_write)(void *spi, const uint8_t *src, uint32_t len);
    void   (*spi_read)(void *spi, uint8_t repeated_tx, uint8_t *dst, uint32_t len);

    // What clk_sys is actually running at. A PIO divider is worked out from it,
    // and a driver that assumed 125 MHz would be wrong here -- this machine
    // runs 120 or 240 (UBIQOS_SYS_MHZ), the two that PIO-USB's 48 and 96 MHz
    // divide exactly.
    uint32_t (*clock_hz)(void);

    // --- version 6 ---------------------------------------------------------

    // The I2C block and the three real functions to drive it. i2c0_inst is an
    // extern variable rather than an address, so the block is handed over the
    // way spi1 is; gpio_pull_up is inline and reaches gpio_set_pulls, which is
    // already here.
    //
    // nostop is what makes a register read one transaction instead of two: the
    // write of the register number ends with a repeated start rather than a
    // stop, so nothing else can take the bus in between.
    void    *i2c;
    // The other bus. A module cannot name i2c1 itself -- i2c0_inst and
    // i2c1_inst live in the SDK, which a module does not link against -- and
    // the calls below take the instance as an argument, so asking the kernel
    // for it is all that was missing. 0 and 1; anything else is a null.
    void   *(*i2c_instance)(uint32_t index);
    uint32_t (*i2c_init)(void *i2c, uint32_t baud);
    int32_t  (*i2c_write)(void *i2c, uint8_t addr, const uint8_t *src,
                          uint32_t len, bool nostop);
    int32_t  (*i2c_read)(void *i2c, uint8_t addr, uint8_t *dst,
                         uint32_t len, bool nostop);

    // --- version 7 ---------------------------------------------------------

    // A DMA channel of one's own. The only part of the DMA a module cannot do
    // for itself -- everything else is register writes that compile in -- and
    // the one part that must not be guessed: PIO-USB, the SD card and the
    // video all hold channels, and a driver picking a number would eventually
    // pick one of theirs.
    int32_t (*dma_claim_channel)(void);

    // --- version 8 ---------------------------------------------------------

    // SRAM that belongs to the DRIVER and not to a process.
    //
    // mem_alloc above is process-owned: it links the block to whoever asked
    // and reap() gives it back when that process ends. That is right for a
    // program and wrong for a driver, in two ways that both bit.
    //
    // It refuses outright in kernel context -- alloc_from returns NULL when
    // current_pid is the kernel -- so a driver configuring at boot gets
    // nothing, which is how the audio ring failed to exist at all.
    //
    // And where it does work it is worse than failing: sdlib asked for its DMA
    // control blocks through it, and got them, because its init happens to run
    // in the file server's thread. Those blocks would have been freed under
    // the driver if that process ever died.
    //
    // This is never given back. A driver's buffer lives as long as the
    // machine, which is the honest lifetime for it.
    void  *(*driver_alloc)(uint32_t bytes);

    // --- version 9 ---------------------------------------------------------

    // A clock, out of a pin, at the frequency asked for or not at all.
    //
    // Some chips want a master clock and can otherwise be told to make their
    // own with an internal PLL. The audio codec on this board is one, and the
    // second way is what everybody does because it costs a pin -- both UbiqOS
    // and Adafruit's own firmware locked its PLL to the bit clock, and both
    // sound the same kind of wrong above 5 kHz.
    //
    // Only some pins can do this: 13, 15, 21, 23, 24 and 25 on this part, one
    // clock generator each. The frequency has to come out of an integer
    // division of a clock the machine already has, because the alternative is
    // a fractional divider, and a fractional divider is jitter -- which is the
    // thing a chip is being given a clean clock to avoid.
    //
    // Answers the frequency it actually made, or -1 if it could not make that
    // one exactly.
    int32_t (*gpio_clock_out)(uint32_t pin, uint32_t hz);

    // --- version 10 --------------------------------------------------------

    // An interrupt of the driver's own, at a priority of its choosing.
    //
    // The priority is a raw Arm priority register value: this part has four
    // priority bits, so the levels are 0x00, 0x10 ... 0xF0, and a SMALLER
    // number is more urgent. Every peripheral the SDK sets up takes 0x80 and
    // the scheduler sits at 0xF0, which leaves 0x00 to 0x70 entirely empty --
    // see kernel/critical.h, where the same numbers decide what a critical
    // section is allowed to mask.
    //
    // A HANDLER MORE URGENT THAN THE THRESHOLD MAY NOT CALL ANYTHING IN THIS
    // SYSTEM. Not one function. Specifically:
    //
    //   - no system call, so none of ubiqos_read, ubiqos_write, ubiqos_open,
    //     ubiqos_sleep or anything else in this header that traps;
    //   - no messages, no pulses;
    //   - no allocation, and no free;
    //   - nothing through this table, print included -- it reaches the console
    //     driver and the I/O manager;
    //   - no printing at all, which is the one people reach for while
    //     debugging and the one that corrupts what is being debugged.
    //
    // The reason is that the kernel protects its data with critical sections,
    // and a critical section is exactly what such a handler ignores: it runs
    // while the process table, the path table or the allocator's free lists
    // are half-updated. Touching them then corrupts them, and the corruption
    // surfaces somewhere else entirely and much later, looking like anything
    // but its cause. Nothing here can check this rule for you.
    //
    // What a handler may do is its own hardware and its own memory. It hands
    // work out through something lock-free -- an aligned 32-bit store is
    // atomic on both machines, which is enough for a latest value or a counter
    // -- and a reader picks it up later in thread context, where all of the
    // above is allowed again. See docs/design.md under "What a handler above the
    // kernel may not do", and modules/adc for the whole shape of one.
    //
    // A handler that seems to need a lock is at the wrong priority. Put it at
    // 0x80 with everything else, where a critical section does hold it off.
    //
    // A driver module may have plain writable statics -- it is instantiated
    // once, by the kernel -- so a handler keeps its state there rather than in
    // thread-local storage, which in interrupt context belongs to whatever
    // thread happened to be interrupted.
    //
    // Answers 0, or -1 if the number is not an interrupt or somebody already
    // holds it.
    int32_t (*irq_install)(uint32_t irq, void (*handler)(void), uint32_t priority);

    // --- version 11 --------------------------------------------------------

    // Who owns which pin. A driver claims the pins it is about to configure,
    // in its configure, and is refused if something already has one -- which
    // is the moment to say so and carry on rather than to take a pin out from
    // under whatever was using it.
    //
    // The name is not copied, so pass something that outlives the claim: a
    // string literal, or the driver's own name.
    //
    // This is not enforcement. Nothing stops a driver writing to a pin it
    // never claimed; that would want the memory protection unit and a great
    // deal more. What it buys is that /dev/gpio can refuse a pin that is
    // spoken for and say who has it, instead of a person watching their
    // console go quiet because they asked for GP44 and term was on it.
    int32_t     (*pin_claim)(uint32_t pin, const char *who);
    int32_t     (*pin_release)(uint32_t pin);
    const char *(*pin_owner)(uint32_t pin);

    // --- version 12 --------------------------------------------------------

    // Sectors that follow each other, in one go. A card takes hardly longer over
    // thirty of them than over one, so whatever has them together should say so.
    bool   (*sd_write_blocks)(uint32_t lba, const uint8_t *buf, uint32_t count);

    // --- version 13 --------------------------------------------------------

    // The wall clock: seconds since 1970 UTC, 0 until somebody has told us. And
    // what a clock on the wall here says at such a moment, and back, summer time
    // counted as it was then -- FAT keeps its times so.
    uint32_t (*clock_utc)(void);
    uint32_t (*clock_to_local)(uint32_t utc);
    uint32_t (*clock_from_local)(uint32_t local);
} ubiqos_kernel_api_t;

// One table for every library, which is the simple thing and not the right one
// for ever: wifi ignores the block device and fat32 ignores the SPI pins. When
// a third library wants something neither needs, this should become a common
// part and a domain part rather than growing again.

// --- DRIVER MODULES -------------------------------------------------------
// A device driver, on the card or in the module pool rather than in the kernel.
//
// The descriptors below have said which driver handles a device since they were
// written, and adding a device has been a matter of adding a file for just as
// long -- but the driver the descriptor named had to be one of the six compiled
// into io.c. This is the other half: the driver is a file too.
//
// It is a library with a fixed shape. A library publishes whatever list of
// functions it documents and the caller has to know the order; a driver
// publishes the one table the I/O manager already calls every device through,
// so there is nothing to agree about.
//
// The vtable itself lives here rather than in the kernel's io.h for the same
// reason ubiqos_fsops_t does: a module cannot include a kernel header.
typedef struct {
    const char *module_name;    // what the descriptor refers to: "uart"
    int32_t (*configure)(const void *config, uint32_t size);
    int32_t (*open)(void);
    int32_t (*write)(const uint8_t *buf, uint32_t len);
    int32_t (*read)(uint8_t *buf, uint32_t len);   // 0 = nothing right now
    // Whether a read would return anything. A driver without this is never
    // waited on: reads from it keep returning 0, as they did before blocking
    // existed. That is what keeps the send-only UART from parking a shell
    // forever on input that cannot arrive.
    int32_t (*readable)(void);
    // Room to write. Absent means always writable, which is right for a driver
    // that cannot fill up -- the UART writes a byte at a time and blocks in
    // hardware, so waiting on it would never end.
    int32_t (*writable)(void);
    int32_t (*close)(void);
    // Whether a read of nothing means "never" rather than "not yet". A device
    // without this can only fall quiet, and a reader waits; /dev/null has an
    // end, and a reader that waited for it would wait for ever.
    int32_t (*at_eof)(void);
    // Everything about a device that is not its data. See the status codes
    // below. Both are optional: a driver that has nothing to say leaves them
    // out and every code asked of it answers -1.
    int32_t (*getstat)(uint32_t code, void *data, uint32_t len);
    int32_t (*setstat)(uint32_t code, const void *data, uint32_t len);
} ubiqos_driver_t;

// Two, because getstat and setstat were added to the end of the table above.
// A driver module built against 1 does not have those two words, and the
// version is what stops the I/O manager reading past the end of its data and
// calling whatever it finds. An old driver on the card is refused by name
// instead, which is a message rather than a crash.
#define UBIQOS_DRIVER_ABI 2

// What exec_offset points at in a driver module, under the symbol
// ubiqos_driver. init comes first and is called once, like a library's entry
// zero, because a driver has no other way to reach the kernel either.
typedef struct {
    uint32_t abi;               // UBIQOS_DRIVER_ABI
    uint32_t reserved;
    bool (*init)(const ubiqos_kernel_api_t *api);
    ubiqos_driver_t ops;
} ubiqos_driver_module_t;

// --- DEVICE DESCRIPTORS ---------------------------------------------------
// A data module describing a device, in the OS-9 sense. It states what the
// device is called, which driver module handles it, and carries a tail that
// only that driver understands.
//
// The point is that a device can be added by dropping a file on the card
// rather than rebuilding the kernel. To change UART or baud rate you change
// the descriptor.

// A keyboard layout, carried in the descriptor's configuration tail so it can
// be changed by replacing a module on the card rather than rebuilding anything.
// Indexed by HID usage code; three levels, because a Swedish keyboard needs
// AltGr for the braces a programmer cannot do without.
//
// Characters are Latin-1, which is what the console's font draws. Dead keys are
// not dead here: the acute and the diaeresis produce themselves, since holding a
// key back until the next one needs state the driver does not yet keep.
// Eleven characters and a NUL. Module names, device names and process names are
// all this long, and the number was written out at each of them.
// A module's name, and a device's. Sixteen rather than twelve, and no longer
// 8.3: a module name may now be anything a filename may be, minus the space.
// Twelve was eight characters, three for an extension and a terminator, and
// every part of that was FAT's rather than ours -- the card could not give a
// longer name when this was written, and has been able to for days.
//
// Sixteen and not more because SRAM decided it. Thirty-two module entries and
// eight devices with two names each all carry this field, so every byte here
// costs about forty-eight in the kernel's data; twenty-four took the C heap
// below the floor check_heap.cmake enforces and the build stopped. Fifteen
// usable characters is more than any module here wants.
//
// The space is left out on purpose. It was the padding that made "sh" and
// "sh      " the same string, which is the kind of equality that has to be
// remembered everywhere it is compared; and a name with a space in it cannot be
// typed as one word at a shell prompt, so it could never have been used.
#define UBIQOS_NAME_LEN       16

#define UBIQOS_KEYMAP_KEYS    104

typedef struct {
    uint8_t plain[UBIQOS_KEYMAP_KEYS];
    uint8_t shift[UBIQOS_KEYMAP_KEYS];
    uint8_t altgr[UBIQOS_KEYMAP_KEYS];
} ubiqos_keymap_t;

// Which font the console draws in, and the grid that results. The font is a
// property of the screen rather than of whoever writes to it: a process asks
// for one and every process sees the change, in the way that changing the
// keyboard layout above changes it for everyone reading the keyboard.
typedef struct {
    uint8_t index;   // which font is current
    uint8_t cell_w, cell_h;
    uint8_t count;         // how many the kernel has
    uint16_t cols, rows;   // the grid that cell gives on this display
} ubiqos_confont_t;

// --- I2C ------------------------------------------------------------------
// One transaction, written to /dev/i2c as a header followed by the bytes to
// send. The bus is not a byte stream -- every exchange names a device and says
// how much to say and how much to hear -- so the device takes a description of
// the exchange rather than pretending otherwise.
//
// write() performs it and answers with how many bytes were sent, or -1 if
// nobody acknowledged. read() afterwards gives back what came in, which is why
// nread is here rather than being the length of the read: the driver has to
// know before it starts.
//
// A scan is nwrite 0, nread 1: address the device, ask for a byte, and see
// whether anything answers at all.
#define UBIQOS_I2C_MAX_READ 64

typedef struct {
    uint8_t addr;      // 7-bit, without the read/write bit
    uint8_t nwrite;    // bytes following this header
    uint8_t nread;     // bytes to fetch afterwards, up to UBIQOS_I2C_MAX_READ
    uint8_t reserved;
} ubiqos_i2c_xfer_t;

#define UBIQOS_CLASS_CHAR  1   // character stream: terminal, serial port
#define UBIQOS_CLASS_BLOCK 2   // block oriented: SD, disk

typedef struct __attribute__((packed, aligned(4))) {
    char device_name[UBIQOS_NAME_LEN];   // what a process opens: "term"
    char driver_name[UBIQOS_NAME_LEN];   // the module handling it: "uart"
    uint16_t device_class;               // UBIQOS_CLASS_*
    uint16_t reserved;
    uint32_t config_offset;   // from the start of the descriptor to the tail
    uint32_t config_size;     // size of the tail, zero if none
} ubiqos_descriptor_t;

// The tail for the ESP-Hosted SPI transport. Six pins: four of them are the
// SPI the WiFiNINA driver used, and the two after them are what ESP-Hosted
// needs on top -- the co-processor says "you may clock me" on one and "and I
// have something to say" on the other.
typedef struct __attribute__((packed, aligned(4))) {
    uint32_t sck_pin, mosi_pin, miso_pin, cs_pin;
    uint32_t handshake_pin;   // GP3  <- the C6's IO18
    uint32_t data_ready_pin;  // GP23 <- the C6's IO9, which is also its strap
    uint32_t baud_rate;
} ubiqos_ehspi_config_t;

// What the transport counts, for ehstat to print.
typedef struct {
    uint32_t transactions;    // 1600-byte exchanges clocked
    uint32_t frames;          // frames received with a length
    uint32_t dummies;         // the co-processor had nothing to say
    uint32_t bad_checksum;
    uint32_t bad_header;
    uint32_t sent;
    uint32_t by_if[9];        // one per interface type, ESP_MAX_IF included
    uint32_t last_priv_len;   // the init event is a private frame
    uint8_t  last_priv[64];
    // The first header this could make no sense of, kept whole. A counter says
    // something went wrong; twelve bytes say what, and the difference is
    // between a fix and a guess about one.
    uint32_t bad_seen;
    uint8_t  first_bad[12];
    // Two different questions about one 1600-byte exchange, and keeping them
    // apart is the whole point of having measured anything.
    //
    // WALL is how long it took the wire: chip select down to chip select up,
    // including the tick the thread spent asleep waiting for the DMA. It is
    // latency, and it is allowed to be a millisecond.
    //
    // CPU is how much of that the processor spent, at priority 21 and above
    // the shell. Before the DMA the two were the same number and it was 534
    // microseconds. That is what this was moved off the processor for, and a
    // single figure would have hidden whether it worked.
    uint32_t wall_us, worst_wall_us;
    uint32_t cpu_us, worst_cpu_us;
    uint32_t dma_timeouts;    // transfers abandoned rather than left hanging
    uint32_t inbox_lost;      // control frames dropped for want of a slot
    uint32_t netbox_lost;     // network frames dropped the same way
    uint32_t nettx_refused;   // outbound frames refused: the queue was full
    // How long an outbound network frame waits between being handed to the
    // driver and actually going out. The host may only clock a transaction
    // when the co-processor says it is ready, so this is the answer to "is
    // the wire slow, or is nobody offering us a turn".
    uint32_t txwait_us, worst_txwait_us;
    uint32_t turns_ready, turns_blocked;   // handshake high vs low when we had
                                           // something waiting to go
    // And unconditionally, because the pair above only counts turns where we
    // had something to send -- which cannot distinguish "the co-processor is
    // rarely armed" from "we rarely want to send".
    uint32_t hs_high, hs_low;
    // And the other line. The handshake says the co-processor is armed; DATA
    // READY says it has something real. Only the second one gates a transfer
    // when we have nothing of our own to send, and it had never been counted.
    uint32_t dr_high, dr_low;
    uint32_t turn_gap_us, worst_turn_gap_us;   // between one offer and the next
    // A ping timed at this bus, which splits a slow round trip in two. OUT is
    // an echo request of ours leaving over SPI to its reply arriving over SPI:
    // the co-processor, the air and the far end, and nothing of this host. IN
    // is an echo request arriving to our reply leaving: this host alone.
    uint32_t ping_out_us, best_ping_out_us;
    uint32_t ping_in_us, worst_ping_in_us;
} ubiqos_eh_stats_t;

// --- PING -------------------------------------------------------------------
// Started and then polled, because the stack lives in the USB task and that
// task may not wait for anything. The process that typed `ping` does the
// waiting instead, which is the one place waiting costs nothing.
#define UBIQOS_PING_IDLE        0u
#define UBIQOS_PING_RESOLVING   1u
#define UBIQOS_PING_WAITING     2u
#define UBIQOS_PING_REPLIED     3u
#define UBIQOS_PING_TIMEDOUT    4u
#define UBIQOS_PING_NONAME      5u   // the name is not answered by anybody
#define UBIQOS_PING_UNREACHABLE 6u   // the stack would not even send it

#define UBIQOS_SS_EH_STATS   0x0410u   // ubiqos_eh_stats_t

// The station's own hardware address, which only the control plane can ask
// for -- RPC 257 -- and only the network interface needs. It is set by
// whoever ran the RPC and read by whoever builds the netif, so that the
// protobuf stays in one place and the driver holds six bytes.
#define UBIQOS_SS_EH_MAC     0x0411u   // uint8_t[6]

// The data plane, which does not go through read and write because those
// already carry the control plane and a device driver module serves exactly
// one device. getstat takes the next station frame and answers its length, or
// zero when there is none; setstat queues one to send.
//
// It is the kernel that calls these, from the USB task, because that is where
// lwIP lives and lwIP may be touched nowhere else.
#define UBIQOS_SS_EH_RX      0x0412u   // uint8_t[], -> the length taken
#define UBIQOS_SS_EH_TX      0x0413u   // uint8_t[], one Ethernet frame

// Join a network: "ssid\0password". The whole sequence -- initialise the
// radio, station mode, power save off, the network, start, connect, and its
// address afterwards -- runs inside the driver, in a thread of its own,
// because it waits seconds and nothing that waits seconds may run in a trap.
//
// The password comes from /sd/config.txt by way of the kernel, which reads
// that file itself and hands the bytes to this driver and to nothing else.
// That is the same arrangement modules/wifilib has had since the NINA days:
// the caller asks to join, not to be told the password.
#define UBIQOS_SS_EH_JOIN    0x0414u   // char[], "ssid\0password"
// Join using the password in the key store, under the name "wifi.<ssid>".
// data is the network name alone: the password goes from the store to the
// driver inside the kernel, and no process sees it. -2 means there is no such
// key, or the store is locked -- ask the keyboard instead.
#define UBIQOS_SS_EH_JOIN_KEY 0x0416u   // char[], the ssid
#define UBIQOS_SS_EH_JOINED  0x0415u   // getstat -> uint32_t: 0 idle, 1 trying,
                                       //   2 joined, 3 the last attempt failed

// Look around: which networks are in earshot.
//
// setstat starts one and returns at once; getstat says how it is going. A
// scan takes seconds -- the radio visits every channel and waits on each --
// and seconds may not be spent in a trap, so it runs in the driver's thread
// beside the joining, and only one of the two happens at a time.
//
// The list is not secret and any program may read it. What it is FOR is
// choosing: a board that is carried between places can see which of the
// networks it has a password for is actually here, instead of trying each in
// turn and waiting out the ones that are not.
#define UBIQOS_SS_EH_SCAN    0x0417u   // setstat: start; getstat -> uint32_t
#define UBIQOS_SS_EH_SCAN_AP 0x0418u   // getstat: ubiqos_eh_ap_t, .index in

// Bluetooth HCI, where the co-processor carries its controller's -- ESP-Hosted's
// interface type 4 on the same link as the network. One packet a call, in H4
// form: its type byte first (01 command, 02 ACL data, 04 event), then the
// packet. The controller has to have been brought up first, which is an RPC;
// see modules/blescan. getstat answers the length taken, 0 when nothing is
// waiting; the driver keeps the last eight that arrived and drops the ninth.
#define UBIQOS_SS_EH_HCI_RX  0x0419u   // getstat: uint8_t[], one H4 packet in
#define UBIQOS_SS_EH_HCI_TX  0x041Au   // setstat: uint8_t[], one H4 packet out

// UBIQOS_SS_EH_JOIN for a network nobody is sitting there waiting for: the
// same bytes, and not given up. What the kernel uses for the network named on
// the card. A person who typed a password wants to hear that it was wrong; a
// board that started before its access point did wants to be on the network
// when there is one.
#define UBIQOS_SS_EH_JOIN_STAY 0x041Bu // char[], "ssid\0password"

#define UBIQOS_SCAN_NEVER    0u        // nobody has asked yet
#define UBIQOS_SCAN_RUNNING  1u
#define UBIQOS_SCAN_DONE     2u
#define UBIQOS_SCAN_FAILED   3u

// One access point, as the radio heard it. `index` is what the caller fills
// in; everything else comes back. -1 means there is no entry with that number,
// which is how a list with no count at the front is read to its end.
typedef struct __attribute__((packed, aligned(4))) {
    uint32_t index;
    int32_t  rssi;         // dBm, negative
    uint32_t channel;
    uint32_t auth;         // the chip's authmode; 0 is an open network
    char     ssid[33];     // 32 and a terminator; empty when hidden
    uint8_t  bssid[6];
    uint8_t  pad;
} ubiqos_eh_ap_t;

// The tail for the ESP32-C6 link. The UART part is the same shape as the one
// below, and the two pins after it are the ones the chip's ROM cares about at
// reset. Read out of the board's schematic -- see docs/esp-hosted.
typedef struct __attribute__((packed, aligned(4))) {
    uint32_t uart_base;    // 0x40078000 for UART1 on the RP2350
    uint32_t tx_pin;       // GP8  -> the C6's RXD0
    uint32_t rx_pin;       // GP9  <- the C6's TXD0
    uint32_t baud_rate;
    uint32_t strap_pin;    // GP23 -> the C6's IO9, its download strap
    uint32_t reset_pin;    // GP22 -> the C6's EN, and the audio DAC's
} ubiqos_esp_config_t;

// The tail for the UART driver. Its layout is the driver's business alone; the
// I/O manager passes it on without interpreting it.
typedef struct __attribute__((packed, aligned(4))) {
    uint32_t uart_base;   // 0x40070000 for UART0 on the RP2350
    uint32_t tx_pin;
    uint32_t rx_pin;   // 0xffffffff if send-only
    uint32_t baud_rate;
} ubiqos_uart_config_t;

typedef struct __attribute__((packed, aligned(4))) {
    uint32_t sync_code;     // UBIQOS_SYNC_CODE
    uint32_t module_size;   // the whole module, header included
    uint32_t name_offset;   // to the name string
    uint16_t type_lang;     // type, and the machine and language below it
    uint16_t attr_rev;      // attributes and ABI version
    uint32_t exec_offset;   // to the entry point
    uint32_t mem_size;      // RAM per process: data at the bottom, stack from the top

    // Thread-local storage: the module's own variables, one set per process.
    // The linker gathers them from every source file into one block and gives
    // each a fixed offset from tp, which is what OS-9's linker did with U. The
    // kernel copies tls_init bytes of the image at tls_offset to the base of
    // the process's area, zeroes up to tls_total, and points tp at it.
    uint32_t tls_offset;   // to the initial image, zero if there is none
    uint32_t tls_init;     // bytes to copy: the .tdata part
    uint32_t tls_total;    // bytes to reserve: .tdata plus .tbss

    // The module's own revision, as OS-9 had it. The directory keeps the
    // highest of a given name and refuses the rest, which is how a system was
    // patched: a newer module in the spare EPROM socket won over the one
    // soldered down, without anything else changing.
    uint16_t revision;
    uint16_t reserved;

    // Where the absolute addresses are, and what shape each one has. Eight
    // bytes an entry: the site and a four-bit kind in one word, the target
    // offset in the next, both counted from the start of the module.
    //
    // Four kinds. A module's own code is PC-relative under -mcmodel=medany, so
    // for a module that links nothing there is only kind 0, a pointer sitting
    // in data. But newlib and libgcc arrive prebuilt in the toolchain's default
    // code model and address globals absolutely with lui, which is kinds 1 to
    // 3 -- and none of those can be repaired from the instruction alone,
    // because twelve bits of immediate do not carry a target back. Hence the
    // target in the table rather than in the code.
    //
    // The table is the tail of the module and is NOT part of the image: the
    // loader copies reloc_offset bytes and reads the table from where the
    // module lies. So a pointer table costs four bytes per entry on the card
    // and nothing at all in RAM. With no entries, reloc_offset is module_size
    // and the copy is exactly what it always was.
    uint32_t reloc_offset;   // to the table, and the length of the image
    uint32_t reloc_count;    // eight-byte entries, zero if none

    // What follows the image and is not in it. .bss and .sbss hold no bytes in
    // the file -- they are NOBITS -- so a loader that copies the image has to
    // add this much and zero it. A module with no writable data has none, which
    // is every module that is shareable.
    uint32_t bss_size;

    uint32_t header_crc;   // complement of the sum of the first thirteen words
} ubiqos_module_header_t;

// What has to be copied for a module to run: the header and the code, and
// nothing after them.
//
// Not the name, and that is not a saving but a correctness matter. The file is
// header, code, name, table -- but in memory .bss begins immediately after the
// code, which is exactly where the name sits in the file. Copying the name and
// zeroing past it put a module's variables on top of its own name: vtdemo's
// counter read 0x65647476, which is "vtde". So the image ends at name_offset,
// bss_size follows it, and the name is read where the module lies rather than
// carried along. The relocation table is read there too.
static inline uint32_t ubiqos_module_image_size(const ubiqos_module_header_t *h)
{
    return h->name_offset;
}

// The split trailer, where a module has one: right after the relocation table.
static inline const ubiqos_split_t *ubiqos_module_split(const ubiqos_module_header_t *h)
{
    if (!((h->attr_rev >> 8) & UBIQOS_ATTR_SPLIT)) return 0;
    const ubiqos_split_t *t = (const ubiqos_split_t *)(const void *)
        ((const uint8_t *)h + h->reloc_offset + 8u * h->reloc_count);
    return t->magic == UBIQOS_SPLIT_MAGIC ? t : 0;
}

// --- SYSTEM CALLS ---------------------------------------------------------
// a7 carries the number, a0-a2 the arguments, a0 comes back with the result.
#define SYS_NULL      0u    // does nothing; exists to exercise the trap path
#define SYS_IO_PUTC   1u    // a0 = character
#define SYS_EXIT      2u    // ends the process, never returns
#define SYS_OPEN      3u    // a0 = device name       -> a0 = path number
#define SYS_WRITE     4u    // a0 = path, a1 = buffer, a2 = length
#define SYS_CLOSE     5u    // a0 = path
#define SYS_MODDIR    6u    // a0 = index, a1 = &ubiqos_modinfo_t -> a0 = 0, -1 = end
#define SYS_MEMINFO   7u    // a0 = 0 largest free block, 1 processes -> a0 = value
#define SYS_READ      8u    // a0 = path, a1 = buf, a2 = length -> a0 = read, 0 = nothing
#define SYS_EXEC      9u    // a0 = module name, a1 = argument string -> a0 = pid
#define SYS_ARGS      10u   // a0 = buffer, a1 = length -> a0 = characters copied
#define SYS_FSDIR     11u   // a0 = &ubiqos_fs_dir_t -> a0 = attr byte, -1 = end
#define SYS_FSREAD    12u   // a0 = &ubiqos_fs_io_t -> a0 = bytes read, 0 = eof
#define SYS_FSWRITE   13u   // a0 = &ubiqos_fs_io_t -> a0 = bytes written
#define SYS_FSREMOVE  14u   // a0 = name -> a0 = 0 ok, -1 failed
#define SYS_FSRENAME  59u   // a0 = &ubiqos_fs_rename_t -> a0 = 0 ok, -1 failed
#define SYS_WAIT      15u   // a0 = pid; returns when that process has exited
#define SYS_SLEEP     16u   // a0 = milliseconds; returns when they have passed
#define SYS_SETPRIO   17u   // a0 = new priority -> a0 = the old one
#define SYS_TICKS     18u   // -> a0 = milliseconds since the timer started
#define SYS_PSINFO    19u   // a0 = slot, a1 = &ubiqos_psinfo_t -> a0 = 0, -1 empty
#define SYS_BOOTSEL   20u   // reboots into the bootloader; never returns
#define SYS_ALLOC     21u   // a0 = bytes -> a0 = pointer, 0 on failure
#define SYS_FREE      22u   // a0 = pointer -> a0 = 0, -1 if not ours
#define SYS_REALLOC   23u   // a0 = pointer, a1 = bytes -> a0 = pointer
#define SYS_DATAAREA  24u   // a0 = &size or 0 -> a0 = base of this process's area
#define SYS_ALLOCBULK 25u   // a0 = bytes -> a0 = pointer, from PSRAM if there is any
#define SYS_SEND      26u   // a0 = pid, a1 = &ubiqos_msg_t -> a0 = the reply status
#define SYS_RECEIVE   27u   // a0 = &ubiqos_msg_t out -> a0 = sender pid
#define SYS_REPLY     28u   // a0 = status -> a0 = 0, -1 if nobody is being served
#define SYS_PIDOF     29u   // a0 = module name -> a0 = pid, -1 if not running
#define SYS_MKDIR     30u   // a0 = path -> a0 = 0 ok, -1 failed
#define SYS_CHDIR     31u   // a0 = path -> a0 = 0 ok, -1 no such directory
#define SYS_GETCWD    32u   // a0 = buf, a1 = length -> a0 = characters copied
#define SYS_RMDIR     33u   // a0 = path -> a0 = 0 ok, -1 not empty or not there
#define SYS_RECEIVETMO 44u  // a0 = msg out, a1 = milliseconds
#define SYS_SEEK      45u   // a0 = descriptor, a1 = offset, a2 = whence
#define SYS_FSSTAT    46u   // a0 = ubiqos_fs_stat_t -> a0 = attributes, -1 none
#define SYS_DUP       47u   // a0 = descriptor, a1 = new one or -1 -> a0 = new one
#define SYS_PIPE      48u   // a0 = int32_t[2] out -> a0 = 0, -1 if none can be had
#define SYS_LOADMOD   49u   // a0 = module name; reads it off the card into the
                            // directory -> a0 = 0, -1 not there or no room
#define SYS_REBOOT    50u   // starts the machine again; never returns
#define SYS_USBDISK   51u   // a0 = 1 hand the card to the host, 0 take it back
                            // -> a0 = 0, or -1 if there is nothing to hand over
#define SYS_PULSE     52u   // a0 = pid, a1 = type, a2 = value; never blocks
                            // -> a0 = 0, -1 no such process or the ring is full
#define SYS_ARM       53u   // a0 = path, a1 = pulse type (0 cancels)
                            // -> a0 = 0, -1 if there is no room to watch
#define SYS_DISARM    54u   // drops every watch this process holds
                            // -> a0 = how many there were
// SYS_OPEN takes the flags in a1. Zero is UBIQOS_O_RDONLY, which is what every
// caller written before they existed passed, so none of them changed meaning.

#define UBIQOS_SEEK_SET 0u   // from the start of the file
#define UBIQOS_SEEK_CUR 1u   // from where the descriptor is now
// From the end, which needs the file's length and so cannot be answered in the
// trap: SYS_SEEK sends it to the file server, the way open and read already go.
// Worth having rather than refusing, because fseek(f, 0, SEEK_END) followed by
// ftell is how nearly every C program asks how big a file is, and a port that
// cannot do it fails in a way that looks like a bug in the port.
#define UBIQOS_SEEK_END 2u
// SEEK_END is deliberately absent. It needs the file's length, and nothing can
// answer that yet: the filesystem lists sizes when it walks a directory and has
// no stat for one named file. Asking for it returns -1 rather than a number
// that would be wrong.
#define SYS_MOUNT     34u   // -> a0 = 0 ok, -1 no card
#define SYS_REPLYTO   35u   // a0 = pid, a1 = status -> a0 = 0, -1 not waiting on us
#define SYS_WIFIVER   36u   // a0 = buffer, a1 = length -> a0 = 0 ok, -1 no answer
#define SYS_WIFISCAN  37u   // a0 = -1 to look -> a0 = count; a0 = index -> a0 = rssi
#define SYS_CONFONT   38u   // a0 = font, -1 = current, a1 = out, a2 = 1 to only look
#define SYS_WIFIADDR  43u   // a0 = buffer, a1 = length -> a0 = 0 if there is one
#define SYS_WIFIJOIN  42u   // a0 = "ssid\0pass" -> a0 = 0 joined, else the status
#define SYS_WIFIRESET 60u   // no arguments; the chip comes back not on a network
#define SYS_WIFISOCK  58u   // a0 = op, a1 = port or socket, a2 = &{buf,len}
#define SYS_READABLE  39u   // a0 = path -> a0 = bytes waiting, 0 = none, -1 = no path
#define SYS_KILL      40u   // a0 = pid -> a0 = 0 ok, -1 no such process or refused
#define SYS_FOREGRND  41u   // a0 = path, a1 = pid or 0 -> a0 = 0 ok, -1 no path
#define SYS_USBINFO   55u   // a0 = what -> a0 = that field of the USB host state
#define SYS_RANDOM    56u   // a0 = buffer, a1 = length, a2 = UBIQOS_RANDOM_* -> a0 = bytes filled
#define SYS_CATCHINTR 57u   // a0 = pulse type, 0 to go back to being killed
#define SYS_GETSTAT   61u   // a0 = path, a1 = code, a2 = &{data,len} -> a0 = 0, -1
#define SYS_SETSTAT   62u   // a0 = path, a1 = code, a2 = &{data,len} -> a0 = 0, -1
// a0 = microseconds to hold a kernel critical section. It exists to test the
// one thing that cannot be tested by waiting for it to happen: whether an
// interrupt more urgent than UBIQOS_CRITICAL_BASEPRI really does run while the
// kernel is inside one. Real critical sections here measure under three
// microseconds, which is too short to tell the two mechanisms apart -- so the
// experiment has to make its own.
#define SYS_CRITHOLD  63u
#define SYS_WIFISTATS 64u   // a0 = &uint32_t[4]: commands, resyncs, retries, failures
#define SYS_NETDEV    67u   // a0 = &uint32_t[6]: lwIP up, frames in, address,
                            //   frames out, dropped, and the MAC's low word
#define SYS_VIDSTAT   65u   // a0 = &uint32_t[10]: underruns, pumps, lines, buffers,
                            //   beam, rendered, view back, history, of which deep

// What /sd/config.txt said. a0 says which setting, a1 and a2 are where to put
// it -- except for the password, which is never handed out: asking for it says
// only whether there is one. See kernel/config.c for why that is the shape.
#define SYS_DATALINK  69u   // a0 = name, a1 = &size -> a0 = the data, 0 if none
#define SYS_DATAUNLINK 70u  // a0 = what SYS_DATALINK returned
#define SYS_INTERRUPT 72u   // a0 = path -> 1 consumed (a command was ended), 0 pass it on
#define SYS_PATH      73u   // a0 = &ubiqos_fs_path_t -> a0 = 0, -1 refused
#define SYS_CHILDPULSE 74u  // a0 = pulse type, 0 for none: told when a child ends
#define SYS_FSINFO    75u   // a0 = &ubiqos_fs_info_t -> a0 = attr byte, -1 none
#define SYS_FSTOUCH   76u   // a0 = path, a1 = seconds UTC, 0 for now -> a0 = 0, -1 refused
#define SYS_KEYS      71u   // a0 = UBIQOS_KEY_OP_*, a1 = &ubiqos_keyreq_t
#define SYS_CONFIG    68u   // a0 = UBIQOS_CFG_*, a1 = buffer, a2 = length
                            //   -> a0 = the length written, or for the password
                            //      1 when one is set and 0 when it is not
#define UBIQOS_CFG_HOSTNAME 0u
#define UBIQOS_CFG_SSID     1u
#define UBIQOS_CFG_PASSWORD 2u
// What this system calls itself: "0.1.11", or "0.1.11-4-g2b90f43" for a build
// four commits past that release -- what the boot banner says. For a program
// that shows a user what it is running on, since a support question starts
// with that.
#define UBIQOS_CFG_VERSION  3u
// Which board the system was built for, by its full name -- "Adafruit Fruit
// Jam" -- and when the kernel was built, as the compiler wrote it: "Sep 27 2026
// 11:52:03". What `uname` shows as the platform and the version.
#define UBIQOS_CFG_BOARD    4u
#define UBIQOS_CFG_BUILT    5u
// The board's address on the USB cable, as text: "192.168.7.1".
#define UBIQOS_CFG_USB_ADDRESS 6u
// The settings a board keeps in flash, for a board with no card to keep
// /sd/config.txt on: their text, in config.txt's own form, one "key = value"
// a line. Zero length when none are kept.
#define UBIQOS_CFG_STORED   7u
// Keep one, or with an empty value forget it: a1 = &ubiqos_cfgreq_t. It is
// written to flash, and takes effect at the next start -- a name mDNS has
// announced cannot be unsaid, and an address is the link's. A card's
// config.txt, where there is one, still wins. Answers 0, or one of these:
#define UBIQOS_CFG_SET      8u
#define UBIQOS_CFG_ENOKEY   (-2)   // not a setting kept in flash
#define UBIQOS_CFG_EVALUE   (-3)   // not a value that setting can take
#define UBIQOS_CFG_EFULL    (-4)   // the settings would not fit their sector
#define UBIQOS_CFG_EFLASH   (-5)   // written, and read back different
#define UBIQOS_CFG_ENOMEM   (-6)   // no room in the memory pool to write it

// The keys kept in flash are hostname, usb_address and timezone. The network
// and its password are not among them: a password belongs in the key store,
// sealed, and not in a sector anybody with a probe can read.
typedef struct {
    char key[16];
    char value[48];     // empty: forget this key
} ubiqos_cfgreq_t;

// --- STATUS -----------------------------------------------------------------
// Everything about a device that is not its data: how loud, how fast, how big.
//
// This is OS-9's getstat and setstat rather than Unix's ioctl, and the
// difference is the point. ioctl is one call whose direction and argument size
// are packed into bits of the request number, so a wrong number is a wrong
// pointer used the wrong way; here the direction is which call you made, and
// the length travels with the pointer so a driver can refuse a caller that
// disagrees with it about the size. There is no _IOWR and nothing to decode.
//
// The alternative, which this replaces, was a command per setting that reached
// around the driver: `volume` wrote the audio codec's registers over /dev/i2c,
// so the chip's address and the meaning of its registers lived in two places
// and a second program could have set the volume without the driver knowing.
typedef struct {
    void    *data;
    uint32_t len;
} ubiqos_stat_t;

// Codes below 0x100 mean the same thing on every device that answers them at
// all. From 0x100 they belong to one kind of device and are listed with it.
// Unknown is always -1: a caller finds out what a device can do by asking.
#define UBIQOS_SS_RATE     0x0001u  // uint32_t, samples or bits per second

// Audio.
#define UBIQOS_SS_VOLUME   0x0100u  // uint32_t 0-100; 100 is full scale
// The DMA's ring, copied out in the order it is being played, starting from
// where the DMA is reading now. Diagnostic: it is the only way to see what the
// hardware is actually being fed, short of a probe on the I2S pins, and it is
// what separates a fault in the writer from a fault in the codec.
#define UBIQOS_SS_RINGDUMP 0x0101u  // the whole ring, as bytes

// A driver that owns an interrupt, reporting on how well it is being let run.
// getstat fills the struct; setstat with any data resets the worst case, which
// otherwise stands for ever after one early stall and makes every later
// measurement that same number.
#define UBIQOS_SS_IRQSTATS 0x0200u  // ubiqos_irqstats_t
// setstat: uint32_t, non-zero to start the interrupt and the conversions.
//
// A driver that takes an interrupt at boot and gets it wrong takes the machine
// with it before USB is up, and the only way back in is the BOOTSEL button.
// Coming up inert and being started from the shell makes a bad experiment cost
// a power cycle instead.
#define UBIQOS_SS_RUN      0x0201u
// A pin below 32 for the handler to toggle on every run, or 0xffffffff for
// none. It exists so that the latency a driver measures with the board's own
// clock can be checked from outside with an oscilloscope, which is a different
// instrument answering the same question -- and the first one was measuring
// itself.
#define UBIQOS_SS_IRQPIN   0x0202u

// A sweep. setstat arms it with a channel and a count and the handler fills the
// buffer as the conversions come round; getstat says how far it has got. The
// span is MEASURED between the first sample and the last rather than worked out
// from the nominal rate, so a timebase drawn from it is what happened and not
// what was asked for.
#define UBIQOS_SS_CAPTURE  0x0203u  // ubiqos_adccap_t
#define UBIQOS_SS_CAPDATA  0x0204u  // uint16_t[], the samples themselves
// Which ADC channels the driver actually got, as a bit per channel. The board
// labels its inputs A1 to A5 and channel n is GP(40+n), so the bit number IS
// the label -- and a missing bit is a pin that belongs to something else.
#define UBIQOS_SS_ADCCHANS 0x0205u  // uint32_t bitmask
typedef struct {
    uint32_t channel;
    uint32_t count;      // asked for
    uint32_t taken;      // filled so far; equal to count when the sweep is done
    uint32_t span_us;    // first sample to last, measured
} ubiqos_adccap_t;

// Digital I/O. A pin is set up once with MODE and then driven with LEVEL; a
// read of the device gives every pin's input level as two 32-bit words, low
// pins first.
#define UBIQOS_SS_GPIO_MODE  0x0300u   // ubiqos_gpio_t, .value is a UBIQOS_PIN_*
#define UBIQOS_SS_GPIO_LEVEL 0x0301u   // ubiqos_gpio_t, .value is 0 or 1
// getstat with this one names the owner instead of refusing silently: the
// caller puts the pin in .pin and gets up to .value bytes of name back.
#define UBIQOS_SS_GPIO_OWNER 0x0302u   // ubiqos_gpio_owner_t
// Every pin's input level at once, as a uint64_t, low pin in bit 0. A snapshot
// rather than a stream: reading the device gives edge events instead.
#define UBIQOS_SS_GPIO_LEVELS 0x0303u  // uint64_t
// Watch a pin for edges, or stop. Reading the device then gives one
// ubiqos_gpio_event_t per edge, and a read blocks until there is one -- which
// is how a program waits for a button without spinning on it.
#define UBIQOS_SS_GPIO_WATCH 0x0304u   // ubiqos_gpio_watch_t

// What the hardware and the handler actually think, for when a watch produces
// nothing and the question is which half is wrong.
// --- THE ESP32-C6 LINK ------------------------------------------------------
// Two pins, and a code each, because the chip's ROM wants them moved in a
// sequence with waiting in between and a trap is the wrong place to wait. The
// driver owns the pins; the program owns the timing. See modules/espflash.
#define UBIQOS_SS_ESP_STRAP  0x0400u   // uint32_t 0/1: 0 holds IO9 low, which
                                       //   is what the ROM samples at reset to
                                       //   choose the serial bootloader
#define UBIQOS_SS_ESP_RESET  0x0401u   // uint32_t 0/1: 0 holds EN low. This
                                       //   resets the audio DAC as well; they
                                       //   share the pin on this board.

#define UBIQOS_SS_ESP_STATS  0x0402u   // uint32_t[3]: bytes taken by the
                                       //   handler, bytes dropped for want of
                                       //   room, bytes waiting to be read

#define UBIQOS_SS_GPIO_DEBUG 0x0305u   // uint32_t[6]: inte, intr, ints, calls, pending, dropped

// --- the touch screen ------------------------------------------------------
//
// getstat only. A touch controller answers in whatever coordinate range its own
// configuration holds, and that range need not be the panel's -- the same chip
// is sold against several. A program turning a finger into a pixel therefore
// has to ask, and it asks the chip rather than the board header, because the
// configuration lives in the controller and can be rewritten.
#define UBIQOS_SS_TOUCH_RANGE 0x0500u  // ubiqos_touch_range_t

// --- /dev/acm, the serial device at the other end of the USB socket --------
//
// Which device it is, because "a serial port" is not an answer: a BleuIO
// dongle of the older kind comes up first as its own bootloader, 2DCF:6001,
// and only after some seconds as the dongle, 2DCF:6002 -- and a program that
// talks to whatever opened first talks to the bootloader. 0 when nothing is
// attached.
#define UBIQOS_SS_ACM_ID    0x0600u    // getstat -> uint32_t, VID << 16 | PID

// Reset the USB bus the device is on. The host sees it leave and come back,
// counts it again and it reappears as /dev/acm, so a program asks for this
// and then waits for UBIQOS_SS_ACM_ID to answer. It is for a device whose USB
// side still works while nothing behind it answers -- an old BleuIO dongle
// does that after hours of scanning, and only a reset or the power brings it
// back. -1 where this host cannot: on PIO-USB a bus reset would take the hub
// and every other device on it along.
#define UBIQOS_SS_ACM_RESET 0x0601u    // setstat, no data

// --- /dev/iq, a FUNcube Dongle Pro+ on the USB host ------------------------
//
// Reading gives the radio's samples: int16 I, int16 Q, 192,000 pairs a second.
// Only one process can have it open, and opening fails when no dongle is
// plugged in. Time is kept: a packet that was lost is silence of its length.
typedef struct {
    uint32_t attached;       // 1 while the dongle is there
    uint32_t streaming;      // 1 while it is sending
    uint32_t waiting;        // bytes a read could have now
    uint32_t packets;        // since the open, and so for all of these
    uint32_t missed;         // did not come, or came damaged
    uint32_t empty;          // of those, came with nothing in them
    uint32_t late;           // and not asked for: the frame was full
    uint32_t overruns;       // core 1's loop did not empty its packets in time
    uint32_t dropped;        // pairs the reader was too late for
    uint32_t restarts;       // times the stream had to be started again
    uint32_t refused;        // times the dongle would not start it
    uint32_t other_us_max;   // the most the rest of the bus used of a frame
    uint32_t frame_us_max;   // and the most of a frame that was used in all
} ubiqos_iq_status_t;
#define UBIQOS_SS_IQ_STATUS 0x0620u    // getstat -> ubiqos_iq_status_t

// The dongle is tuned with 64-byte HID reports, one out and one back.
// setstat sends one, and is -1 while the last is still on its way; getstat
// takes the answer, and is -1 until there is one.
#define UBIQOS_SS_IQ_REPORT 0x0621u    // uint8_t[64]

#define UBIQOS_GPIO_FALL 1u
#define UBIQOS_GPIO_RISE 2u

typedef struct {
    uint32_t pin;
    uint32_t edges;        // UBIQOS_GPIO_FALL, UBIQOS_GPIO_RISE, both, or 0 to stop
    // How long after an accepted edge to ignore that pin. A mechanical button
    // makes a burst of edges over several milliseconds and there is no
    // arrangement of hardware here that removes them; 20 ms is the usual
    // answer and 0 means take everything, which is what a clean signal wants.
    uint32_t debounce_ms;
} ubiqos_gpio_watch_t;

typedef struct {
    uint8_t  pin;
    uint8_t  level;        // what it became
    uint16_t reserved;
    uint32_t at_ms;        // when, by the same clock as ubiqos_ticks_now
} ubiqos_gpio_event_t;

#define UBIQOS_PIN_IN        0u
#define UBIQOS_PIN_IN_PULLUP 1u
#define UBIQOS_PIN_IN_PULLDN 2u
#define UBIQOS_PIN_OUT       3u
#define UBIQOS_PIN_RELEASE   4u   // give it back, and leave it an input

typedef struct {
    uint32_t pin;
    uint32_t value;
} ubiqos_gpio_t;

typedef struct {
    uint32_t pin;
    char     who[24];   // empty if nothing has it
} ubiqos_gpio_owner_t;

typedef struct {
    uint32_t taken;         // how many times the handler has run
    uint32_t overruns;      // times it found more than one thing waiting
    uint32_t worst_gap_us;  // longest it was ever kept from running
    uint32_t best_gap_us;
    uint32_t expected_us;   // what the hardware asks for
    uint32_t priority;      // its raw Arm priority value
} ubiqos_irqstats_t;

// --- MESSAGES -------------------------------------------------------------
// A rendezvous, in the manner of OSE and MINIX. The sender blocks until the
// receiver has replied, which is what makes the pointer safe: the buffer cannot
// move or be rewritten while its owner is stopped. Nothing is copied and nothing
// is allocated -- there is one address space, so a pointer means the same thing
// everywhere, and the queue of waiting senders is a list through the process
// table like the ready queues and the sleep list already are.
//
// A queue can therefore never be longer than there are processes, which is why
// there is no filter on receive: the usual argument against selective receive is
// the cost of scanning an unbounded mailbox, and this one is bounded at sixteen.
// Receive takes whatever comes and the receiver dispatches on type.
//
// Arming is not the same thing and does not replace it. OSE's selective receive
// filters at the taking-out end: signals you are not ready for stay queued, so
// a state machine can leave them until it changes state. Arming filters at the
// putting-in end -- which descriptors may speak to you at all -- and its point
// is different: it brings sources that are not messages into the same waiting
// place. What is genuinely missing here is the deferral. A receiver must take
// what arrives and put aside anything it is not ready for itself, and for
// messages there is at least ubiqos_reply_to, which lets a server accept a
// second request before answering the first.
typedef struct {
    uint32_t type;    // what this is; the receiver switches on it
    uint32_t len;     // how much data points at
    void *data;       // the sender's own memory, valid until the reply
    int32_t sender;   // filled in by receive; ignored on send
} ubiqos_msg_t;

#define UBIQOS_MSG_WRITE     1u   // data = characters, len = how many

// The filesystem is a service. These are sent by the kernel on a process's
// behalf when it makes a filesystem call, not by the process itself: data
// points at the request the process already built, which stays valid because
// the process is blocked in send until the answer comes back.
#define UBIQOS_MSG_FS_READ   2u
#define UBIQOS_MSG_FS_WRITE  3u
#define UBIQOS_MSG_FS_REMOVE 4u
#define UBIQOS_MSG_FS_DIR    5u
#define UBIQOS_MSG_FS_MKDIR  6u
#define UBIQOS_MSG_FS_CHDIR  7u
#define UBIQOS_MSG_FS_RMDIR  8u
#define UBIQOS_MSG_FS_MOUNT  9u
#define UBIQOS_MSG_FS_OPEN   10u   // data = path -> a descriptor
#define UBIQOS_MSG_FS_FDIO   11u   // data = ubiqos_fs_fdio_t
#define UBIQOS_MSG_FS_STAT   12u   // data = ubiqos_fs_stat_t
#define UBIQOS_MSG_FS_LOADMOD 13u  // data = module name, without the extension
#define UBIQOS_MSG_FS_USBDISK 14u  // data = 1 give the card away, 0 take it back
#define UBIQOS_MSG_FS_EXEC   15u   // data = ubiqos_fs_exec_t -> the new pid
#define UBIQOS_MSG_FS_SEEK   16u   // data = ubiqos_fs_seek_t
#define UBIQOS_MSG_FS_RENAME 17u   // data = ubiqos_fs_rename_t
// Writing the key store erases a flash sector, which takes tens of
// milliseconds with the flash unreadable throughout. That is the filesystem
// server's kind of work -- long, and not to be done in a trap.
#define UBIQOS_MSG_FS_KEYSET 18u   // data = ubiqos_keyreq_t
// The search path lives with the loader that walks it, so that setting it can
// never land halfway through a load that is reading it.
#define UBIQOS_MSG_FS_PATH   19u   // data = ubiqos_fs_path_t
// The settings kept in flash, rewritten: a sector erase again.
#define UBIQOS_MSG_FS_CONFIG 20u   // data = ubiqos_cfgreq_t
#define UBIQOS_MSG_FS_INFO   21u   // data = ubiqos_fs_info_t
#define UBIQOS_MSG_FS_TOUCH  22u   // data = ubiqos_fs_touch_t

// Where a program not in flash is looked for: directories, each naming its
// volume first, separated by colons -- "/sd/bin:/sd". One list for the whole
// machine rather than one per process, because the startup file that sets it
// is not the shell anybody will type into afterwards. Empty means flash only.
#define UBIQOS_PATH_MAX 128u
typedef struct {
    const char *set;    // the new path, or NULL to leave it as it is
    char       *out;    // the path as it is afterwards, or NULL
    uint32_t    cap;    // room in out, terminator included
} ubiqos_fs_path_t;

// How long a name a directory listing may hand back, terminator included. FAT's
// 8.3 needed twelve; VFAT's long names are read now, and ".wasm" alone does not
// fit an 8.3 extension, so an application format needed more. Sixty-four is
// what the filesystem keeps; OS-9 allowed twenty-nine and nobody found it
// short. Anything that receives a name from a listing must have this much room.
#define UBIQOS_DIRNAME_MAX 65u

// How a file is being opened. The numbers are POSIX's, so ubiqos_posix.h can
// alias them rather than translate. The kernel acts on them: it refuses a file
// that is not there unless one of the creating flags is given, empties it for
// TRUNC, and puts the descriptor at the end for APPEND -- all before the caller
// sees the descriptor, which is what makes them worth having in the kernel
// rather than arranged afterwards by whoever opened it.
// The file server's answer to a request it will not carry out, as opposed to
// one it cannot: the file is there, and this caller may not read it. Only
// /sd/config.txt is refused today -- see is_secret in kernel/fsserver.c -- and
// the point of a code of its own is that "no such file" would send somebody
// looking for a file that is sitting right there in ls.
#define UBIQOS_FS_REFUSED (-2)

#define UBIQOS_O_RDONLY 0u
#define UBIQOS_O_WRONLY 1u
#define UBIQOS_O_RDWR   2u
#define UBIQOS_O_CREAT  0x40u
#define UBIQOS_O_TRUNC  0x200u
#define UBIQOS_O_APPEND 0x400u

typedef struct {
    const char *name;
    uint32_t    flags;
} ubiqos_fs_open_t;

// Making a process of a module is not the small operation it looks like. A
// single-instance module has to be copied to the address it was linked for,
// and for the wasm interpreter that is a third of a megabyte out of flash and
// into PSRAM -- two chip selects on one QSPI bus. Done inside a trap it is tens
// of milliseconds with interrupts off, and on 3 Sep 2026 that killed the USB
// bus every time the interpreter was started: three missed polls end a
// transfer, and TinyUSB never asks the hub again. A tight loop in a trap is an
// interrupt blackout whether or not anybody wrote it as one.
//
// So process creation is a service, like the filesystem and the WiFi
// coprocessor, and for the same reason. The pointers here may be passed raw
// because the sender blocks until the reply: its memory cannot move or go away
// while the server is reading it.
typedef struct {
    const ubiqos_module_header_t *module;
    const char                   *args;
} ubiqos_fs_exec_t;

// The WiFi coprocessor is a service too, for the same reason the filesystem is:
// talking to it means waiting seconds for a scan, and waiting must not happen
// inside a trap.
#define UBIQOS_MSG_WIFI_VER  10u
#define UBIQOS_MSG_WIFI_SCAN 11u
#define UBIQOS_MSG_WIFI_JOIN 12u
#define UBIQOS_MSG_WIFI_ADDR 13u

typedef struct {
    int32_t index;   // scan: -1 to look, otherwise which entry
    char *buf;
    uint32_t len;
} ubiqos_wifi_req_t;

// Sockets, which the coprocessor provides rather than this machine: the chip
// carries the TCP/IP stack, so what crosses here is a socket number and bytes,
// not packets. That is why there is no network stack in UbiqOS and why there is
// not going to be one -- see the note at the top of modules/wifilib.
//
// One message with an operation inside it rather than five message types. The
// five would each need a syscall number too, and what they have in common -- a
// socket, a buffer, a length -- is exactly one struct.
#define UBIQOS_MSG_WIFI_SOCK 14u
// Hold the coprocessor in reset and let it come back. It loses the network.
#define UBIQOS_MSG_WIFI_RESET 15u
// How the command channel to the chip has actually been behaving: commands
// sent, times a reply had to be resynchronised, times one was retried, times
// one failed anyway. Four uint32_t into r->buf.
//
// It exists because a channel that resynchronises occasionally and one that
// resynchronises constantly look identical from outside, and the difference is
// the entire question. Without a count, a day was spent on the wrong half.
#define UBIQOS_MSG_WIFI_STATS 16u

#define UBIQOS_SOCK_LISTEN 0u   // arg = port      -> the listening socket, or -1
#define UBIQOS_SOCK_ACCEPT 1u   // arg = that sock -> a client socket, or -1 for nobody
#define UBIQOS_SOCK_RECV   2u   // arg = client    -> bytes read; 0 means not yet
#define UBIQOS_SOCK_SEND   3u   // arg = client    -> bytes written
#define UBIQOS_SOCK_CLOSE  4u   // arg = client    -> 0
// Diagnostics, so that what the chip thinks and what this side thinks can be
// compared instead of assumed. They are separate calls rather than one packed
// number because a packed number would have to be unpacked by every caller.
#define UBIQOS_SOCK_STATE  5u   // arg = socket    -> the chip's TCP state
#define UBIQOS_SOCK_OWNER  6u   // arg = socket    -> pid, -1 nobody, -2 reaped
#define UBIQOS_SOCK_PORT   7u   // arg = socket    -> the port it serves, or 0
#define UBIQOS_SOCK_LISTEN_ON 8u // arg = (stack << 16) | port -> socket, or -1

// ping, which is not a socket but goes to the same server for the same reason:
// that server IS the one context lwIP may be touched from.
// How many answers a browse keeps. A home network has a handful of services
// and a list nobody can read is not a better list.
#define UBIQOS_MDNS_MAX 12u

#define UBIQOS_SOCK_PING   9u   // buf = the host, len its length -> 0 started
#define UBIQOS_SOCK_PINGST 10u  // buf = &uint32_t[3]: state, address, us

// Asking the network what is on it. A question goes out on EVERY interface,
// which is the difference between this and lwIP's own .local lookup: that one
// uses the default netif and nothing else, so a name on the other network is
// simply never asked about.
#define UBIQOS_SOCK_BROWSE 11u  // buf = the service, e.g. "_http._tcp.local"
#define UBIQOS_SOCK_FOUND  12u  // arg = which, buf = a name -> its length

// Making a connection rather than answering one -- see ubiqos_sock_connect.
// arg = (stack << 16) | port, buf = the host, len its length.
#define UBIQOS_SOCK_CONNECT 13u

// Who is at the other end. buf = &uint32_t, filled with the peer's IPv4
// address in host order -- 0xC0A80701 for 192.168.7.1 -- and 0 for a peer
// that came over IPv6. A server that answers on
// every interface cannot otherwise tell the cable from the WiFi, and a shell
// that may be reached over one but not the other has to know which it is.
#define UBIQOS_SOCK_PEER   14u

// Datagrams: UDP, over IPv4 and, where the build has it, IPv6. A socket that
// sends and receives whole messages to and from anybody, with an address on
// each -- see ubiqos_udp_open and the three after it. ADDR turns a name or a
// numeric address into one of those addresses, asking DNS if it must.
#define UBIQOS_SOCK_UDP      15u  // arg = (stack << 16) | local port, 0 for any -> socket
#define UBIQOS_SOCK_SENDTO   16u  // arg = socket, buf = &ubiqos_dgram_t -> bytes sent
#define UBIQOS_SOCK_RECVFROM 17u  // arg = socket, buf = &ubiqos_dgram_t -> bytes, 0 none
#define UBIQOS_SOCK_ADDR     18u  // arg = stack << 16, buf = &ubiqos_dgram_t -> 0, 1 asking

// What a listening socket is for, said to the network -- see ubiqos_sock_announce.
#define UBIQOS_SOCK_ANNOUNCE 19u  // arg = socket, buf = "_ssh._tcp" -> 0, or -1

// --- WHICH STACK ------------------------------------------------------------
//
// There is going to be more than one. The NINA coprocessor carries its own
// TCP/IP and answers these calls over SPI; lwIP over CDC-NCM would be a second,
// with its own sockets, its own numbering and no knowledge of the first.
//
// So a socket number says which stack owns it. The stack is the high byte and
// the index the low one, which leaves NINA -- stack 0, sockets 0 to 9 -- with
// exactly the numbers it always had. Nothing that speaks to it today changes.
//
// This is the same answer a file descriptor gives: the number does not say
// which driver is behind it, the table does. What makes it work here is that
// each stack is already a SERVER PROCESS -- a socket call is a message, because
// waiting inside a trap stops the machine -- so dispatching is choosing a pid.
#define UBIQOS_NET_STACKS  4u
#define UBIQOS_NET_NINA    0u   // the coprocessor, over SPI
#define UBIQOS_NET_LWIP    1u   // lwIP: the USB cable (CDC-NCM) and the WiFi (ESP-Hosted)

// A stack RETURNS numbers already carrying its own byte, and receives them
// with the byte stripped. So NINA, whose byte is zero, needs no change at all,
// and a second stack tags what it hands out with UBIQOS_SOCK_MAKE.
#define UBIQOS_SOCK_MAKE(stack, n) ((int32_t)(((uint32_t)(stack) << 8) | ((uint32_t)(n) & 0xffu)))
#define UBIQOS_SOCK_STACK(s)       ((((uint32_t)(s)) >> 8) & 0xffu)
#define UBIQOS_SOCK_INDEX(s)       (((uint32_t)(s)) & 0xffu)

// TCP's own state numbers, as nina-fw reports them.
#define UBIQOS_TCP_CLOSED      0u
#define UBIQOS_TCP_LISTEN      1u
#define UBIQOS_TCP_SYN_SENT    2u
#define UBIQOS_TCP_SYN_RCVD    3u
#define UBIQOS_TCP_ESTABLISHED 4u
#define UBIQOS_TCP_FIN_WAIT_1  5u
#define UBIQOS_TCP_FIN_WAIT_2  6u
#define UBIQOS_TCP_CLOSE_WAIT  7u
#define UBIQOS_TCP_CLOSING     8u
#define UBIQOS_TCP_LAST_ACK    9u
#define UBIQOS_TCP_TIME_WAIT  10u

typedef struct {
    uint32_t op;      // UBIQOS_SOCK_*
    uint32_t arg;     // a port for LISTEN, a socket for everything else
    uint8_t *buf;
    uint32_t len;
} ubiqos_wifi_sock_t;

// Where a datagram goes or came from. One shape for both protocols, so that a
// program that only answers whoever wrote to it never needs to know which.
//
// zone matters only for a link-local IPv6 address -- fe80:: -- which means
// nothing without saying which interface it is on. A datagram that arrives
// carries the zone of the interface it came in on, and sending back to the
// same address goes out of the same one. Zero is "no zone", which is right for
// every other kind of address.
#define UBIQOS_AF_INET   4u
#define UBIQOS_AF_INET6  6u
typedef struct {
    uint8_t  family;     // UBIQOS_AF_INET or UBIQOS_AF_INET6
    uint8_t  zone;       // the interface of a link-local IPv6 address, else 0
    uint16_t port;       // in host order
    uint8_t  addr[16];   // in network order; an IPv4 address is the first four
} ubiqos_sockaddr_t;

// One datagram's worth of arguments: an address, and a buffer with its length.
// SENDTO reads all three. RECVFROM fills in the address and as much of the
// datagram as len has room for; the rest of a longer one is lost, which is
// what a datagram socket does everywhere. ADDR reads data and len as the name
// to look up, and fills in addr.
typedef struct {
    ubiqos_sockaddr_t addr;
    uint8_t *data;
    uint32_t len;
} ubiqos_dgram_t;

// --- A TOUCH SCREEN --------------------------------------------------------
//
// What a read of /dev/touch hands back: however many fingers are down and where
// each is. Five, because that is what the controller on the Waveshare panel
// reports and more would be a number nobody can use.
//
// Reading it is a poll and never waits. No fingers is `points == 0` and not an
// error, the same contract every other read in this system has: nothing yet is
// not an end.
// --- drawing on the panel --------------------------------------------------
//
// A scene is a list of things to draw, held as DATA in RAM, and the kernel
// rasterises it one band at a time inside the video interrupt.
//
// It is data and not a callback on purpose, and the reason is the QMI rule: a
// module's code lives in flash, and nothing reached from an interrupt may. A
// callback into the application would be exactly the forbidden thing, and it
// would fail as a stalled bus rather than as a wrong picture. A list is read by
// kernel code in SRAM, over and over, once per band -- so the bitmaps a scene
// points at have to be in RAM too.
//
// Items are drawn in order, so later ones cover earlier ones. Everything is
// clipped to the band being built, which is what keeps the cost proportional to
// what is actually on those sixteen lines rather than to the size of the list.
#define UBIQOS_DRAW_RECT   0u   // colour, filled
#define UBIQOS_DRAW_MASK   1u   // one bit a pixel: colour where set, nothing
                                //   where clear. Rows are (w + 7) / 8 bytes,
                                //   the top bit leftmost. Big digits are these:
                                //   a 48x64 glyph is 384 bytes and its colour is
                                //   chosen when it is drawn, not when it is made.
#define UBIQOS_DRAW_BITMAP 2u   // a byte a pixel, through the scene's palette
#define UBIQOS_DRAW_TEXT   3u   // the console's own 8x16 font, in `colour`.
                                //   `data` is a NUL-terminated string -- which
                                //   must be in SRAM like everything else a
                                //   scene points at -- and `w` is a whole-number
                                //   scale, 1 to 8. `h` is ignored.
                                //
                                //   Here so that labels and units cost the
                                //   application no font of its own: the glyphs
                                //   are the kernel's, already in SRAM, and only
                                //   the big figures need masks.
#define UBIQOS_DRAW_PLOT_FILL 4u // a curve, filled beneath it. A column is TWO
                                 //   pixels wide, and `data` is (w + 1) / 2
                                 //   bytes, one a column: the row, counted down
                                 //   from `y`, where the curve is in that
                                 //   column, 0 to h - 1, or UBIQOS_PLOT_NONE for
                                 //   a column with no reading. From that row to
                                 //   the bottom of the item is `colour`. Put `x`
                                 //   on an even pixel and each column is one
                                 //   32-bit store a row.
#define UBIQOS_DRAW_PLOT_LINE 5u // the same bytes, drawn as the curve itself:
                                 //   each column lit from the previous column's
                                 //   row to its own, two pixels deep, so a steep
                                 //   rise is a stroke and not a scatter of dots.
                                 //
                                 //   Two kinds over one array, so a chart is its
                                 //   fill and its line for w / 2 bytes of SRAM --
                                 //   drawn as rectangles it was two a column,
                                 //   sixteen bytes each, against five kilobytes
                                 //   free. `h` is at most 255, which is what a
                                 //   byte can count.
#define UBIQOS_PLOT_NONE      0xffu

typedef struct {
    uint16_t kind;
    uint16_t colour;        // RGB565, for RECT and MASK
    int16_t  x, y;          // top left; may be negative, and is clipped
    uint16_t w, h;
    const void *data;       // MASK and BITMAP; ignored by RECT
} ubiqos_draw_item_t;

#define UBIQOS_TOUCH_MAX 5u

typedef struct {
    uint32_t points;
    struct { uint16_t x, y; } p[UBIQOS_TOUCH_MAX];
} ubiqos_touch_t;

// What the controller says about itself: the range it reports coordinates in,
// how many fingers this configuration tracks, and its own version numbers. Read
// with UBIQOS_SS_TOUCH_RANGE.
//
// width and height are counts and not inclusive maxima: the 4.3B's controller
// answers 800 by 480 for a panel of exactly that, so a coordinate runs 0 to
// width - 1. The GT911 datasheet calls them the X and Y output maximum, which
// is where the temptation to read them as 799 and 479 comes from.
//
// points is what the configuration says, and a driver may well return fewer:
// UBIQOS_TOUCH_MAX is five, and this panel's configuration claims ten.
typedef struct {
    uint16_t width, height;
    uint16_t points;         // fingers this configuration tracks, not fingers down
    uint16_t firmware;       // as the chip reports it
    uint16_t config;         // the configuration version, which changes if rewritten
    uint16_t reserved;
} ubiqos_touch_range_t;

// What a touch descriptor carries, so the driver knows nothing about a board.
// i2c_index is 0 or 1; the rest are pins, the controller's address and the bus
// speed.
typedef struct {
    uint32_t i2c_index;
    uint32_t sda_pin, scl_pin;
    uint32_t int_pin, rst_pin;
    uint32_t addr;
    uint32_t baud;
} ubiqos_touch_config_t;

#define UBIQOS_MEM_LARGEST_FREE 0u
#define UBIQOS_MEM_PROCESSES    1u
#define UBIQOS_MEM_BULK_FREE    2u   // largest free block in PSRAM
#define UBIQOS_MEM_BULK_SIZE    3u   // how much PSRAM there is at all
// Assertions the kernel has stepped over, and where the last one was. A failed
// TU_ASSERT in the USB stack is an unconditional ebreak on RISC-V, which the
// trap handler steps past so the machine survives -- see the note in
// syscalls.c. The count is here because the printed line goes to the screen and
// the UART, not to the USB console, so a session on the serial port could not
// otherwise tell whether anything had happened.
// How many of the kernel's pipe rings and network sockets are spoken for, out
// of the eight there are of each. Both are small fixed tables, and a service
// that fails to start because they are full says nothing about why -- which is
// how an afternoon went once.
#define UBIQOS_MEM_PIPES        6u   // rings in use
#define UBIQOS_MEM_SOCKETS      7u   // lwIP sockets in use
// Every free byte in a pool, not only the largest piece. The two together say
// how fragmented it is. A kernel older than these answers with the largest
// free block instead, which is what it answers anything it does not know.
#define UBIQOS_MEM_TOTAL_FREE   8u   // SRAM
#define UBIQOS_MEM_BULK_TOTAL   9u   // PSRAM
#define UBIQOS_MEM_ASSERTS      4u
#define UBIQOS_MEM_ASSERT_LAST  5u

// What SYS_USBINFO will tell you about the PIO USB host. This exists because
// reading the same state with a debug probe is not free: memory access on
// Hazard3 halts the processor, and PIO-USB loses transactions while it is
// stopped, so the probe produces the failure it was there to watch. Ask the
// running machine instead.
#define UBIQOS_USB_REARMS       0u   // refused asks that had to be repeated
#define UBIQOS_USB_RECOVERIES   1u   // submitted transfers found lost
#define UBIQOS_USB_REPEATKEY    2u   // the HID usage now repeating, 0 for none
#define UBIQOS_USB_KEYSIN       3u   // bytes ever pushed into the key ring
#define UBIQOS_USB_CDCREARMS    5u   // times the dongle's read was queued again
#define UBIQOS_USB_CDCGIVEUP    6u   // 1 once the dongle stopped being asked
#define UBIQOS_USB_ROOT         4u   // init | connected<<1 | fullspeed<<2 | susp<<3 | event<<8

// What the HOST has done to this device's bus. These exist because a network
// over USB does not come back on its own when a Mac wakes from sleep, in this
// project and in every other one here that carries CDC-NCM -- and before that
// can be blamed on the host, this end has to be able to say whether it even
// noticed. It could not: nothing was listening for suspend or resume at all.
#define UBIQOS_USB_SUSPENDS     7u   // times the host suspended the bus
#define UBIQOS_USB_RESUMES      8u
#define UBIQOS_USB_MOUNTS       9u   // times it configured us
#define UBIQOS_USB_UNMOUNTS    10u
#define UBIQOS_USB_LASTEVENT   11u   // milliseconds since boot of the last one

// Core 1's own pulse. The USB host loop runs there and nothing else does, so
// whether it is running is the first question any USB fault raises -- and it
// could not be answered: the debugger cannot halt core 1 on this part, in a
// healthy board as much as a broken one. Two words settle it without one.
//
// AGE is milliseconds since the loop last began a pass, computed when asked.
// The count alone would need two readings and a subtraction; the age answers
// it in one, which matters when the thing being diagnosed may not survive the
// second command.
#define UBIQOS_USB_CORE1_BEATS 12u   // passes of the host loop since boot
#define UBIQOS_USB_CORE1_AGE   13u   // ms since the last one began

// Times the host cleared a halt on one of our endpoints while the controller
// still held a buffer there, and the driver took it back. Each one is a panic
// that did not happen -- see lib/tinyusb-patched/README.md -- and a count of
// zero after a Mac restart says the path was never exercised, not that it works.
#define UBIQOS_USB_HALT_TAKEBACKS 14u

// Times a port reset behind a hub never finished -- a plug that bounced -- and
// the enumeration was ended so the hub could report the port again. Before
// that change such a plug left the hub deaf for the rest of the run; see
// lib/tinyusb-patched/README.md. Zero says the path never ran, not that it works.
#define UBIQOS_USB_ENUM_RESTARTS 15u
// addr | instance<<8 | wanted<<16 | armed<<17 | idle<<24, for eight slots
#define UBIQOS_USB_HID          0x10u
// dev<<0 | ep<<8 | has_transfer<<16 | started<<17 | stalled<<18 | failed<<24
#define UBIQOS_USB_EP           0x20u
#define UBIQOS_USB_EP_COUNT     32u

// Where the second pool lives: the XIP window after sixteen megabytes of flash
// address space, which is also where our resident module region ends.
#define UBIQOS_PSRAM_BASE       0x11000000u

// Where a single-instance module is linked and loaded.
//
// Position independence exists so that one copy of a module's code can serve
// several processes, each at whatever address it is given. A module that may
// only run once has no such problem: it can be given an address and linked at
// it. That is the whole trade -- give up being relocatable, and absolute
// addresses and writable data both simply work.
//
// The last half megabyte of an eight megabyte PSRAM, kept back from the bulk
// pool. A constant rather than something worked out at run time, because the
// module has to be LINKED at it -- which is the entire point.
#define UBIQOS_SINGLE_RESERVE   (512u * 1024u)
#define UBIQOS_SINGLE_BASE      0x11780000u

// Where such a module's CODE is linked. A .mod file is the header followed by
// the payload, and the whole file is copied to the base -- so the payload lands
// one header further on, and that is the address the linker must be told. Get
// this wrong and every absolute address is off by the size of the header, which
// shows up as a misaligned store somewhere unrelated. make_module checks it.
#define UBIQOS_SINGLE_HEADER    52u
#define UBIQOS_SINGLE_TEXT      (UBIQOS_SINGLE_BASE + UBIQOS_SINGLE_HEADER)

// The call itself. It is identical in every module, so it belongs here.
#if defined(__riscv)

static inline int32_t ubiqos_syscall(uint32_t id, uint32_t a, uint32_t b, uint32_t c)
{
    register uint32_t r_id __asm__("a7") = id;
    register uint32_t r_a0 __asm__("a0") = a;
    register uint32_t r_a1 __asm__("a1") = b;
    register uint32_t r_a2 __asm__("a2") = c;

    __asm__ volatile("ecall" : "+r"(r_a0) : "r"(r_id), "r"(r_a1), "r"(r_a2) : "memory");
    return (int32_t)r_a0;
}

#elif defined(__arm__) || defined(__thumb__)

// The same call under other letters: the number in r7 and the arguments in r0
// to r2, which is where Linux's ARM EABI has always put them. The answer comes
// back in r0 because the core pops the stacked r0 the handler wrote into.
//
// r7 rather than r12 because r12 is the intra-procedure scratch register and
// belongs to the compiler and the linker's veneers. r7 is the frame pointer
// only when there is one, and modules are built at -O2 where there is not --
// a module built at -O0 would fail to compile here rather than misbehave,
// which is the right way round.
static inline int32_t ubiqos_syscall(uint32_t id, uint32_t a, uint32_t b, uint32_t c)
{
    register uint32_t r_id __asm__("r7") = id;
    register uint32_t r_a0 __asm__("r0") = a;
    register uint32_t r_a1 __asm__("r1") = b;
    register uint32_t r_a2 __asm__("r2") = c;

    __asm__ volatile("svc 0" : "+r"(r_a0) : "r"(r_id), "r"(r_a1), "r"(r_a2) : "memory");
    return (int32_t)r_a0;
}

#else
#error "UbiqOS does not know how to make a system call on this machine"
#endif

static inline int32_t ubiqos_open_flags(const char *name, uint32_t flags)
{
    return ubiqos_syscall(SYS_OPEN, (uint32_t)(uintptr_t)name, flags, 0);
}

// Opening for reading, which is what this always meant.
static inline int32_t ubiqos_open(const char *device)
{
    return ubiqos_open_flags(device, UBIQOS_O_RDONLY);
}

// Writes take what the device can hold and report how much that was, as write
// does everywhere. The kernel blocks rather than returning zero, so this loop
// waits rather than spins.
static inline int32_t ubiqos_write(int32_t path, const void *buf, uint32_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    uint32_t done = 0;
    while (done < len) {
        int32_t n = ubiqos_syscall(SYS_WRITE, (uint32_t)path, (uint32_t)(uintptr_t)(p + done), len - done);
        if (n < 0)
            return n;
        done += (uint32_t)n;
    }
    return (int32_t)done;
}

// Reads block. A process waiting for input is taken off the run queue until the
// device has something, so waiting costs nothing rather than costing every
// quantum the scheduler will give it. Zero still comes back from a device that
// cannot say whether it has anything -- the send-only UART, for instance --
// because blocking on one of those would never end.
// The standard paths, the same convention as OS-9 and Unix. The kernel sets
// them up for the first process and every child inherits them, so a utility
// neither opens nor closes anything: it reads path 0 and writes path 1.
#define UBIQOS_STDIN  0
#define UBIQOS_STDOUT 1
#define UBIQOS_STDERR 2

// Inherited output if there is any, otherwise a console of our own. The
// fallback is only needed for a module started without a parent.
static inline int32_t ubiqos_console(void)
{
    if (ubiqos_write(UBIQOS_STDOUT, "", 0) >= 0)
        return UBIQOS_STDOUT;
    // Under /dev, and only there. Bare device names stopped reaching the device
    // table when devices were confined to /dev, and this fallback had gone on
    // asking for them by bare name ever since -- so it could not have opened
    // anything. Nothing noticed, because it is only reached by a module started
    // without a parent, and everything here has one.
    int32_t p = ubiqos_open("/dev/usb");
    if (p < 0)
        p = ubiqos_open("/dev/term");
    return p;
}

// A pulse: small enough to copy, so it needs no reply and never blocks.
//
// This is the other half of the pair, and the two are for different things. A
// send blocks so the receiver may read the sender's own memory without copying
// it -- that blocking is what keeps the pointer valid, and fifteen kernel paths
// depend on it. A pulse carries no pointer, so there is nothing to keep alive:
// the type and the value are copied into the kernel and the sender walks away.
// QNX makes the same distinction and calls it the same thing.
//
// It may be refused, which a message may not: -1 means the process is not there
// or the kernel's ring is full. That is the honest consequence of not blocking.
// A receiver tells the two apart by what ubiqos_receive returns -- a pid for a
// message, which must be replied to, and 0 for a pulse, which must not.
static inline int32_t ubiqos_pulse(int32_t pid, uint32_t type, uint32_t value)
{
    return ubiqos_syscall(SYS_PULSE, (uint32_t)pid, type, value);
}

// Ask to be told when a descriptor has something, instead of asking it over and
// over. The answer arrives as a pulse whose value is the descriptor, so a
// program watching several knows which one woke. QNX calls this ionotify and
// delivers it the same way.
//
// One shot: it fires once and disarms. A device that stays readable would
// otherwise bury its watcher in pulses, and asking again is also the moment a
// program has finished with the last one. Type 0 cancels.
//
// What it is for: waiting on more than one thing. ubiqos_read blocks on one
// descriptor and ubiqos_receive_tmo blocks on messages and a clock, and before
// this there was no way to wait for whichever came first. Arm the descriptor
// and then wait in receive, and a keystroke, a reply and a deadline all arrive
// at the same place.
static inline int32_t ubiqos_arm(int32_t path, uint32_t type)
{
    return ubiqos_syscall(SYS_ARM, (uint32_t)path, type, 0);
}

// Drop every watch at once, and every notification a watch has already sent
// that is still waiting. Returns how many of both there were. For the pattern arming
// exists for: several sources armed, and only whichever speaks first matters.
// The others stay armed otherwise, and each fires one stray pulse into a
// receive that is no longer expecting it -- one each, since a watch is one
// shot, but arriving at whatever the program is doing by then.
//
// The pending ones matter as much as the watches. Several descriptors readable
// in the same millisecond all fire in the same sweep, before the program has
// run at all, so by the time it has its first pulse the others are already sent
// and disarming the watches alone would change nothing.
//
// The eight slots are the system's, not this process's, so letting go of the
// ones you have stopped caring about is a courtesy to everything else running.
static inline int32_t ubiqos_disarm_all(void)
{
    return ubiqos_syscall(SYS_DISARM, 0, 0, 0);
}

// Send and block until the receiver replies. The return value is the reply's
// status, so a failed write comes back as a negative number just as it would
// from a system call.
static inline int32_t ubiqos_send(int32_t pid, const ubiqos_msg_t *m)
{
    return ubiqos_syscall(SYS_SEND, (uint32_t)pid, (uint32_t)(uintptr_t)m, 0);
}

// Wait for a message. Returns the sender's pid; the message is copied out.
static inline int32_t ubiqos_receive(ubiqos_msg_t *out)
{
    return ubiqos_syscall(SYS_RECEIVE, (uint32_t)(uintptr_t)out, 0, 0);
}

// A tick is a millisecond, the same unit ubiqos_sleep takes.
#define UBIQOS_TIMEOUT_FOREVER 0xffffffffu
// Distinct from a sender's pid, which is never negative, and from the -2 that
// means a sender is still waiting to be answered.
#define UBIQOS_RECV_TIMEOUT    (-3)

// The same, but giving up after `ms`. UBIQOS_TIMEOUT_FOREVER is exactly
// ubiqos_receive; zero polls and never blocks. Anything else returns
// UBIQOS_RECV_TIMEOUT when the time runs out with nothing to show.
//
// A server that waits forever cannot notice that the thing it serves has
// stopped answering, and cannot be told to stop either. That is the reason this
// exists -- not speed, but the ability to complain.
static inline int32_t ubiqos_receive_tmo(ubiqos_msg_t *out, uint32_t ms)
{
    return ubiqos_syscall(SYS_RECEIVETMO, (uint32_t)(uintptr_t)out, ms, 0);
}

// Release the sender that is being served. Until this is called its buffer must
// not be touched -- that is the whole guarantee.
static inline int32_t ubiqos_reply(int32_t status)
{
    return ubiqos_syscall(SYS_REPLY, (uint32_t)status, 0, 0);
}

// Answer a particular sender rather than the last one received. A server that
// cannot finish a request at once -- one waiting for the network, say -- puts the
// sender's pid aside, goes on serving others, and answers this one when the
// answer exists. Without it a server has exactly one request in flight, which is
// fine for a disk and useless for a protocol stack.
//
// It refuses a pid that is not blocked waiting on THIS process, so a server
// cannot release somebody else's client.
static inline int32_t ubiqos_reply_to(int32_t pid, int32_t status)
{
    return ubiqos_syscall(SYS_REPLYTO, (uint32_t)pid, (uint32_t)status, 0);
}

// Find a running process by its module name. A client has to be able to name the
// service it wants without anyone having written a pid down.
static inline int32_t ubiqos_pidof(const char *module_name)
{
    return ubiqos_syscall(SYS_PIDOF, (uint32_t)(uintptr_t)module_name, 0, 0);
}

static inline int32_t ubiqos_read(int32_t path, void *buf, uint32_t len)
{
    return ubiqos_syscall(SYS_READ, (uint32_t)path, (uint32_t)(uintptr_t)buf, len);
}

// Start a module by name, with a command line. OS-9's F$Link then F$Fork.
// Hand the SD card to the host as a USB disk, or take it back. Only one side
// may have it: giving it away unmounts /sd here first, and taking it back is
// followed by an ordinary mount.
// 1 gives the card away, 0 takes it back, 2 takes it back from a host that has
// gone without ejecting. Taking it back is refused with -2 while the host still
// has the volume mounted, because doing it then hangs the host.
static inline int32_t ubiqos_usbdisk(uint32_t what)
{
    return ubiqos_syscall(SYS_USBDISK, what, 0, 0);
}

// Start the machine again. The counterpart of ubiqos_bootsel, which hands it to
// the bootloader instead. Neither returns.
static inline void ubiqos_reboot(void)
{
    ubiqos_syscall(SYS_REBOOT, 0, 0, 0);
}

// Nothing is read off the card until something is run from it, so a name that
// is not in the directory is not yet an answer: it may be a file on the card
// that nobody has needed until now. Ask for it once, and try again.
//
// The retry lives here rather than in the kernel because loading is a
// filesystem call and SYS_EXEC is not. A trap runs with interrupts off, so it
// cannot read a card itself; it would have to send to the filesystem server and
// block, and a syscall that blocks in the middle has to be able to resume where
// it stopped. Two calls from out here need none of that machinery, and every
// caller gets the behaviour by calling ubiqos_exec as it always did.
// What SYS_EXEC answers when there is no process. -1 alone means the name was
// not found, which is the one answer worth looking on the card for; the others
// say the program exists and could not be started, and reading the card about
// them would only be slower.
#define UBIQOS_EXEC_NOT_FOUND  (-1)
#define UBIQOS_EXEC_RUNNING    (-2)   // one instance only, and it is running
#define UBIQOS_EXEC_NO_SLOT    (-4)   // the process table is full
#define UBIQOS_EXEC_NO_MEMORY  (-5)   // no room for its memory, or for its copy
#define UBIQOS_EXEC_STATIC     (-6)   // a node: only its init starts programs

static inline int32_t ubiqos_exec(const char *module_name, const char *args)
{
    int32_t pid = ubiqos_syscall(SYS_EXEC, (uint32_t)(uintptr_t)module_name,
                                 (uint32_t)(uintptr_t)args, 0);
    if (pid != UBIQOS_EXEC_NOT_FOUND) return pid;   // started, or refused for a reason

    if (ubiqos_syscall(SYS_LOADMOD, (uint32_t)(uintptr_t)module_name, 0, 0) != 0)
        return -1;
    // Loaded by path, "/tmp/hello", it is known by the last part of it.
    const char *name = module_name;
    for (const char *c = module_name; *c; c++) if (*c == '/') name = c + 1;
    if (name == module_name)
        return ubiqos_syscall(SYS_EXEC, (uint32_t)(uintptr_t)module_name,
                              (uint32_t)(uintptr_t)args, 0);
    char base[UBIQOS_NAME_LEN];
    uint32_t n = 0;
    while (name[n] && n < UBIQOS_NAME_LEN - 1) { base[n] = name[n]; n++; }
    if (n > 4 && base[n - 4] == '.' && base[n - 3] == 'm' && base[n - 2] == 'o' && base[n - 1] == 'd')
        n -= 4;
    base[n] = 0;
    return ubiqos_syscall(SYS_EXEC, (uint32_t)(uintptr_t)base, (uint32_t)(uintptr_t)args, 0);
}

// A module starts like main: argc in a0, argv in a1, and argv[0] is the
// module's own name. The kernel builds the vector in the process's memory
// before starting it.
//
//     void module_main(int argc, char **argv) { ... }
//
// A module that does not care declares module_main(void) as before.

// Fetch the raw command line. Kept for anyone who would rather parse it
// themselves than go through argv.
static inline int32_t ubiqos_args(char *buf, uint32_t len)
{
    return ubiqos_syscall(SYS_ARGS, (uint32_t)(uintptr_t)buf, len, 0);
}

// --- FILESYSTEM -----------------------------------------------------------
// Read-only for now: the card can be listed and read, not written. Names are
// given as a person types them ("readme.txt"); the kernel pads them into the
// 8.3 form the directory stores.

#define UBIQOS_ATTR_DIRECTORY 0x10

// List one directory. Paths are absolute and slash-separated -- "/docs/notes" --
// and an empty path or "/" is the root. Four things have to cross into the
// kernel, one more than there are argument registers, so they travel as a
// struct like reads and writes already do.
typedef struct {
    const char *path;
    uint32_t index;   // starts at zero
    char *name;       // UBIQOS_DIRNAME_MAX bytes out, NUL terminated
    uint32_t *size;   // out
} ubiqos_fs_dir_t;

// "SH      MOD" -> "sh.mod". The name a directory entry should be shown and
// opened under.
//
// An entry arrives either as FAT's raw eleven characters -- no dot, the
// extension implied by its position -- or as a name that is already a name: a
// long one off the card, or a device's. They are told apart exactly rather than
// by guessing, because a FAT short entry can never contain a dot: the separator
// is not stored. Eleven characters with no dot is the one case that needs
// expanding.
//
// Here rather than in each caller, because there were two copies before this --
// ls and the wasm host's fd_readdir -- and readdir would have been a third. out
// needs UBIQOS_DIRNAME_MAX bytes.
static inline void ubiqos_pretty_name(const char *raw, char *out)
{
    // Two short entries do have a dot: a subdirectory's own "." and "..", padded
    // to eleven like the rest. They came out with their spaces on, so nothing
    // that compares with "." knew them, and a recursive copy took them for two
    // more directories.
    if (raw[0] == '.') {
        const uint32_t dots = raw[1] == '.' ? 2 : 1;
        uint32_t i = dots;
        while (raw[i] == ' ') i++;
        if (i == 11 && !raw[i]) {
            for (i = 0; i < dots; i++) out[i] = '.';
            out[i] = 0;
            return;
        }
    }

    uint32_t len = 0;
    bool dotted = false;
    while (raw[len]) { if (raw[len] == '.') dotted = true; len++; }
    if (len != 11 || dotted) {
        uint32_t i = 0;
        for (; raw[i]; i++) out[i] = raw[i];
        out[i] = 0;
        return;
    }

    int n = 0;
    for (int i = 0; i < 8 && raw[i] != ' '; i++) {
        char c = raw[i];
        out[n++] = (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
    }
    if (raw[8] != ' ') {
        out[n++] = '.';
        for (int i = 8; i < 11 && raw[i] != ' '; i++) {
            char c = raw[i];
            out[n++] = (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
        }
    }
    out[n] = 0;
}

static inline int32_t ubiqos_fs_dir_at(const char *path, uint32_t index, char *name_out, uint32_t *size_out)
{
    ubiqos_fs_dir_t d;
    d.path = path;
    d.index = index;
    d.name = name_out;
    d.size = size_out;
    return ubiqos_syscall(SYS_FSDIR, (uint32_t)(uintptr_t)&d, 0, 0);
}

// The root, for callers that have no path to give.
static inline int32_t ubiqos_fs_dir(uint32_t index, char *name_out, uint32_t *size_out)
{
    return ubiqos_fs_dir_at("", index, name_out, size_out);
}

// Change the calling process's current directory. Children inherit it; a
// process changing its own does not affect the one that started it, which is
// why cd has to be built into the shell rather than be a module.
static inline int32_t ubiqos_chdir(const char *path)
{
    return ubiqos_syscall(SYS_CHDIR, (uint32_t)(uintptr_t)path, 0, 0);
}

static inline int32_t ubiqos_getcwd(char *buf, uint32_t len)
{
    return ubiqos_syscall(SYS_GETCWD, (uint32_t)(uintptr_t)buf, len, 0);
}

static inline int32_t ubiqos_rmdir(const char *path)
{
    return ubiqos_syscall(SYS_RMDIR, (uint32_t)(uintptr_t)path, 0, 0);
}

// Take the card again from the beginning. Mounting happens once at startup, so
// a card put in or swapped while the board is running needs this.
// Ask the ESP32-C6 what firmware it is running. A probe interface rather than a
// lasting one: when the driver can do more than one thing it becomes a device
// with a name, like the keyboard and the screen, and this goes away.
static inline int32_t ubiqos_wifi_version(char *buf, uint32_t len)
{
    return ubiqos_syscall(SYS_WIFIVER, (uint32_t)(uintptr_t)buf, len, 0);
}

// Look for networks, then read what was found. Neither needs a name or a
// password: a scan is what the chip hears, not what it joins.
static inline int32_t ubiqos_wifi_look(void)
{
    return ubiqos_syscall(SYS_WIFISCAN, (uint32_t)-1, 0, 0);
}

// Join a network. The buffer holds the name and the secret as two
// NUL-terminated strings back to back -- one allocation, one thing for the
// caller to wipe afterwards.
// The address the network handed out, if any. Associating is not the same as
// being on a network; this is the difference.
static inline int32_t ubiqos_wifi_address(char *buf, uint32_t len)
{
    return ubiqos_syscall(SYS_WIFIADDR, (uint32_t)(uintptr_t)buf, len, 0);
}

// Reset the coprocessor. The one recovery that does not depend on the protocol
// being in a state fit to ask anything -- and it disconnects the machine, so it
// is something a person asks for rather than something a driver does quietly.
// How the command channel to the coprocessor has been behaving. Four numbers:
// commands sent, replies that had to be resynchronised, commands retried,
// commands that failed anyway.
//
// The middle two are the interesting ones. This driver's whole failure mode was
// a channel that went one step out of step and stayed there, and from outside
// that looks exactly like a chip that has stopped working. A count separates
// them.
static inline int32_t ubiqos_wifi_stats(uint32_t *eight)
{
    return ubiqos_syscall(SYS_WIFISTATS, (uint32_t)(uintptr_t)eight, 0, 0);
}

// How the character generator is keeping up. underruns is the only one that
// decides anything: it counts scanlines the display reached before they were
// built, so a picture that looks right and a picture that IS right are the same
// thing only while this stays at zero. -1 means this build has a framebuffer
// and there is nothing to keep up with.
// The USB network device: whether lwIP is up, what has crossed the link, and
// the address AutoIP settled on. It went out with the vector graphics by
// accident, having been written next to them.
static inline int32_t ubiqos_netdev_stats(uint32_t *six)
{
    return ubiqos_syscall(SYS_NETDEV, (uint32_t)(uintptr_t)six, 0, 0);
}

// Hands the kernel a scene, or clears it with a count of zero and the character
// generator takes the screen back. The list and everything it points at must
// stay put and stay valid until it is replaced: the interrupt reads them.
static inline int32_t ubiqos_video_scene(const ubiqos_draw_item_t *items, uint32_t count)
{
    return ubiqos_syscall(SYS_VIDSTAT, (uint32_t)(uintptr_t)items, 4, count);
}

// The panel's brightness, 0 to 100, and what it was set to comes back. Full
// brightness is not always kindness: it lights a room at night and shuts out
// eyes that cannot take it.
static inline int32_t ubiqos_video_brightness(uint32_t percent)
{
    return ubiqos_syscall(SYS_VIDSTAT, 0, 5, percent);
}

static inline int32_t ubiqos_video_stats(uint32_t *sixteen)
{
    return ubiqos_syscall(SYS_VIDSTAT, (uint32_t)(uintptr_t)sixteen, 0, 0);
}

// The first 64 bytes the display plays for one scanline, live out of the buffer
// the DMA reads. Sixty-four bytes is eight character cells.
static inline int32_t ubiqos_video_peek(uint32_t line, uint8_t *buf64)
{
    return ubiqos_syscall(SYS_VIDSTAT, (uint32_t)(uintptr_t)buf64, 1, line);
}

// One scanline of the screen exactly as it is shown, RGB565: the display's
// whole width, 800 halfwords on the 4.3B, into buf. Returns the width, or -1 on
// a display that cannot say. What `screenshot` is made of.
static inline int32_t ubiqos_video_capture(uint32_t line, uint16_t *buf)
{
    return ubiqos_syscall(SYS_VIDSTAT, (uint32_t)(uintptr_t)buf, 6, line);
}

// The bytes that entered the console ring, as records of
// {0xfe, pid, length, bytes...} -- one per call, because a call is the unit
// that cannot be interleaved and anything larger can. Returns how many bytes
// were copied; zero is the end. Works in a framebuffer build too.
static inline int32_t ubiqos_console_trace(uint32_t offset, uint8_t *buf64)
{
    return ubiqos_syscall(SYS_VIDSTAT, (uint32_t)(uintptr_t)buf64, 3, offset);
}

// One screen row of the console as characters, 80 of them. This is what the
// console wrote, not what the generator built out of it.
static inline int32_t ubiqos_console_peek_row(uint32_t row, uint8_t *buf80)
{
    return ubiqos_syscall(SYS_VIDSTAT, (uint32_t)(uintptr_t)buf80, 2, row);
}

// The HDMI picture as pixels, for a program to draw on. Only a build whose
// picture IS pixels has one to give -- UBIQOS_VIDEO=psram or framebuffer --
// and only one process holds it at a time.
//
// While a process holds it the console draws nothing on the monitor (what is
// written to it there is lost; the USB console is not affected), and pixel
// (0, 0) is the top left corner. It goes back when the holder gives it back
// or ends, however it ends, and the console then starts on a clear screen.
//
// RGB332, a byte a pixel: red in bits 7-5, green in 4-2, blue in 1-0.
// In the PSRAM build the pixels are written past the cache, so a word store
// costs what a byte store does: write words where you can.
//
// Sixteen words, not five: a kernel from before this call answers an unknown
// kind with sixteen words of video statistics, and returns 0 -- which is why
// success is 1 and anything else is no.
#define UBIQOS_FB_RGB332 1u
typedef struct {
    uint8_t *pixels;        // row y starts at pixels + y * stride
    uint32_t width, height, stride;
    uint32_t format;        // UBIQOS_FB_RGB332
    uint32_t reserved[11];
} ubiqos_framebuffer_t;

static inline bool ubiqos_video_take_framebuffer(ubiqos_framebuffer_t *fb)
{
    return ubiqos_syscall(SYS_VIDSTAT, (uint32_t)(uintptr_t)fb, 7, 1) == 1
        && fb->format == UBIQOS_FB_RGB332;
}

static inline void ubiqos_video_give_framebuffer(void)
{
    ubiqos_syscall(SYS_VIDSTAT, 0, 7, 0);
}

static inline int32_t ubiqos_wifi_reset(void)
{
    return ubiqos_syscall(SYS_WIFIRESET, 0, 0, 0);
}

// Null joins the network named in /sd/config.txt with the password kept there,
// which is how a caller uses a password it is not allowed to read.
static inline int32_t ubiqos_wifi_join(const char *ssid_then_pass)
{
    return ubiqos_syscall(SYS_WIFIJOIN, (uint32_t)(uintptr_t)ssid_then_pass, 0, 0);
}

// The hostname or the SSID into buf; the length, or -1. For the password the
// buffer is not touched and the answer is 1 or 0 -- there is one, or there is
// not.
static inline int32_t ubiqos_config_get(uint32_t what, char *buf, uint32_t len)
{
    return ubiqos_syscall(SYS_CONFIG, what, (uint32_t)(uintptr_t)buf, len);
}

// Keep a setting in flash, or forget it with an empty value. See UBIQOS_CFG_SET.
static inline int32_t ubiqos_config_set(const char *key, const char *value)
{
    ubiqos_cfgreq_t r;
    uint32_t i = 0;
    for (; key[i] && i < sizeof r.key - 1; i++) r.key[i] = key[i];
    r.key[i] = 0;
    if (key[i]) return UBIQOS_CFG_ENOKEY;
    for (i = 0; value && value[i] && i < sizeof r.value - 1; i++) r.value[i] = value[i];
    r.value[i] = 0;
    if (value && value[i]) return UBIQOS_CFG_EVALUE;
    return ubiqos_syscall(SYS_CONFIG, UBIQOS_CFG_SET, (uint32_t)(uintptr_t)&r, 0);
}

static inline int32_t ubiqos_wifi_network(int32_t index, char *ssid, uint32_t len)
{
    return ubiqos_syscall(SYS_WIFISCAN, (uint32_t)index, (uint32_t)(uintptr_t)ssid, len);
}

// The buffer and its length travel together because a syscall has three
// arguments and this wants four. Everything below is one line over it.
typedef struct { uint8_t *buf; uint32_t len; } ubiqos_sockbuf_t;

// The family is ubiqos_sock_*, all five of it: ubiqos_send and ubiqos_receive
// are the message passing and were here first, and a socket send that was
// called ubiqos_send would be two different things one letter apart.
//
// Listen on a port. The answer is a socket to hand to the calls below, or -1 --
// which on a machine that is not on a network is what always comes back.
static inline int32_t ubiqos_sock_listen(uint16_t port)
{
    return ubiqos_syscall(SYS_WIFISOCK, UBIQOS_SOCK_LISTEN, port, 0);
}

// The same, on a named stack. ubiqos_sock_listen is this with UBIQOS_NET_NINA,
// and stays that way so that everything written before there was a choice goes
// on meaning what it meant.
static inline int32_t ubiqos_sock_listen_on(uint32_t stack, uint16_t port)
{
    return ubiqos_syscall(SYS_WIFISOCK, UBIQOS_SOCK_LISTEN_ON,
                          (stack << 16) | port, 0);
}

// The other direction: a socket this machine opens, rather than one somebody
// opened to it. Everything before this answered connections; a client needs to
// start them, and nothing could.
//
// It does not wait, like the rest of this family. The socket comes back at once
// and ubiqos_sock_state says how far it has got:
//
//   UBIQOS_TCP_SYN_SENT     still resolving the name, or the handshake is out
//   UBIQOS_TCP_ESTABLISHED  send and recv will work
//   UBIQOS_TCP_CLOSED       it failed -- the socket is still yours to close
//
// The name is resolved inside the stack rather than here, because the resolver
// belongs to it. A dotted address costs no lookup at all.
static inline int32_t ubiqos_sock_connect(uint32_t stack, const char *host, uint16_t port)
{
    uint32_t n = 0;
    while (host[n]) n++;
    ubiqos_sockbuf_t b = { (uint8_t *)(uintptr_t)host, n };
    return ubiqos_syscall(SYS_WIFISOCK, UBIQOS_SOCK_CONNECT,
                          (stack << 16) | port, (uint32_t)(uintptr_t)&b);
}

// Somebody's socket, or -1 for nobody yet. It does not wait: a server that
// wants to wait sleeps between asks, and one that has other work does it.
static inline int32_t ubiqos_sock_accept(int32_t server_sock)
{
    return ubiqos_syscall(SYS_WIFISOCK, UBIQOS_SOCK_ACCEPT, (uint32_t)server_sock, 0);
}

// Zero means nothing has arrived yet, not that the client has gone.
static inline int32_t ubiqos_sock_recv(int32_t sock, uint8_t *buf, uint32_t len)
{
    ubiqos_sockbuf_t b = { buf, len };
    return ubiqos_syscall(SYS_WIFISOCK, UBIQOS_SOCK_RECV, (uint32_t)sock,
                          (uint32_t)(uintptr_t)&b);
}

// Start a ping and then ask how it went. Two calls because the stack cannot
// wait and this caller can. The host may be a dotted address or a name; a name
// ending in .local is asked for by multicast.
// Ask the network what it has. The service is a full name -- "_http._tcp.local"
// -- and "_services._dns-sd._udp.local" is the one that lists the service types
// themselves, which is where a browse with nothing in mind starts.
static inline int32_t ubiqos_browse(const char *service)
{
    uint32_t n = 0;
    while (service[n]) n++;
    ubiqos_sockbuf_t b = { (uint8_t *)(uintptr_t)service, n };
    return ubiqos_syscall(SYS_WIFISOCK, UBIQOS_SOCK_BROWSE,
                          (uint32_t)UBIQOS_SOCK_MAKE(UBIQOS_NET_LWIP, 0),
                          (uint32_t)(uintptr_t)&b);
}

// -1 while the question is still out, 1 once it has run its course.
static inline int32_t ubiqos_browse_done(void)
{
    ubiqos_sockbuf_t b = { 0, 0 };
    return ubiqos_syscall(SYS_WIFISOCK, UBIQOS_SOCK_FOUND,
                          (uint32_t)UBIQOS_SOCK_MAKE(UBIQOS_NET_LWIP, 0xff),
                          (uint32_t)(uintptr_t)&b);
}

// The nth answer, or zero when there is no nth.
static inline int32_t ubiqos_browse_name(uint32_t i, char *out, uint32_t cap)
{
    ubiqos_sockbuf_t b = { (uint8_t *)out, cap };
    return ubiqos_syscall(SYS_WIFISOCK, UBIQOS_SOCK_FOUND,
                          (uint32_t)UBIQOS_SOCK_MAKE(UBIQOS_NET_LWIP, i),
                          (uint32_t)(uintptr_t)&b);
}

static inline int32_t ubiqos_ping(const char *host)
{
    uint32_t n = 0;
    while (host[n]) n++;
    ubiqos_sockbuf_t b = { (uint8_t *)(uintptr_t)host, n + 1 };
    // The stack is named in the socket number's high byte everywhere else;
    // ping has no socket, so it is named here instead.
    return ubiqos_syscall(SYS_WIFISOCK, UBIQOS_SOCK_PING,
                          (uint32_t)UBIQOS_SOCK_MAKE(UBIQOS_NET_LWIP, 0),
                          (uint32_t)(uintptr_t)&b);
}

static inline int32_t ubiqos_ping_state(uint32_t out[3])
{
    ubiqos_sockbuf_t b = { (uint8_t *)out, 3 * sizeof(uint32_t) };
    return ubiqos_syscall(SYS_WIFISOCK, UBIQOS_SOCK_PINGST,
                          (uint32_t)UBIQOS_SOCK_MAKE(UBIQOS_NET_LWIP, 0),
                          (uint32_t)(uintptr_t)&b);
}

// Say by mDNS what a listening socket serves -- "_ssh._tcp" -- so that it is seen
// in what lists a network's services, under the board's own name and on every
// interface that has one. It is taken back when the socket closes, or the program
// that had it ends. One socket may be several things; -1 is too many, or somebody
// is saying it already, and is no reason not to serve.
static inline int32_t ubiqos_sock_announce(int32_t sock, const char *service)
{
    uint32_t n = 0;
    while (service[n]) n++;
    ubiqos_sockbuf_t b = { (uint8_t *)(uintptr_t)service, n };
    return ubiqos_syscall(SYS_WIFISOCK, UBIQOS_SOCK_ANNOUNCE, (uint32_t)sock,
                          (uint32_t)(uintptr_t)&b);
}

// The address at the other end of an accepted socket, in host order. 0 and a
// return of -1 mean the socket is not one, or has no peer.
static inline int32_t ubiqos_sock_peer(int32_t sock, uint32_t *out)
{
    ubiqos_sockbuf_t b = { (uint8_t *)out, sizeof(uint32_t) };
    return ubiqos_syscall(SYS_WIFISOCK, UBIQOS_SOCK_PEER, (uint32_t)sock,
                          (uint32_t)(uintptr_t)&b);
}

// --- DATAGRAMS ---------------------------------------------------------------
//
// A UDP socket on a stack, on a local port of your choosing or -- with 0 -- one
// the stack picks. It takes datagrams from IPv4 and IPv6 alike. Closed with
// ubiqos_sock_close like any other socket, and closed for you if the program
// ends without.
static inline int32_t ubiqos_udp_open(uint32_t stack, uint16_t port)
{
    return ubiqos_syscall(SYS_WIFISOCK, UBIQOS_SOCK_UDP, (stack << 16) | port, 0);
}

// One datagram to `to`. The answer is the bytes sent, 0 if the stack had no
// room this instant -- ask again -- or -1 if it never will: no route, no such
// socket, or more than one datagram can carry.
static inline int32_t ubiqos_udp_sendto(int32_t sock, const ubiqos_sockaddr_t *to,
                                        const void *data, uint32_t len)
{
    ubiqos_dgram_t d = { *to, (uint8_t *)(uintptr_t)data, len };
    ubiqos_sockbuf_t b = { (uint8_t *)&d, sizeof d };
    return ubiqos_syscall(SYS_WIFISOCK, UBIQOS_SOCK_SENDTO, (uint32_t)sock,
                          (uint32_t)(uintptr_t)&b);
}

// The oldest datagram waiting, and who sent it. Zero means none has arrived;
// it does not wait, like everything in this family. A datagram can be empty,
// which also reads as 0 -- `from` then has a port in it, and a waiting socket
// never touches `from`.
static inline int32_t ubiqos_udp_recvfrom(int32_t sock, ubiqos_sockaddr_t *from,
                                          void *data, uint32_t room)
{
    ubiqos_dgram_t d;
    d.addr.port = 0;
    d.data = (uint8_t *)data;
    d.len = room;
    ubiqos_sockbuf_t b = { (uint8_t *)&d, sizeof d };
    int32_t n = ubiqos_syscall(SYS_WIFISOCK, UBIQOS_SOCK_RECVFROM, (uint32_t)sock,
                               (uint32_t)(uintptr_t)&b);
    if (n >= 0 && from) *from = d.addr;
    return n;
}

// A name, or an address written out -- "192.168.7.2", "fe80::1%cable" -- as an
// address to send to, with `port` in it. 0 when `out` is filled in; 1 while
// the stack is asking DNS, so ask again in a while; -1 if there is no such
// name. Names are looked up as IPv4 only. A link-local IPv6 address needs
// %cable or %wifi after it to say which link; the board has two.
static inline int32_t ubiqos_net_addr(uint32_t stack, const char *name, uint16_t port,
                                      ubiqos_sockaddr_t *out)
{
    uint32_t n = 0;
    while (name[n]) n++;
    ubiqos_dgram_t d;
    d.data = (uint8_t *)(uintptr_t)name;
    d.len = n;
    ubiqos_sockbuf_t b = { (uint8_t *)&d, sizeof d };
    int32_t rc = ubiqos_syscall(SYS_WIFISOCK, UBIQOS_SOCK_ADDR, stack << 16,
                                (uint32_t)(uintptr_t)&b);
    if (rc == 0) { *out = d.addr; out->port = port; }
    return rc;
}

static inline int32_t ubiqos_sock_send(int32_t sock, const uint8_t *buf, uint32_t len)
{
    ubiqos_sockbuf_t b = { (uint8_t *)buf, len };
    return ubiqos_syscall(SYS_WIFISOCK, UBIQOS_SOCK_SEND, (uint32_t)sock,
                          (uint32_t)(uintptr_t)&b);
}

static inline int32_t ubiqos_sock_close(int32_t sock)
{
    return ubiqos_syscall(SYS_WIFISOCK, UBIQOS_SOCK_CLOSE, (uint32_t)sock, 0);
}

// What the chip believes, what this side believes, and which port. Asked one at
// a time by the sockstat command; nothing else needs them.
static inline int32_t ubiqos_sock_state(int32_t sock)
{
    return ubiqos_syscall(SYS_WIFISOCK, UBIQOS_SOCK_STATE, (uint32_t)sock, 0);
}

static inline int32_t ubiqos_sock_owner(int32_t sock)
{
    return ubiqos_syscall(SYS_WIFISOCK, UBIQOS_SOCK_OWNER, (uint32_t)sock, 0);
}

static inline int32_t ubiqos_sock_port(int32_t sock)
{
    return ubiqos_syscall(SYS_WIFISOCK, UBIQOS_SOCK_PORT, (uint32_t)sock, 0);
}

static inline const char *ubiqos_tcp_state_name(uint32_t s)
{
    static const char *const names[11] = {
        "closed", "listen", "syn-sent", "syn-rcvd", "established",
        "fin-wait-1", "fin-wait-2", "close-wait", "closing", "last-ack",
        "time-wait" };
    return s < 11 ? names[s] : "?";
}

// Which bus to ask the card for. The order is the card's rule and not ours: it
// latches into SPI the moment it is addressed that way and stays there until
// the power is cut. So SDIO has to be the first thing asked after power-up, or
// it cannot be had at all -- which is why nothing touches the card at startup
// any more, and why this is a choice the user makes rather than one we guess.
#define UBIQOS_MOUNT_SPI  0u
#define UBIQOS_MOUNT_SDIO 1u

// Ask which bus the card came up on without touching it. Asking used to mean
// mounting, and since a bare mount defaulted to SPI, the question itself pulled
// a four-bit card down to one bit -- a state that then costs a power cycle to
// undo. A query has to be a query.
#define UBIQOS_MOUNT_QUERY 2u

// Returns 0 on success. -2 says the host has the card over USB. For
// UBIQOS_MOUNT_QUERY the answer is the bus itself, UBIQOS_MOUNT_SPI or
// UBIQOS_MOUNT_SDIO, and -1 means no card is mounted.
static inline int32_t ubiqos_mount(uint32_t bus)
{
    return ubiqos_syscall(SYS_MOUNT, bus, 0, 0);
}

// Set the console font. The grid reported back is the one that font gives.
static inline int32_t ubiqos_console_font(int32_t index, ubiqos_confont_t *out)
{
    return ubiqos_syscall(SYS_CONFONT, (uint32_t)index, (uint32_t)(uintptr_t)out, 0);
}

// The same question without the answer taking effect. Pass -1 for whichever font
// is current, or an index to find out what that one would give.
static inline int32_t ubiqos_console_font_info(int32_t index, ubiqos_confont_t *out)
{
    return ubiqos_syscall(SYS_CONFONT, (uint32_t)index, (uint32_t)(uintptr_t)out, 1);
}

// Is this byte part of an escape sequence rather than something typed?
//
// A program that reads keystrokes one at a time and keeps every printable one
// -- a password prompt, a pager waiting for a key -- takes the tail of an
// escape sequence as typing: an arrow key becomes "[A", and a terminal's
// report of its size becomes "[8;40;130t". In a password that is a password
// nobody can type again. sshd now sends such a report whenever the window at
// the other end is resized, so this is no longer only a matter of stray keys.
//
// Feed it every byte; true means "not typed, drop it". ESC [ ... runs to a
// final byte from @ to ~, ESC O takes one more (the SS3 keys), and ESC with
// anything else takes that one.
typedef struct { uint8_t state; } ubiqos_esc_t;

static inline bool ubiqos_esc_skip(ubiqos_esc_t *e, uint8_t ch)
{
    switch (e->state) {
    case 0:
        if (ch != 0x1b) return false;
        e->state = 1;
        return true;
    case 1:
        e->state = (ch == '[') ? 2 : (ch == 'O') ? 3 : 0;
        return true;
    case 2:
        if (ch >= 0x40 && ch <= 0x7e) e->state = 0;
        return true;
    default:
        e->state = 0;
        return true;
    }
}

// Is there anything to read? ubiqos_read blocks when there is not -- the caller
// is put on WAIT_READ and its ecall re-executed when a byte turns up -- which is
// what you want in a loop that has nothing else to do, and exactly what you do
// not want in one that is waiting for an answer that may never come. Ask first
// and a program can give up.
static inline int32_t ubiqos_readable(int32_t path)
{
    return ubiqos_syscall(SYS_READABLE, (uint32_t)path, 0, 0);
}

// Is there room to write without waiting?
static inline int32_t ubiqos_writable(int32_t path)
{
    return ubiqos_syscall(SYS_READABLE, (uint32_t)path, 1, 0);
}

// As much of it as fits NOW, and never a wait: 0 when there is no room.
//
// ubiqos_write loops until everything is written, and a full pipe blocks the
// writer until somebody reads. That is right for a program writing its own
// output and fatal for one that sits BETWEEN two others: sshd writing a key
// into a busy shell's input stopped, stopped reading its socket and stopped
// draining the shell's output -- which the shell was waiting on. Each waited
// for the other, and the network ran out of buffers behind them.
static inline int32_t ubiqos_write_some(int32_t path, const void *buf, uint32_t len)
{
    if (!len || ubiqos_writable(path) <= 0) return 0;
    return ubiqos_syscall(SYS_WRITE, (uint32_t)path, (uint32_t)(uintptr_t)buf, len);
}

// End another process. Refused for the kernel's own service threads, which the
// machine needs and nobody chose to start.
//
// A process blocked on a server does not go away at once: the server is holding
// a pointer into its memory, so it stops running immediately and is taken apart
// when the reply comes. It shows as "zomb" in ps until then.
// Ask a process to end. One that called ubiqos_catch_intr is told and given
// half a second to go on its own -- the same treatment Ctrl-C gives, and the
// only way a background process can stop cleanly, since it is nobody's
// foreground and the key cannot reach it. Everything else ends at once.
static inline int32_t ubiqos_kill(int32_t pid)
{
    return ubiqos_syscall(SYS_KILL, (uint32_t)pid, 0, 0);
}

// End it now, asking nothing. What -9 has always meant.
static inline int32_t ubiqos_kill_now(int32_t pid)
{
    return ubiqos_syscall(SYS_KILL, (uint32_t)pid, 1, 0);
}

// Say which process the interrupt key on this path's terminal should end, and
// pass 0 when it has finished. A shell does this around a command it waits for.
//
// It has to be said rather than worked out. Ctrl-C is caught where the byte
// arrives -- the process it is meant for is usually blocked and reading nothing
// -- and at that moment the kernel has no way of telling which of several
// processes the person typing had in mind. The shell knows: it started it.
// Ctrl-C, from a program that relays a terminal -- sshd, netcon. The kernel
// ends whatever the shell at the other end of the pipe pair has in front and
// answers 1; the key is then consumed. 0 means nothing was in front, or the
// program in front took Ctrl-C for itself, and the byte should be passed on as
// ordinary input. It is the decision a console driver makes about the same key.
static inline int32_t ubiqos_interrupt(int32_t path)
{
    return ubiqos_syscall(SYS_INTERRUPT, (uint32_t)path, 0, 0);
}

// The client has gone: end every process on the other side of this pipe pair
// -- the shell and whatever it started. Answers how many were ended. A server
// that only killed the shell left the shell's children running, each holding
// the pair, for good.
static inline int32_t ubiqos_hangup(int32_t path)
{
    return ubiqos_syscall(SYS_INTERRUPT, (uint32_t)path, 1, 0);
}

static inline int32_t ubiqos_foreground(int32_t path, int32_t pid)
{
    return ubiqos_syscall(SYS_FOREGRND, (uint32_t)path, (uint32_t)pid, 0);
}

static inline int32_t ubiqos_mkdir(const char *path)
{
    return ubiqos_syscall(SYS_MKDIR, (uint32_t)(uintptr_t)path, 0, 0);
}

// Four arguments do not fit in a0-a2, so the request travels as a struct. Reads
// and writes take the same one -- they differ in direction, not in shape -- and
// it leaves room to grow without disturbing the calling convention.
typedef struct {
    const char *name;
    uint32_t offset;
    uint8_t *buf;
    uint32_t len;
} ubiqos_fs_io_t;

// Reading or writing through a descriptor, where the position is the
// descriptor's and not the caller's. The struct is filled in by the kernel, not
// by the module: ubiqos_read and ubiqos_write take a descriptor and know
// nothing of messages, and it is the system call that discovers the descriptor
// is a file and turns the request into one.
typedef struct {
    int32_t  fd;
    uint8_t *buf;
    uint32_t len;
    uint32_t write;                 // non-zero to write
} ubiqos_fs_fdio_t;

// Seeking from the end, which is the one seek the trap cannot answer: it needs
// the file's length. The descriptor rather than the name, because the server
// keeps the path the descriptor was opened with, and a process that has since
// done cd must not find its open files moving under it.
typedef struct {
    int32_t fd;
    int32_t offset;
} ubiqos_fs_seek_t;

// Asking about one named file. The size comes back through the pointer because
// the reply carries the attribute byte, and a directory is worth telling from a
// file even when both exist.
typedef struct {
    const char *name;
    uint32_t   *size;
} ubiqos_fs_stat_t;

// Read a slice of a file. Returns bytes read, 0 at end of file, -1 if missing.
static inline int32_t ubiqos_fs_read(const char *name, uint32_t offset, void *buf, uint32_t len)
{
    ubiqos_fs_io_t r = {name, offset, (uint8_t *)buf, len};
    return ubiqos_syscall(SYS_FSREAD, (uint32_t)(uintptr_t)&r, 0, 0);
}

// Write a slice, creating and extending the file as needed. Returns bytes
// written, or -1. There is no truncate: writing over a longer file leaves the
// tail behind, so a utility that replaces a file removes it first.
static inline int32_t ubiqos_fs_write(const char *name, uint32_t offset, const void *buf, uint32_t len)
{
    ubiqos_fs_io_t r = {name, offset, (uint8_t *)(uintptr_t)buf, len};
    return ubiqos_syscall(SYS_FSWRITE, (uint32_t)(uintptr_t)&r, 0, 0);
}

// Delete a file. Returns 0, or -1 if it is missing or is a directory.
// The attribute byte, or -1 when there is no such entry. UBIQOS_ATTR_DIRECTORY
// is the bit worth testing. Size may be null if only existence matters.
static inline int32_t ubiqos_fs_stat(const char *name, uint32_t *size_out)
{
    ubiqos_fs_stat_t r = { name, size_out };
    return ubiqos_syscall(SYS_FSSTAT, (uint32_t)(uintptr_t)&r, 0, 0);
}

// All there is to know of a file, or of the nth in a directory: what ubiqos_fs_stat
// and ubiqos_fs_dir_at say, and when it was last changed. A call of its own, so
// that a program built before there were times goes on meaning what it meant.
#define UBIQOS_FS_ITSELF 0xffffffffu
typedef struct {
    const char *path;
    uint32_t index;    // which in the directory, or UBIQOS_FS_ITSELF for path
    char    *name;     // UBIQOS_DIRNAME_MAX bytes out; may be null for ITSELF
    uint32_t size;     // out
    uint32_t mtime;    // out: seconds since 1970 UTC, 0 when it is not known
    uint32_t local;    // out: the same as a clock on the wall here said it, or 0
} ubiqos_fs_info_t;

// The attribute byte, or -1 for no such file or past the last.
static inline int32_t ubiqos_fs_info(ubiqos_fs_info_t *i)
{
    return ubiqos_syscall(SYS_FSINFO, (uint32_t)(uintptr_t)i, 0, 0);
}

// Say when a file was last changed, which is how a copy keeps its original's
// date. 0 is now. FAT counts in twos, so an odd second becomes the one before.
typedef struct { const char *path; uint32_t utc; } ubiqos_fs_touch_t;

static inline int32_t ubiqos_fs_touch(const char *path, uint32_t utc)
{
    ubiqos_fs_touch_t t = { path, utc };
    return ubiqos_syscall(SYS_FSTOUCH, (uint32_t)(uintptr_t)&t, 0, 0);
}

// Seconds since 1970 as year, month, day, hour, minute and second. Howard
// Hinnant's algorithm: the year begins in March, so that a leap day is its last.
static inline void ubiqos_civil(uint32_t t, uint32_t out[6])
{
    const uint32_t z = t / 86400u + 719468u, era = z / 146097u, doe = z % 146097u;
    const uint32_t yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
    const uint32_t doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
    const uint32_t mp = (5u * doy + 2u) / 153u;
    out[1] = mp < 10 ? mp + 3 : mp - 9;
    out[0] = yoe + era * 400u + (out[1] <= 2);
    out[2] = doy - (153u * mp + 2u) / 5u + 1u;
    out[3] = t / 3600u % 24u;
    out[4] = t / 60u % 60u;
    out[5] = t % 60u;
}

// Both names, because a syscall's arguments are registers and the server needs
// them at the same time. Sent by pointer, which is safe because the sender is
// blocked in send while the server reads it.
typedef struct {
    const char *from;
    const char *to;
} ubiqos_fs_rename_t;

// Rename, and on one volume that is also move. Refused across volumes: the
// filesystems do not share a cluster chain, so it would have to be a copy --
// and a copy that calls itself a move is how a full card loses a file.
static inline int32_t ubiqos_fs_rename(const char *from, const char *to)
{
    ubiqos_fs_rename_t r = { from, to };
    return ubiqos_syscall(SYS_FSRENAME, (uint32_t)(uintptr_t)&r, 0, 0);
}

static inline int32_t ubiqos_fs_remove(const char *name)
{
    return ubiqos_syscall(SYS_FSREMOVE, (uint32_t)(uintptr_t)name, 0, 0);
}

// Wait for a process to exit. Returns at once if it already has, so there is no
// race between starting something and waiting for it.
static inline int32_t ubiqos_wait(int32_t pid)
{
    return ubiqos_syscall(SYS_WAIT, (uint32_t)pid, 0, 0);
}

// Sleep for a length of time. The tick is a millisecond, so that is the unit.
// Zero yields: the process stays runnable but lets the next one go first.
static inline int32_t ubiqos_sleep(uint32_t ms)
{
    return ubiqos_syscall(SYS_SLEEP, ms, 0, 0);
}

// Thirty-two levels. 0 belongs to the idle process and cannot be taken; 16 is
// what a process starts with. Strict priority: nothing below the highest ready
// level runs at all, so a process that neither blocks nor sleeps starves
// everything under it for as long as it holds the processor.
#define UBIQOS_PRIO_MAX     31
#define UBIQOS_PRIO_DEFAULT 16

// Set this process's priority, returning the previous one. Zero asks without
// changing anything: it is the idle process's level and cannot be taken, so it
// is free to mean something else.
static inline int32_t ubiqos_setprio(uint32_t prio)
{
    return ubiqos_syscall(SYS_SETPRIO, prio, 0, 0);
}

static inline int32_t ubiqos_getprio(void)
{
    return ubiqos_syscall(SYS_SETPRIO, 0, 0, 0);
}

// Milliseconds since the timer started. Wraps after 49 days; compare
// differences rather than absolute values and the wrap takes care of itself.
static inline uint32_t ubiqos_ticks_now(void)
{
    return (uint32_t)ubiqos_syscall(SYS_TICKS, 0, 0, 0);
}

// What a process is doing. The states a reader cares about are the ones it can
// be stuck in, so they are named rather than numbered in any output.
#define UBIQOS_PS_FREE       0
#define UBIQOS_PS_READY      1
#define UBIQOS_PS_RUNNING    2
#define UBIQOS_PS_WAIT_READ  3
#define UBIQOS_PS_WAIT_WRITE 6
#define UBIQOS_PS_WAIT_RECV  7
#define UBIQOS_PS_WAIT_REPLY 8
#define UBIQOS_PS_WAIT_CHILD 4
#define UBIQOS_PS_SLEEPING   5
#define UBIQOS_PS_ZOMBIE     9   // killed, waiting for a server to let go

typedef struct {
    uint32_t pid;
    uint32_t state;   // UBIQOS_PS_*
    uint32_t priority;
    uint32_t mem_size;            // data and stack together, as the header asked
    char name[UBIQOS_NAME_LEN];   // the module's, or a kernel thread's stand-in
} ubiqos_psinfo_t;

// How many processes can exist, kernel included. This lived in three places --
// the scheduler's table, the I/O manager's path table, and here -- with nothing
// keeping them equal. Raising only the scheduler's would have given high pids no
// I/O at all: path_of would refuse every path number they asked for, and every
// read and write would fail without saying why.
//
// The cost is 88 bytes of kernel table per process, so the limit is set by what
// is useful rather than by what fits.
// Sixteen, down from thirty-two, to pay for pulses -- 2816 bytes of process
// table and 1536 of descriptor slots, which is the whole cost of the feature
// and then some. The machine runs eight processes in ordinary use: the kernel,
// four of its threads, two shells and whatever was typed. A pipeline with a
// couple of background jobs is the case that could reach the ceiling.
//
// This is what running out of SRAM looks like from the inside. The framebuffer
// is 307200 bytes of a 512 kB machine and cannot move -- writing a glyph to
// PSRAM stalls the display's own reads and the monitor drops sync, which was
// measured and is written down in video.c. So every feature from here is paid
// for out of a table like this one.
// Twenty-four, up from sixteen on 8 Sep 2026. This is the expensive one at 188
// bytes a slot -- a process carries its name, its paths and its bookkeeping --
// so it goes up by half rather than doubling. Seven of the sixteen were always
// spoken for: the kernel as idle, two shells, and the console, filesystem,
// wifi and USB services.
#define UBIQOS_MAX_PROCESSES 24

// How much memory each process running this module is given: the command line,
// argv, the thread-local block and the data area at the bottom, the stack from
// the top. Say nothing and it is four kilobytes, which is what every module had
// before this existed and is ample for a utility.
//
// Write it once at file scope:
//
//     UBIQOS_MEM_SIZE(8192);
//
// It becomes an ABSOLUTE symbol -- no data, no relocation, nothing in the image
// at all -- and make_module.py reads its value with nm. That is why it can be
// stated beside the code that needs it rather than in the build files, and why
// it costs the module nothing to say.
//
// The build refuses anything that is not a multiple of four between 1024 and
// 65536: below that is not a process once a 128-byte trap frame is on the
// stack, and above it cannot be satisfied out of the SRAM pool.
#define UBIQOS_MEM_SIZE(n) \
    __asm__(".globl __ubiqos_mem_size\n.set __ubiqos_mem_size, " #n "\n")

// Ask about one slot. Slots are not compacted, so walk from 0 to the limit and
// skip the ones that answer -1 rather than stopping at the first.
#define UBIQOS_PS_SLOTS      UBIQOS_MAX_PROCESSES

static inline int32_t ubiqos_psinfo(uint32_t slot, ubiqos_psinfo_t *out)
{
    return ubiqos_syscall(SYS_PSINFO, slot, (uint32_t)(uintptr_t)out, 0);
}

// Reboot into the bootloader, so new firmware can be loaded without reaching
// for the board. Does not return.
static inline void ubiqos_bootsel(void)
{
    ubiqos_syscall(SYS_BOOTSEL, 0, 0, 0);
}

// --- MEMORY ---------------------------------------------------------------
// Memory beyond the block the module header asked for. The kernel remembers
// which process each block belongs to, so nothing is lost when a process dies
// -- including one that dies without tidying up.
//
// Where the pointer lives matters. A module may not have writable statics, so
// `static void *buf;` is refused by the build. Keep it on the stack, or in the
// data area the module header reserved.
static inline void *ubiqos_alloc(uint32_t size)
{
    return (void *)(uintptr_t)ubiqos_syscall(SYS_ALLOC, size, 0, 0);
}

// Large and patient: from PSRAM when the board has it, so a framebuffer or a
// file buffer does not eat the SRAM that module code and stacks run from.
// Falls back to ordinary memory rather than failing.
static inline void *ubiqos_alloc_bulk(uint32_t size)
{
    return (void *)(uintptr_t)ubiqos_syscall(SYS_ALLOCBULK, size, 0, 0);
}

// Returns 0, or -1 for a pointer this process was not given.
static inline int32_t ubiqos_free(void *ptr)
{
    return ubiqos_syscall(SYS_FREE, (uint32_t)(uintptr_t)ptr, 0, 0);
}

// NULL leaves the old block untouched, so the caller has not lost it.
static inline void *ubiqos_realloc(void *ptr, uint32_t size)
{
    return (void *)(uintptr_t)ubiqos_syscall(SYS_REALLOC, (uint32_t)(uintptr_t)ptr, size, 0);
}

// This process's own data area, inside the block the module header asked for.
// It is what a module uses instead of a static variable: the code is one shared
// copy, so a static would be shared too, but this is per process.
//
// It is reached rather than passed, which is the point. Every source file in a
// module can call this and get the same state without threading a pointer
// through every function -- the same relation a pimpl has to `this`, where the
// process is the object.
//
// The stack grows down into the same span, so size_out says what exists, not
// what is safe to use. A module that wants a lot should ask for a larger
// mem_size rather than assume.
//
// This is the raw area, which begins after the thread-local block. For ordinary
// variables reach for `static __thread` instead: the linker gives those fixed
// offsets from tp, so they cost one instruction and no call at all. This is for
// bytes you want to lay out yourself.
static inline void *ubiqos_data_area(uint32_t *size_out)
{
    return (void *)(uintptr_t)ubiqos_syscall(SYS_DATAAREA, (uint32_t)(uintptr_t)size_out, 0, 0);
}

// Move a file descriptor's position, and answer where it ended up. Only files
// have one: a device is a stream and seeking it means nothing, so it fails.
//
// ubiqos_seek(fd, 0, UBIQOS_SEEK_CUR) is ftell, and costs nothing.
static inline int32_t ubiqos_seek(int32_t fd, int32_t offset, uint32_t whence)
{
    return ubiqos_syscall(SYS_SEEK, (uint32_t)fd, (uint32_t)offset, whence);
}

static inline int32_t ubiqos_tell(int32_t fd)
{
    return ubiqos_seek(fd, 0, UBIQOS_SEEK_CUR);
}

// A second descriptor onto the same thing. -1 for the lowest free number.
// This is what redirection is made of: put the file on 1, start the child, put
// the old descriptor back.
// A buffer with two ends. fds[0] reads what is written to fds[1]. The reader
// blocks while it is empty and a writer still holds the other end; once the
// last writer has closed, an empty pipe reads as end of file instead.
static inline int32_t ubiqos_pipe(int32_t fds[2])
{
    return ubiqos_syscall(SYS_PIPE, (uint32_t)(uintptr_t)fds, 0, 0);
}

// Two descriptors that are both readable and writable, and what one writes the
// other reads -- a socketpair, and the nearest thing to a terminal that can be
// made without one. A pipe goes one way, so a program that prints a prompt and
// reads the answer on the SAME descriptor cannot be served by one: `more` does
// exactly that on descriptor 2, so that `cat x | more` does not wait for the
// file to press a key. Give a shell 0, 1 and 2 from one end of a pair and it
// has a terminal that happens to be a network connection.
static inline int32_t ubiqos_pipepair(int32_t fds[2])
{
    return ubiqos_syscall(SYS_PIPE, (uint32_t)(uintptr_t)fds, 1, 0);
}

static inline int32_t ubiqos_dup(int32_t path, int32_t new_path)
{
    return ubiqos_syscall(SYS_DUP, (uint32_t)path, (uint32_t)new_path, 0);
}

// Ask a device about itself, and tell it something. Both take the length so a
// driver can check it: a caller that thinks UBIQOS_SS_VOLUME is a byte and a
// driver that thinks it is a word disagree once, loudly, rather than reading
// three bytes of somebody's stack for ever after.
static inline int32_t ubiqos_getstat(int32_t path, uint32_t code, void *data, uint32_t len)
{
    ubiqos_stat_t s = { data, len };
    return ubiqos_syscall(SYS_GETSTAT, (uint32_t)path, code, (uint32_t)(uintptr_t)&s);
}

static inline int32_t ubiqos_setstat(int32_t path, uint32_t code, const void *data, uint32_t len)
{
    ubiqos_stat_t s = { (void *)data, len };
    return ubiqos_syscall(SYS_SETSTAT, (uint32_t)path, code, (uint32_t)(uintptr_t)&s);
}

// Holds a kernel critical section for that many microseconds. A test
// instrument, and nothing else should call it.
static inline void ubiqos_crit_hold(uint32_t us)
{
    ubiqos_syscall(SYS_CRITHOLD, us, 0, 0);
}

static inline int32_t ubiqos_close(int32_t path)
{
    return ubiqos_syscall(SYS_CLOSE, (uint32_t)path, 0, 0);
}

static inline void ubiqos_exit(void)
{
    ubiqos_syscall(SYS_EXIT, 0, 0, 0);
}

// Convenience: write a NUL-terminated string in ONE call. Sending the whole
// string rather than a character at a time is what makes the output atomic
// against other processes.
// --- FUNCTION TABLES IN RELOCATABLE CODE ----------------------------------
// An ordinary table of function pointers carries absolute addresses written in
// by the linker, and breaks position independence. Store the DISTANCE from the
// table to the function instead, and add the table's address at runtime, and
// the table becomes relocatable -- and can sit const in .rodata, hence shared
// between processes. A table built on the stack at runtime works too, but then
// every process gets its own copy.
//
// The difference has to be computed by the assembler: C rejects it as an
// initialiser, because the difference between two addresses is not a constant
// in the language's sense. The result is ADD32/SUB32 relocations, which are
// link-time constants carrying no absolute address.
//
// The functions must carry __attribute__((used)): they are referenced only
// from assembly, which the compiler cannot see, and are otherwise optimised
// away as unused.
//
//     __attribute__((used)) static void do_read(int a) { ... }
//     UBIQOS_RELTAB_BEGIN(ops);
//     UBIQOS_RELTAB_ENTRY(ops, do_read);
//     UBIQOS_RELTAB_ENTRY(ops, do_write);
//     UBIQOS_RELTAB_END();
//     ...
//     UBIQOS_RELTAB_CALL(ops, i, void (*)(int))(arg);

#define UBIQOS_RELTAB_BEGIN(name)                                                                                      \
    extern const intptr_t name[];                                                                                      \
    __asm__(".pushsection .rodata." #name ",\"a\"\n"                                                                   \
            ".balign 4\n.globl " #name "\n" #name ":")

#define UBIQOS_RELTAB_ENTRY(name, fn)         __asm__(".word " #fn " - " #name)

// .popsection is not optional: without it the section switch stays in effect
// and all following code lands in the table's section instead of .text.
#define UBIQOS_RELTAB_END()                   __asm__(".popsection")

#define UBIQOS_RELTAB_CALL(name, index, type) ((type)((intptr_t)(name) + (name)[index]))

// A write is atomic, but a LINE only is if it goes out in one call. If a
// utility builds its line from several writes, other processes get in between,
// and the output is unreadable as soon as more than one process speaks. Hence
// this: gather the line, send it once.
typedef struct {
    char buf[96];
    uint32_t len;
} ubiqos_line_t;

static inline void ubiqos_line_reset(ubiqos_line_t *l)
{
    l->len = 0;
}

static inline void ubiqos_line_str(ubiqos_line_t *l, const char *s)
{
    while (*s && l->len < sizeof(l->buf) - 1)
        l->buf[l->len++] = *s++;
}

static inline void ubiqos_line_chars(ubiqos_line_t *l, const char *s, uint32_t n)
{
    for (uint32_t i = 0; i < n && l->len < sizeof(l->buf) - 1; i++)
        l->buf[l->len++] = s[i];
}

static inline void ubiqos_line_u32(ubiqos_line_t *l, uint32_t v)
{
    char tmp[11];
    int i = 10;
    tmp[i] = 0;
    if (!v)
        tmp[--i] = '0';
    while (v) {
        tmp[--i] = (char)('0' + (v % 10));
        v /= 10;
    }
    ubiqos_line_str(l, &tmp[i]);
}

// An address is not a quantity, and printing one in decimal costs whoever reads
// it a conversion before they can look it up. The kernel's assertion line was
// decimal the first time it ever fired in front of a user, and that is exactly
// what happened.
static inline void ubiqos_line_hex(ubiqos_line_t *l, uint32_t v)
{
    static const char digits[] = "0123456789abcdef";
    char tmp[11];
    tmp[0] = '0';
    tmp[1] = 'x';
    for (int i = 0; i < 8; i++)
        tmp[2 + i] = digits[(v >> (28 - i * 4)) & 0xfu];
    tmp[10] = 0;
    ubiqos_line_str(l, tmp);
}

// One byte, two digits. ubiqos_line_hex always prints eight, which is right for
// an address and wrong for anything smaller: usbstat read out its endpoint
// addresses as 0x00000081, where the number everyone quotes -- the notes, the
// USB specification, TinyUSB's own logs -- is 0x81.
static inline void ubiqos_line_hex_byte(ubiqos_line_t *l, uint32_t v)
{
    static const char digits[] = "0123456789abcdef";
    char tmp[5];
    tmp[0] = '0';
    tmp[1] = 'x';
    tmp[2] = digits[(v >> 4) & 0xfu];
    tmp[3] = digits[v & 0xfu];
    tmp[4] = 0;
    ubiqos_line_str(l, tmp);
}

// Utilities need to print numbers, and a module has no printf. Ten lines here
// saves them in every utility.
static inline int32_t ubiqos_write_u32(int32_t path, uint32_t v)
{
    char buf[11];
    int i = 10;
    buf[i] = 0;
    if (!v)
        buf[--i] = '0';
    while (v) {
        buf[--i] = (char)('0' + (v % 10));
        v /= 10;
    }
    return ubiqos_write(path, &buf[i], (uint32_t)(10 - i));
}

// One entry of the module directory. The revision is what decides which copy of
// a name the system keeps, so it belongs in any listing of them.
typedef struct {
    char name[UBIQOS_NAME_LEN];
    uint32_t links;      // processes running it right now
    uint32_t revision;   // the highest of this name won
    uint32_t size;       // the whole module, header included
    uint32_t type;       // UBIQOS_TYPE_*, out of the header's own byte
} ubiqos_modinfo_t;

// Three letters for a listing. Not the name's extension, which says MOD on
// every module ever made and so says nothing at all.
// An array of characters, not of pointers. A switch returning string literals
// compiles to a table of addresses and check_module.py refuses the module for
// it -- which it did to lsmod the first time this was written, exactly as the
// documentation says it would.
static inline const char *ubiqos_type_name(uint32_t type)
{
    static const char names[5][4] = { "???", "PRG", "DRV", "DAT", "LIB" };
    return names[type < 5 ? type : 0];
}

// A data module's contents, by name: the bytes after its header, and how many.
// The module is linked, so it stays where it is until unlinked -- a newer one
// arriving from the card does not replace one in use. NULL when there is no
// data module of that name. Read what is needed and unlink it again.
//
// Call ubiqos_loadmod first to ask the card for the name. A module there
// replaces the one in flash only if its revision is higher, which is how data built
// into a system -- certificates, say -- is brought up to date without
// rebuilding anything: a newer revision on the card.
static inline const void *ubiqos_data_link(const char *name, uint32_t *size)
{
    return (const void *)(uintptr_t)ubiqos_syscall(SYS_DATALINK, (uint32_t)(uintptr_t)name,
                                                   (uint32_t)(uintptr_t)size, 0);
}

static inline void ubiqos_data_unlink(const void *data)
{
    (void)ubiqos_syscall(SYS_DATAUNLINK, (uint32_t)(uintptr_t)data, 0, 0);
}

static inline int32_t ubiqos_loadmod(const char *name)
{
    return ubiqos_syscall(SYS_LOADMOD, (uint32_t)(uintptr_t)name, 0, 0);
}

// The search path: read it, set it, or both. Setting refuses an entry that
// does not start with a slash, and a path longer than UBIQOS_PATH_MAX - 1.
static inline int32_t ubiqos_path_get(char *out, uint32_t cap)
{
    ubiqos_fs_path_t r = { 0, out, cap };
    return ubiqos_syscall(SYS_PATH, (uint32_t)(uintptr_t)&r, 0, 0);
}

static inline int32_t ubiqos_path_set(const char *path)
{
    ubiqos_fs_path_t r = { path, 0, 0 };
    return ubiqos_syscall(SYS_PATH, (uint32_t)(uintptr_t)&r, 0, 0);
}

// --- the key store ----------------------------------------------------------
//
// Named secrets in flash: the WiFi password, an API key -- what must not sit
// on the card in clear text. A value goes in and does not come out. There is
// no call that returns one: the kernel keeps them for its own use, the way it
// already keeps the password in /sd/config.txt from every process. What a
// program may have is the names, the lengths, and a fingerprint to compare
// with the one whoever owns the key has written down.
//
// With one exception, UBIQOS_KEY_OP_TAKE: a key named "api.something" is
// handed to the program that asks for it, because a bearer token for a web
// API has to go into a request the program itself encrypts -- the kernel
// cannot use it on the program's behalf the way it uses a WiFi password. That
// is policy, not protection: with no memory protection any program could read
// it out of the one that took it. No other name is ever handed out.
//
// The store is sealed with a passphrase: ChaCha20-Poly1305 over the lot, with
// the key from PBKDF2 over the passphrase and the chip's own id. `key unlock`
// asks for the passphrase once after each power-up and keeps the derived key
// in SRAM, where nothing survives the power going off; `key lock` wipes it.
// A board found switched off gives up nothing without the passphrase -- and a
// board left running and unlocked gives up everything, which is what having no
// memory protection means.
// Long enough for "wifi." and a 32-character network name, which is the
// longest an SSID may be.
#define UBIQOS_KEY_NAME_MAX   40
// 128 since Nov 2026, for an Anthropic API key (108 characters); it was 96.
// Every module that uses ubiqos_keyreq_t is built with the kernel.
#define UBIQOS_KEY_VALUE_MAX  128

#define UBIQOS_KEY_OP_COUNT   0u
#define UBIQOS_KEY_OP_NTH     1u
#define UBIQOS_KEY_OP_SET     2u   // len 0 removes
#define UBIQOS_KEY_OP_PRINT   3u   // the fingerprint, not the value
#define UBIQOS_KEY_OP_UNLOCK  4u   // value = the passphrase
#define UBIQOS_KEY_OP_LOCK    5u
#define UBIQOS_KEY_OP_STATE   6u   // -> UBIQOS_KEYS_*
#define UBIQOS_KEY_OP_DESTROY 7u   // erase the store, keys and passphrase alike

// Is this the value kept under that name? name and value go in, 0 comes back
// for yes and -1 for no. It is here so that a program checking a password does
// not have to be given the password to check it against -- the comparison
// happens in the kernel, over every byte whatever the first one says.
#define UBIQOS_KEY_OP_MATCH   8u

// Thirty-two bytes that belong to this board and this purpose: HMAC over the
// key that opens the store, which never leaves the kernel. Nothing stored is
// revealed and nothing has to be stored at all -- the same label gives the
// same answer for as long as the passphrase lives, and a different answer on
// any other board.
//
// It is for a secret the kernel cannot use on the program's behalf. sshd signs
// with an elliptic-curve host key, and that arithmetic does not fit in this
// kernel; deriving the key here beats storing one that would have to be read
// back. Change the passphrase and every derived key changes with it.
#define UBIQOS_KEY_OP_DERIVE  9u   // name = the label, value = 32 bytes out

// The key file, /sd/unlock.key: thirty-two random bytes that open the store at
// boot, so that a board can come back by itself after a power cut. index 1
// makes a new one (the store must be open), 0 takes it away, 2 asks -- bit 0
// says the store can be opened by a file, bit 1 that the file is on the card.
// The passphrase is never on the card, and the file opens this store on this
// board and nothing else. See docs/keys.md for what it gives up.
#define UBIQOS_KEY_OP_UNATTENDED 10u
#define UBIQOS_KEY_FILE "/sd/unlock.key"

// The value itself, into value and len -- for a name beginning
// UBIQOS_KEY_TAKE_PREFIX and no other; see the top of this section. -1 for any
// other name, a missing key, or a locked store.
#define UBIQOS_KEY_OP_TAKE    11u
#define UBIQOS_KEY_TAKE_PREFIX "api."

// The store is sealed. Until it is unlocked there is nothing to list and
// nothing to use: the names are inside the ciphertext with the values.
#define UBIQOS_KEYS_EMPTY     0u   // no store yet; unlocking makes one
#define UBIQOS_KEYS_LOCKED    1u
#define UBIQOS_KEYS_OPEN      2u

typedef struct {
    char     name[UBIQOS_KEY_NAME_MAX];
    uint32_t op;                       // what the filesystem server is to do
    uint32_t index;                    // for NTH
    uint32_t len;                      // in for SET and UNLOCK, out for NTH
    uint32_t fingerprint;              // out for PRINT
    uint8_t  value[UBIQOS_KEY_VALUE_MAX];
} ubiqos_keyreq_t;

static inline int32_t ubiqos_key_op(uint32_t op, ubiqos_keyreq_t *r)
{
    return ubiqos_syscall(SYS_KEYS, op, (uint32_t)(uintptr_t)r, 0);
}

static inline int32_t ubiqos_moddir_get(uint32_t index, ubiqos_modinfo_t *out)
{
    return ubiqos_syscall(SYS_MODDIR, index, (uint32_t)(uintptr_t)out, 0);
}

static inline int32_t ubiqos_meminfo(uint32_t what)
{
    return ubiqos_syscall(SYS_MEMINFO, what, 0, 0);
}

// One socket slot: bit 0 used, 1 the peer has gone, 2 still connecting, 3 lwIP
// still holds a pcb; byte 1 the owning pid, bytes 2-3 the local port.
static inline int32_t ubiqos_sockslot(uint32_t n)
{
    return ubiqos_syscall(SYS_MEMINFO, UBIQOS_MEM_SOCKETS, n + 1, 0);
}

// Random bytes, from the ring oscillator's own random bit with the microsecond
// timer mixed in. Genuine hardware entropy, and enough to seed a hash or pick an
// identifier -- not enough to make a key out of, and it does not claim to be.
//
// It fills at most 256 bytes per call and says how many it managed, so the
// caller loops. That is not a limitation of the source but of where the work
// happens: a system call runs in a trap with interrupts off, and an unbounded
// loop in a trap is the mistake this system has made more than once.
// Hear about Ctrl-C instead of being ended by it.
//
// The key then arrives as a pulse of this type, from pid 0, in whatever receive
// the process already uses -- so a program written in the arming style needs no
// new wait for it. What it must do is end itself: half a second later the kernel
// ends it anyway, and a second press ends it at once. That is deliberate. An
// interrupt key that a program can refuse is not an interrupt key.
//
// Meant for a process that has something to undo. A scanner tells its dongle to
// stop scanning; the dongle is otherwise left running into a machine that is no
// longer listening.
static inline int32_t ubiqos_catch_intr(uint32_t pulse_type)
{
    return ubiqos_syscall(SYS_CATCHINTR, pulse_type, 0, 0);
}

// Be told when a process this one started comes to an end: a pulse of the given
// type, which receive returns from 0, with the child's pid in the low sixteen
// bits of its value and why it ended in the high ones. It is what a supervisor
// is built on -- init on a node restarts what it started -- and waiting for any
// of several children is then just waiting for the next pulse. Zero asks for
// nothing again. A child's children are not reported: only its parent hears.
#define UBIQOS_END_EXITED   0u   // it returned, or asked to exit
#define UBIQOS_END_KILLED   1u   // somebody ended it, Ctrl-C or kill
#define UBIQOS_END_FAULTED  2u   // a fault in it, or its stack overflowing
#define UBIQOS_END_PID(value)    ((int32_t)((value) & 0xffffu))
#define UBIQOS_END_REASON(value) ((uint32_t)(value) >> 16)
static inline int32_t ubiqos_child_pulse(uint32_t pulse_type)
{
    return ubiqos_syscall(SYS_CHILDPULSE, pulse_type, 0, 0);
}

static inline int32_t ubiqos_random(void *buf, uint32_t len)
{
    return ubiqos_syscall(SYS_RANDOM, (uint32_t)(uintptr_t)buf, len, 0);
}

// Raw samples from the RP2350's TRNG instead: the source a key is made from.
// Not uniform -- ring-oscillator phase noise, a sample per clock -- so they
// must be hashed before use, and a caller counting entropy should count far
// less than a bit a bit. At most 64 bytes a call, for the same reason as above.
#define UBIQOS_RANDOM_TRNG 1u
static inline int32_t ubiqos_random_trng(void *buf, uint32_t len)
{
    return ubiqos_syscall(SYS_RANDOM, (uint32_t)(uintptr_t)buf, len, UBIQOS_RANDOM_TRNG);
}

static inline uint32_t ubiqos_usbinfo(uint32_t what)
{
    return (uint32_t)ubiqos_syscall(SYS_USBINFO, what, 0, 0);
}

static inline int32_t ubiqos_line_flush(int32_t path, ubiqos_line_t *l)
{
    int32_t r = ubiqos_write(path, l->buf, l->len);
    l->len = 0;
    return r;
}

// --- COLOUR ---------------------------------------------------------------
// Changing colour is writing the bytes for it. The console understands the
// usual SGR codes, so everything written after one comes out in the new colour
// until it is changed again or reset -- there is nothing to open and no call to
// make:
//
//     ubiqos_write_str(UBIQOS_STDOUT, "\x1b[33;44m");   // yellow on blue
//
// The catch is the one the line buffer above exists for. A write is atomic and
// a pair of them is not, so a colour set in one write and the text printed in
// the next will colour whatever another process printed in between. Build both
// into one ubiqos_line_t and the question does not arise.
#define UBIQOS_BLACK   0u
#define UBIQOS_RED     1u
#define UBIQOS_GREEN   2u
#define UBIQOS_YELLOW  3u
#define UBIQOS_BLUE    4u
#define UBIQOS_MAGENTA 5u
#define UBIQOS_CYAN    6u
#define UBIQOS_WHITE   7u
#define UBIQOS_BRIGHT  8u    // add to any of the eight
#define UBIQOS_KEEP    16u   // leave that half of it as it is

static inline void ubiqos_line_colour(ubiqos_line_t *l, uint32_t fg, uint32_t bg)
{
    ubiqos_line_str(l, "\x1b[");
    if (fg < 16)
        ubiqos_line_u32(l, ((fg & 8u) ? 90u : 30u) + (fg & 7u));
    if (bg < 16) {
        if (fg < 16)
            ubiqos_line_str(l, ";");
        ubiqos_line_u32(l, ((bg & 8u) ? 100u : 40u) + (bg & 7u));
    }
    if (fg >= 16 && bg >= 16)
        ubiqos_line_u32(l, 0);   // neither named: reset
    ubiqos_line_str(l, "m");
}

// Back to the colours the console started in.
static inline void ubiqos_line_plain(ubiqos_line_t *l)
{
    ubiqos_line_str(l, "\x1b[0m");
}

// When a whole write is one colour and nothing else is in flight. Two writes,
// so it is the wrong tool for one line of coloured text -- use the two above.
static inline int32_t ubiqos_colour(int32_t path, uint32_t fg, uint32_t bg)
{
    ubiqos_line_t l;
    ubiqos_line_reset(&l);
    ubiqos_line_colour(&l, fg, bg);
    return ubiqos_line_flush(path, &l);
}

static inline int32_t ubiqos_write_str(int32_t path, const char *s)
{
    uint32_t n = 0;
    while (s[n])
        n++;
    return ubiqos_write(path, s, n);
}

// --help, and -h, for a utility that takes arguments.
//
// True when the caller asked, having already printed the text, so a module opens
// with one line:
//
//     if (ubiqos_help(argc, argv, "usage: rm FILE...\n")) return;
//
// Every argument is looked at rather than only the first: "rm -f --help" is a
// question, and a utility that acted on -f before noticing would be surprising.
//
// The text belongs beside the code it describes. Several of these utilities
// already had a usage line and printed it only when something went wrong, which
// is the one moment a person is least able to read it.
static inline bool ubiqos_help(int argc, char **argv, const char *usage)
{
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        bool ask = (a[0] == '-' && a[1] == 'h' && !a[2]);
        if (!ask && a[0] == '-' && a[1] == '-') {
            const char *w = "help";
            const char *q = a + 2;
            while (*w && *q == *w) { w++; q++; }
            ask = !*w && !*q;
        }
        if (ask) { ubiqos_write_str(UBIQOS_STDOUT, usage); return true; }
    }
    return false;
}


#endif
