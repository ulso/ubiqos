// fat32lib on a disk image, doing a great many things in a row and remembering
// what should be there. See README.md.
//
//   fattest IMAGE SEED OPS [CUT]     change the volume; with CUT, the power goes
//                                    at the sector write of that number
//   fattest IMAGE speed              sector writes for a few ordinary jobs

#include "../../modules/fat32lib/fat32lib.c"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int fd;
static unsigned long writes, commands, reads, cut;
static const char *doing = "";

int32_t ubiqos_syscall(uint32_t id, uint32_t a, uint32_t b, uint32_t c) { (void)id; (void)a; (void)b; (void)c; abort(); }
static bool sd_read(uint32_t lba, uint8_t *b) { reads++; return pread(fd, b, 512, (off_t)lba * 512) == 512; }
static bool sd_write(uint32_t lba, const uint8_t *b) {
    writes++; commands++;
    if (cut && writes >= cut) { printf("%s\n", doing); fflush(stdout); _exit(3); }
    return pwrite(fd, b, 512, (off_t)lba * 512) == 512;
}
// One command, and the power can go at any sector of it.
static bool sd_write_run(uint32_t lba, const uint8_t *b, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) { if (i) commands--; if (!sd_write(lba + i, b + i * 512)) return false; }
    return n != 0;
}
static uint64_t clock_us;
static uint64_t time_us(void) { return clock_us += 7; }
// A clock that starts this spring and runs with the other, and this Mac's idea of
// what that is on the wall, which is the one macOS reads a card with.
#define SPRING 1774000000u
static uint32_t utc(void) { return SPRING + (uint32_t)(clock_us / 1000000u); }
static uint32_t to_local(uint32_t t) { const time_t w = t; struct tm m; localtime_r(&w, &m); return (uint32_t)(t + m.tm_gmtoff); }
static uint32_t from_local(uint32_t t) { const time_t w = t; struct tm m; gmtime_r(&w, &m); m.tm_isdst = -1; return (uint32_t)mktime(&m); }
static void print(const char *s) { fputs(s, stderr); }
static void print_u32(uint32_t v) { fprintf(stderr, "%u", v); }
static const ubiqos_kernel_api_t api = {
    .abi = UBIQOS_KERNEL_API_ABI, .print = print, .print_u32 = print_u32,
    .sd_read_block = sd_read, .sd_write_block = sd_write, .sd_write_blocks = sd_write_run, .time_us = time_us,
    .clock_utc = utc, .clock_to_local = to_local, .clock_from_local = from_local,
};

#define FILES 60
#define DIRS  6
#define MOST  200000
static struct { char path[64]; uint8_t *b; uint32_t n, dated, since; bool there; } f[FILES];
static char dir[DIRS][32];
static bool dir_there[DIRS];
static uint32_t r(uint32_t n) { return (uint32_t)random() % n; }

static void die(const char *what, const char *path) { printf("FAIL  %s: %s (write %lu)\n", what, path, writes); exit(1); }

static void name(int i) {
    static unsigned serial;
    const int d = (int)r(DIRS + 2) - 2;
    const char *in = d >= 0 && dir_there[d] ? dir[d] : "";
    switch (r(3)) {
    case 0:  snprintf(f[i].path, sizeof f[i].path, "%s/f%u.bin", in, serial++); break;
    case 1:  snprintf(f[i].path, sizeof f[i].path, "%s/A longer name, number %u.text", in, serial++); break;
    default: snprintf(f[i].path, sizeof f[i].path, "%s/mixedCase%u", in, serial++); break;
    }
}

static void check_file(int i) {
    static uint8_t b[MOST];
    uint32_t size = 0;
    const int32_t a = ubiqos_fat_stat(f[i].path, &size);
    if (!f[i].there) { if (f[i].path[0] && a >= 0) die("still there", f[i].path); return; }
    if (a < 0) die("missing", f[i].path);
    if (size != f[i].n) die("wrong length", f[i].path);
#ifdef KEEPS_TIMES
    uint32_t when = 0, s2;
    fat_info(f[i].path, UBIQOS_FS_ITSELF, 0, &s2, &when);
    if (f[i].dated ? when != f[i].dated : when + 2 < f[i].since || when > utc()) die("wrong date", f[i].path);
#endif
    for (uint32_t at = 0; at < size; ) {
        const uint32_t n = 1 + r(9000);
        const int32_t got = ubiqos_fat_read_at(f[i].path, at, b + at, n < size - at ? n : size - at);
        if (got <= 0) die("unreadable", f[i].path);
        at += (uint32_t)got;
    }
    if (memcmp(b, f[i].b, size)) die("wrong contents", f[i].path);
}

static void one(void) {
    const int i = (int)r(FILES), d = (int)r(DIRS);
    static uint8_t b[40000];
    const uint32_t what = r(12);
    // Nothing to remove or rename, so nothing is done, and what was owed stays so.
    if (what < 2 && !f[i].there) { doing = "write"; return; }
    doing = what == 0 ? "remove" : what == 1 ? "rename" : what == 2 ? "mkdir or rmdir" : f[i].there ? "write" : "create";
    switch (what) {
    case 0: if (!ubiqos_fat_remove(f[i].path)) die("remove", f[i].path); f[i].there = false; return;
    case 1: {
#ifdef KEEPS_TIMES
        // Or a date, anywhere from 1981 to 2060; an even second, and not the hour
        // that comes twice, which nobody can tell which it was.
        if (r(2)) {
            f[i].dated = (378691200u + r(2492985600u / 2u) * 2u) / 86400u * 86400u + 43200u + r(20000) * 2u;
            if (!fat_touch(f[i].path, f[i].dated)) die("touch", f[i].path);
            return;
        }
#endif
        char old[64];
        strcpy(old, f[i].path);
        name(i);
        if (!ubiqos_fat_rename(old, f[i].path)) die("rename", old);
        uint32_t s; if (ubiqos_fat_stat(old, &s) >= 0) die("the old name stays", old);
        return;
    }
    case 2:
        if (!dir_there[d]) {
            snprintf(dir[d], sizeof dir[d], r(2) ? "/dir%d" : "/A directory %d", d);
            if (!ubiqos_fat_mkdir(dir[d])) die("mkdir", dir[d]);
            dir_there[d] = true;
        } else {
            bool empty = true;
            for (int k = 0; k < FILES; k++) if (f[k].there && !strncmp(f[k].path, dir[d], strlen(dir[d])) && f[k].path[strlen(dir[d])] == '/') empty = false;
            if (ubiqos_fat_rmdir(dir[d]) != empty) die("rmdir", dir[d]);
            if (empty) dir_there[d] = false;
        }
        return;
    default: break;
    }
    if (!f[i].there) {
        name(i);
        f[i].n = f[i].dated = 0;
        f[i].since = utc();
        f[i].there = true;
        if (ubiqos_fat_write_at(f[i].path, 0, b, 0) != 0) die("create", f[i].path);
    }
    const uint32_t at = r(4) ? f[i].n : r(f[i].n + 1);         // mostly at the end
    uint32_t n = r(3) ? 1 + r(1200) : 1 + r(sizeof b);
    if (at + n > MOST) return;
    for (uint32_t k = 0; k < n; k++) b[k] = (uint8_t)random();
    if (ubiqos_fat_write_at(f[i].path, at, b, n) != (int32_t)n) die("write", f[i].path);
    memcpy(f[i].b + at, b, n);
    f[i].dated = 0;
    f[i].since = utc();
    if (at + n > f[i].n) f[i].n = at + n;
}

// An older fat32lib has told the card everything already.
static bool settled(void) {
#ifdef SETTLES
    return ubiqos_fat_settle(true);
#else
    return false;
#endif
}

static void count(const char *what) {
    settled();
    static unsigned long w, c;
    printf("%6lu sector writes in %5lu commands  %s\n", writes - w, commands - c, what);
    w = writes; c = commands;
}

int main(int argc, char **argv) {
    fd = open(argv[1], O_RDWR);
    ((bool (*)(const ubiqos_kernel_api_t *))ubiqos_lib.fn[0])(&api);
    if (fd < 0 || !ubiqos_fat_mount()) { puts("FAIL  no volume"); return 1; }
    static uint8_t big[16384];
    if (!strcmp(argv[2], "speed")) {
        for (uint32_t at = 0; at < 1u << 20; at += sizeof big) if (ubiqos_fat_write_at("/speed", at, big, sizeof big) < 0) die("write", "/speed");
        count("a megabyte, 16 kB at a time");
        ubiqos_fat_remove("/speed"); count("removing it");
        for (uint32_t at = 0; at < 65536; at += 512) ubiqos_fat_write_at("/speed", at, big, 512);
        count("64 kB, 512 bytes at a time"); ubiqos_fat_remove("/speed"); count("removing it");
        for (uint32_t at = 0; at < 1u << 20; at += 4096) ubiqos_fat_write_at("/from", at, big, 4096);
        count("a megabyte, 4 kB at a time"); unsigned long had = reads;
        for (uint32_t at = 0; at < 1u << 20; at += 4096) { ubiqos_fat_read_at("/from", at, big, 4096); ubiqos_fat_write_at("/to", at, big, 4096); }
        count("copying it, 4 kB at a time"); printf("%6lu sector reads for that\n", reads - had);
        return 0;
    }
    srandom((unsigned)atoi(argv[2]));
    cut = argc > 4 ? strtoul(argv[4], 0, 0) : 0;
    for (int i = 0; i < FILES; i++) f[i].b = malloc(MOST);
    const int ops = atoi(argv[3]);
    for (int k = 0; k < ops; k++) {
        one();
#ifdef WRITES_LATER
        // While a file grows the card may be behind, and never for anything else.
        // Now and then the file server has a quiet moment, or the time is up.
        if (fat_dirty && strcmp(doing, "write") && strcmp(doing, "create")) die("the FAT was left unwritten", doing);
        if (!r(5)) clock_us += 3000000;
        if (!r(4) && settled()) die("something still owed", "");
#endif
        if (k % 16 == 0) check_file((int)r(FILES));
        // What has been settled is on the card, and not only remembered.
        if (k % 64 == 0) { settled(); ubiqos_fat_mount(); for (int i = 0; i < 4; i++) check_file((int)r(FILES)); }
    }
    settled();
    ubiqos_fat_mount();                                  // nothing remembered
    for (int i = 0; i < FILES; i++) check_file(i);
    // What macOS should find, for run.sh to compare.
    FILE *m = fopen(argc > 4 ? "/dev/null" : strcat(strcpy((char *)big, argv[1]), ".sums"), "w");
    for (int i = 0; i < FILES; i++) if (f[i].there) {
        uint32_t h = 2166136261u;
        for (uint32_t k = 0; k < f[i].n; k++) h = (h ^ f[i].b[k]) * 16777619u;
        uint32_t when = 0;
#ifdef KEEPS_TIMES
        uint32_t s2; fat_info(f[i].path, UBIQOS_FS_ITSELF, 0, &s2, &when);
#endif
        fprintf(m, "%08x %u %u .%s\n", h, f[i].n, when, f[i].path);
    }
    fclose(m);
    printf("ok    %d operations, %lu sector writes, %lu reads\n", ops, writes, reads);
    return 0;
}
