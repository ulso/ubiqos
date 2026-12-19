// FAT32 as a library module: code the kernel calls rather than runs.
//
// This was kernel/fat32.c until 6 Sep 2026 -- 9.3 kB of SRAM that only matters
// once somebody touches the card. It is loaded where modules are loaded, which
// is PSRAM, and the kernel image no longer carries it.
//
// No kernel header, no SDK header. Everything it needs from outside is in K:
// two prints and four block-device calls, which is the whole of what a
// filesystem asked of the system underneath it. ubiqos_fsops_t came along to
// the ABI, because it stopped being a kernel detail the moment this file left.
#include "../../common/ubiqos_abi.h"
#include "../../common/ubiqos_string.h"   // memset and strlen, which the
                                          // compiler emits calls to by itself

static const ubiqos_kernel_api_t *K;

// What fat32.h used to declare. The header stayed in the kernel because the
// kernel's own callers still want those four names; everything else was only
// ever this file talking to itself, and now says so here.
bool     ubiqos_fat_mount(void);
bool     ubiqos_fat_remount(void);
bool     ubiqos_fat_extent(uint32_t *first_block, uint32_t *block_count);
int32_t  ubiqos_fat_read_file(const char *name_83, uint8_t *buf, uint32_t max_len);
bool     ubiqos_fat_find_nth(const char *ext_3, uint32_t index, char *name_out);
int32_t  ubiqos_fat_read_at(const char *path, uint32_t offset, uint8_t *buf, uint32_t len);
int32_t  ubiqos_fat_stat_nth(const char *dirpath, uint32_t index,
                             char *name_out, uint32_t *size_out);
int32_t  ubiqos_fat_write_at(const char *path, uint32_t offset,
                             const uint8_t *buf, uint32_t len);
bool     ubiqos_fat_remove(const char *path);
bool     ubiqos_fat_rename(const char *from, const char *to);
bool     ubiqos_fat_mkdir(const char *path);
bool     ubiqos_fat_rmdir(const char *path);
int32_t  ubiqos_fat_stat(const char *path, uint32_t *size_out);
bool     ubiqos_fat_name_to_83(const char *user, char *out_11);
bool     ubiqos_fat_settle(bool now);
extern const ubiqos_fsops_t ubiqos_fat_ops;


static uint32_t fat_start_lba;      // the first FAT
static uint32_t data_start_lba;     // the first data cluster (cluster 2)
static uint32_t sectors_per_cluster;
static uint32_t root_cluster;
static uint32_t num_fats;           // every copy must be kept in step
static uint32_t sectors_per_fat;
static uint32_t cluster_count;      // bounds the search for a free cluster

// Where the volume sits on the card and how long it is. Kept because the mass
// storage device needs a size to report, and this is the only place anything
// here reads one. It is the end of the FAT volume, not the end of the card --
// there may be unpartitioned space past it that nothing has looked at.
static uint32_t volume_lba;
static uint32_t volume_sectors;
static bool     mounted;

static uint8_t sector[512] __attribute__((aligned(4)));

// The FAT gets a buffer of its own. Allocation walks the FAT while a directory
// entry or a data sector is being held in `sector`, and one shared buffer would
// have them overwrite each other.
static uint8_t fatbuf[512] __attribute__((aligned(4)));

// Which FAT sector fatbuf holds, if any. fat_get read a sector from the card for
// every entry, and entries come 128 to a sector, so following a chain or
// looking for a free cluster read the same sector again and again: a 385 kB
// file took four minutes to write, and the next file longer than that. A mount
// forgets it -- the host may have written the card.
static uint32_t fatbuf_lba = UINT32_MAX;

// And whether it says something the card does not yet. A cluster given to a file
// is two entries, the new one's and the one that leads to it, and each was
// written to both copies of the FAT at once: four sectors, nearly always the
// same two. The Fruit Jam's card takes 100 ms for each, so with its 4 kB
// clusters a file was written at 9 kB/s, whatever wrote it, and removing one of
// a megabyte meant five hundred such writes. Now an entry changes fatbuf, and
// the card is told when another sector is wanted or the operation ends -- or,
// while a file grows, a little later still: see `file` below.
//
// WHAT MAKES THAT SAFE is that fat_flush is called before any directory entry is
// written that counts on it. The order on the card is as it was: data, then the
// FAT, then the name or the length. The power going in between leaves clusters
// that belong to nobody, and never a file that claims what it has not got.
static bool fat_dirty, fat_failed;

// A second one for following files that are only read, so that copying one file
// to another does not have the two FAT sectors chase each other out of fatbuf,
// each time at the price of writing it. fatbuf is asked first: it may know better
// than the card.
static uint8_t walkbuf[512] __attribute__((aligned(4)));
static uint32_t walk_lba = UINT32_MAX;

// The file being written, so that what comes next for it needs no looking up, and
// what the card has not been told about it: its length and the FAT behind that.
//
// Measured on the Fruit Jam, 19 Dec 2026: 14 kB put over what a file already has
// costs the card 25 ms, and 14 kB that make it longer 225, because of two sectors
// of FAT. It is the same 200 for 4 kB. So those two wait, and the length in the
// directory with them, since it may not be there before them: until OWED_BYTES
// have been written, or OWED_US has gone, or the file server has nothing to do, or
// anything at all asks about anything but this file's next bytes.
//
// What it costs is that a file can be without its last moments when the power
// goes. It is then as long as it was, and whole that far, as it was before.
#define OWED_BYTES (256u * 1024u)
#define OWED_US    2000000u
static struct {
    bool     on;                    // the rest is true
    bool     owed;                  // the card does not know first and size yet
    char     path[128];             // the file server's own limit
    uint32_t lba, off;              // its directory entry
    uint32_t first, size;
    uint32_t index, cluster;        // a link of the chain, and which it is
    uint32_t bytes;                 // written since the card was told
    uint64_t since;
} file;
static bool settle(void);                  // see with the writing, below

// Where the search for a free cluster starts: just after the last one found.
// It used to start at cluster 2 every time, which made giving a file its
// clusters cost the square of its length.
static uint32_t alloc_hint = 2;

// --- WHEN -----------------------------------------------------------------
//
// An entry has a date and a time of day, two halfwords: years from 1980, and the
// seconds in twos. What a clock on the wall said, with nothing about where the
// wall was; every reader takes it for its own, and so does this. Kept here with
// the date on top, so that one number is later than another when it should be.

static uint32_t to_stamp(uint32_t utc) {
    uint32_t c[6];
    if (!utc) return 0;
    ubiqos_civil(K->clock_to_local(utc), c);
    if (c[0] < 1980 || c[0] > 2107) return 0;
    return (c[0] - 1980) << 25 | c[1] << 21 | c[2] << 16 | c[3] << 11 | c[4] << 5 | c[5] / 2;
}

// 0 for an entry without a date, which is what this wrote until 19 Dec 2026.
static uint32_t from_stamp(uint32_t v) {
    const uint32_t m = v >> 21 & 15, d = v >> 16 & 31;
    if (!m || m > 12 || !d) return 0;
    const uint32_t y = 1980 + (v >> 25) - (m <= 2);           // the year from March
    const uint32_t doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    const uint32_t days = y * 365 + y / 4 - y / 100 + y / 400 + doy - 719468;
    return K->clock_from_local(days * 86400 + (v >> 11 & 31) * 3600 + (v >> 5 & 63) * 60 + (v & 31) * 2);
}

static void wr16(uint8_t *p, uint16_t v);

// Changed, and looked at, which FAT keeps the day of. Without a clock it keeps
// what it had.
static void stamp(uint8_t *entry, uint32_t when) {
    if (!when) return;
    wr16(entry + 18, (uint16_t)(when >> 16));
    wr16(entry + 22, (uint16_t)when);
    wr16(entry + 24, (uint16_t)(when >> 16));
}

// And made, as well.
static void stamp_new(uint8_t *entry) {
    const uint32_t when = to_stamp(K->clock_utc());
    if (!when) return;
    stamp(entry, when);
    wr16(entry + 14, (uint16_t)when);
    wr16(entry + 16, (uint16_t)(when >> 16));
}

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

void ubiqos_fat_forget_read_cache(void);   // defined with the cache, below

bool ubiqos_fat_mount(void) {
    fatbuf_lba = UINT32_MAX;
    walk_lba = UINT32_MAX;
    fat_dirty = fat_failed = false;
    file.on = file.owed = false;           // and not written either: it may be another card
    alloc_hint = 2;
    ubiqos_fat_forget_read_cache();
    mounted = false;

    if (!K->sd_read_block(0, sector)) {
        K->print("FAT: cannot read sector 0\n");
        return false;
    }
    if (sector[510] != 0x55 || sector[511] != 0xaa) {
        K->print("FAT: no boot signature\n");
        return false;
    }

    // Sector zero is either a partition table or the volume's own boot
    // sector. The jump instruction at the start tells them apart.
    uint32_t vbr_lba = 0;
    volume_lba = volume_sectors = 0;
    if (!(sector[0] == 0xeb || sector[0] == 0xe9)) {
        // Partition table: the first entry starts at 446, the LBA at +8.
        vbr_lba = rd32(&sector[446 + 8]);
        if (!vbr_lba) { K->print("FAT: no partition found\n"); return false; }
        if (!K->sd_read_block(vbr_lba, sector)) return false;
    }

    uint32_t bytes_per_sector = rd16(&sector[11]);
    sectors_per_cluster       = sector[13];
    uint32_t reserved         = rd16(&sector[14]);
    uint32_t total_sectors    = rd32(&sector[32]);
    num_fats                  = sector[16];
    sectors_per_fat           = rd32(&sector[36]);
    root_cluster              = rd32(&sector[44]);

    // FAT16 and FAT12 say so in two fields FAT32 leaves at zero: a root
    // directory of a fixed number of entries, and a 16-bit FAT size. Naming
    // them is worth the four lines, because the alternative is what happened on
    // a 128 MB card: offsets 36 and 44 held a drive number and half a volume
    // label, the numbers read as nonsense, and `ls` reported an empty card that
    // had a file on it. A reader that cannot read something should say which
    // something.
    const uint32_t root_entries   = rd16(&sector[17]);
    const uint32_t fat_size_16    = rd16(&sector[22]);
    if (root_entries || fat_size_16) {
        K->print("FAT: this is FAT16 or FAT12, and this reader is FAT32 only.\n"
                 "     Reformat the card as FAT32. macOS formats a small card\n"
                 "     as FAT16 whatever it is asked; Windows does as it is told.\n");
        return false;
    }

    if (bytes_per_sector != 512 || !sectors_per_cluster || !sectors_per_fat) {
        K->print("FAT: not a FAT32 volume this reader understands\n");
        return false;
    }

    volume_lba     = vbr_lba;
    volume_sectors = total_sectors;
    fat_start_lba  = vbr_lba + reserved;
    data_start_lba = fat_start_lba + num_fats * sectors_per_fat;
    cluster_count  = (total_sectors - (reserved + num_fats * sectors_per_fat))
                     / sectors_per_cluster;
    mounted = true;

    K->print("FAT32 mounted, ");
    K->print_u32(sectors_per_cluster);
    K->print(" sectors per cluster\n");
    return true;
}

static uint32_t cluster_to_lba(uint32_t cluster) {
    return data_start_lba + (cluster - 2) * sectors_per_cluster;
}

// The next cluster in the chain, or >= 0x0ffffff8 when the file ends. For those
// who only read; see walkbuf.
static uint32_t fat_next_cluster(uint32_t cluster) {
    const uint32_t offset = cluster * 4, lba = fat_start_lba + offset / 512;
    if (lba == fatbuf_lba) return rd32(&fatbuf[offset % 512]) & 0x0fffffff;
    if (lba != walk_lba) {
        walk_lba = UINT32_MAX;
        if (!K->sd_read_block(lba, walkbuf)) return 0x0fffffff;
        walk_lba = lba;
    }
    return rd32(&walkbuf[offset % 512]) & 0x0fffffff;
}

// Compare a directory name, which is stored as eleven characters with no dot,
// right-padded with spaces: "SH      MOD".
static bool name_matches(const uint8_t *entry, const char *name_83) {
    for (int i = 0; i < 11; i++) {
        if (entry[i] != (uint8_t)name_83[i]) return false;
    }
    return true;
}

// --- LONG NAMES -----------------------------------------------------------
// 8.3 is not a format anyone wants to ship applications in. ".wasm" does not
// fit a three-character extension at all, so a file copied from a Mac arrives
// as HELL~36.WAS -- it runs, but nobody would call that a filename.
//
// VFAT keeps the real name in extra directory entries placed BEFORE the short
// one, each marked with attribute 0x0f and holding thirteen UTF-16 units at
// three separate offsets, because the fields had to fit around a layout that
// was already fixed. They are stored last fragment first, and byte 0 carries
// the sequence number, with 0x40 set on the one that ends the name.
//
// This half reads them. The writing half creates and erases them, and the
// machinery for that is with the other write operations further down: fragments
// have to be laid out and torn down in step with the short entry they belong to,
// and a mistake there costs the volume rather than one file.
//
// Sixty-four characters. OS-9 allowed twenty-nine and nobody found it short.
#define FAT_LFN_MAX 64

typedef struct {
    char name[FAT_LFN_MAX + 1];
    bool valid;
} lfn_t;

static void lfn_reset(lfn_t *l) { l->valid = false; l->name[0] = 0; }

static void lfn_take(lfn_t *l, const uint8_t *e) {
    static const uint8_t off[13] = { 1,3,5,7,9, 14,16,18,20,22,24, 28,30 };
    uint32_t seq = e[0] & 0x3fu;
    if (!seq || (seq - 1) * 13u >= FAT_LFN_MAX) { lfn_reset(l); return; }

    uint32_t base = (seq - 1) * 13u;
    for (uint32_t i = 0; i < 13 && base + i < FAT_LFN_MAX; i++) {
        uint16_t u = rd16(&e[off[i]]);
        // Anything outside ASCII becomes a question mark rather than a truncated
        // byte: a name that is visibly wrong is better than one that is silently
        // half right and matches something it should not.
        l->name[base + i] = (u == 0 || u == 0xffff) ? 0
                          : (u < 128 ? (char)u : '?');
    }
    if (e[0] & 0x40u) {
        uint32_t end = base + 13u;
        if (end > FAT_LFN_MAX) end = FAT_LFN_MAX;
        l->name[end] = 0;                 // for a name that exactly fills the last
    }
    l->valid = true;
}

// Long names are matched without regard to case, as every system that has them
// does. The short name beside them stays upper case and exactly matched, so both
// spellings of a file keep working.
static bool same_name_ci(const char *a, const char *b) {
    while (*a && *b) {
        char x = (*a >= 'A' && *a <= 'Z') ? (char)(*a + 32) : *a;
        char y = (*b >= 'A' && *b <= 'Z') ? (char)(*b + 32) : *b;
        if (x != y) return false;
        a++; b++;
    }
    return *a == *b;
}

// Look a name up in one directory. Shared by every read path, so the walk
// exists once rather than once per caller. The directory is a parameter now:
// the root is just the one whose cluster the boot sector names.
static uint32_t found_stamp;          // when the last one was changed

static bool find_entry(uint32_t dir_cluster, const char *name_83,
                       const char *want_long,
                       uint32_t *cluster_out, uint32_t *size_out, uint8_t *attr_out) {
    lfn_t lfn;
    lfn_reset(&lfn);

    while (dir_cluster < 0x0ffffff8) {
        for (uint32_t s = 0; s < sectors_per_cluster; s++) {
            if (!K->sd_read_block(cluster_to_lba(dir_cluster) + s, sector)) return false;
            for (int e = 0; e < 512; e += 32) {
                if (sector[e] == 0x00) return false;   // end of the directory
                if (sector[e] == 0xe5) { lfn_reset(&lfn); continue; }   // deleted
                if (sector[e + 11] == 0x0f) { lfn_take(&lfn, &sector[e]); continue; }

                // The fragments belong to the short entry that follows them, so
                // the match is made here and the accumulator cleared either way.
                bool hit = name_matches(&sector[e], name_83)
                        || (lfn.valid && want_long && same_name_ci(lfn.name, want_long));
                lfn_reset(&lfn);
                if (hit) {
                    *cluster_out = ((uint32_t)rd16(&sector[e + 20]) << 16) | rd16(&sector[e + 26]);
                    *size_out = rd32(&sector[e + 28]);
                    found_stamp = rd32(&sector[e + 22]);
                    if (attr_out) *attr_out = sector[e + 11];
                    return true;
                }
            }
        }
        dir_cluster = fat_next_cluster(dir_cluster);
    }
    return false;
}

// --- PATHS ----------------------------------------------------------------
// A path is resolved one component at a time, each lookup starting where the
// last one ended. "." stays put and ".." follows the entry FAT keeps for it --
// which holds zero in a directory whose parent is the root, since the root has
// no cluster number of its own in the eyes of a subdirectory.

static const char *skip_slashes(const char *p) {
    while (*p == '/') p++;
    return p;
}

// Copy one component out of the path and convert it to 8.3 form. Returns where
// the path continues, or 0 when the component is unusable.
//
// "." and ".." are spelled out here rather than left to the name converter,
// which looks for a stem before the dot, finds none, and calls the whole thing
// unusable. FAT stores them as a dot and ten spaces, and two dots and nine.
static const char *component_83(const char *p, char *out_11, char *raw_out) {
    char part[FAT_LFN_MAX + 1];
    uint32_t n = 0;
    while (*p && *p != '/' && n < sizeof(part) - 1) part[n++] = *p++;
    part[n] = 0;
    if (raw_out) {
        uint32_t i = 0;
        for (; part[i]; i++) raw_out[i] = part[i];
        raw_out[i] = 0;
    }
    while (*p && *p != '/') p++;              // a longer component is truncated

    if (part[0] == '.' && (part[1] == 0 || (part[1] == '.' && part[2] == 0))) {
        for (int i = 0; i < 11; i++) out_11[i] = ' ';
        out_11[0] = '.';
        if (part[1] == '.') out_11[1] = '.';
        out_11[11] = 0;
        return p;
    }
    // A component with no 8.3 form is not an error: it is a long name, and
    // raw_out carries it for find_entry to match. out_11 stays blank, which
    // matches nothing, so the two spellings cannot be confused.
    if (!ubiqos_fat_name_to_83(part, out_11) && !(raw_out && raw_out[0])) return 0;
    return p;
}

// Resolve a path that names a directory. An empty path, or one that is only
// slashes, is the root.
static bool resolve_dir(const char *path, uint32_t *dir_out) {
    uint32_t dir = root_cluster;
    const char *p = skip_slashes(path ? path : "");
    while (*p) {
        char name[12], raw[FAT_LFN_MAX + 1];
        const char *next = component_83(p, name, raw);
        if (!next) return false;
        if (name[0] == '.' && name[1] == ' ') {
            /* "." is where we already are */
        } else if (name[0] == '.' && name[1] == '.' && name[2] == ' ') {
            // The root has no ".." entry of its own, so failing to find one
            // means we are already at the top and stay there.
            uint32_t cl = 0, sz = 0; uint8_t attr = 0;
            if (find_entry(dir, name, 0, &cl, &sz, &attr))
                dir = cl ? cl : root_cluster;            // FAT writes zero for the root
        } else {
            uint32_t cl = 0, sz = 0; uint8_t attr = 0;
            if (!find_entry(dir, name, raw, &cl, &sz, &attr)) return false;
            if (!(attr & 0x10)) return false;            // a file cannot be walked through
            dir = cl;
        }
        p = skip_slashes(next);
    }
    *dir_out = dir;
    return true;
}

// Resolve everything but the last component, which is handed back in 8.3 form.
// "/docs/readme.txt" gives the cluster of docs and "README  TXT".
static bool resolve_parent(const char *path, uint32_t *dir_out, char *leaf_83,
                           char *leaf_long) {
    const char *p = path ? path : "";
    const char *last = p, *scan = p;
    while (*scan) { if (*scan == '/') last = scan + 1; scan++; }

    char parent[80];
    uint32_t n = 0;
    while (p + n < last && n < sizeof(parent) - 1) { parent[n] = p[n]; n++; }
    parent[n] = 0;

    if (!resolve_dir(parent, dir_out)) return false;
    if (leaf_long) {
        uint32_t i = 0;
        while (last[i] && i < FAT_LFN_MAX) { leaf_long[i] = last[i]; i++; }
        leaf_long[i] = 0;
    }
    // A leaf that has no 8.3 form at all -- ".wasm" has none -- is still a
    // perfectly good long name, so this is not the end of the lookup.
    return ubiqos_fat_name_to_83(last, leaf_83) || (leaf_long && leaf_long[0]);
}

int32_t ubiqos_fat_read_file(const char *name_83, uint8_t *buf, uint32_t max_len) {
    if (!mounted || !settle()) return -1;

    uint32_t file_cluster = 0, file_size = 0;
    if (!find_entry(root_cluster, name_83, 0, &file_cluster, &file_size, 0)) return -1;

    if (!file_cluster) return -1;
    if (file_size > max_len) return -2;

    uint32_t written = 0, cluster = file_cluster;
    while (cluster < 0x0ffffff8 && written < file_size) {
        for (uint32_t s = 0; s < sectors_per_cluster && written < file_size; s++) {
            if (!K->sd_read_block(cluster_to_lba(cluster) + s, sector)) return -1;
            for (uint32_t i = 0; i < 512 && written < file_size; i++) {
                buf[written++] = sector[i];
            }
        }
        cluster = fat_next_cluster(cluster);
    }
    return (int32_t)written;
}

bool ubiqos_fat_find_nth(const char *ext_3, uint32_t index, char *name_out) {
    if (!mounted) return false;

    uint32_t seen = 0;
    uint32_t dir_cluster = root_cluster;

    while (dir_cluster < 0x0ffffff8) {
        for (uint32_t s = 0; s < sectors_per_cluster; s++) {
            if (!K->sd_read_block(cluster_to_lba(dir_cluster) + s, sector)) return false;
            for (int e = 0; e < 512; e += 32) {
                if (sector[e] == 0x00) return false;      // end of the directory
                if (sector[e] == 0xe5) continue;          // deleted entry
                if (sector[e + 11] == 0x0f) continue;     // long-name fragment
                if (sector[e + 11] & 0x18) continue;      // directory or volume label
                // macOS puts AppleDouble files next to every file (._NAME),
                // whose short names also end in MOD. They are marked hidden and
                // should not even be read. The CRC check catches them otherwise,
                // but by then we have read 4 kB off the card for nothing.
                if (sector[e + 11] & 0x02) continue;      // hidden
                if (sector[e + 8] != (uint8_t)ext_3[0] ||
                    sector[e + 9] != (uint8_t)ext_3[1] ||
                    sector[e + 10] != (uint8_t)ext_3[2]) continue;
                if (seen++ != index) continue;
                for (int i = 0; i < 11; i++) name_out[i] = (char)sector[e + i];
                name_out[11] = 0;
                return true;
            }
        }
        dir_cluster = fat_next_cluster(dir_cluster);
    }
    return false;
}

// Read a slice of a file. cat cannot hold a whole file in a 4 kB process, so it
// asks for one piece at a time. The cluster chain is walked from the start on
// every call, which is quadratic over a large file -- acceptable while files are
// small, and the place to put a cursor if that stops being true.
// One named entry, which is what read_at already does before it reads -- the
// two helpers were here all along and nothing needed adding to find them.
int32_t ubiqos_fat_stat(const char *path, uint32_t *size_out) {
    found_stamp = 0;
    if (!mounted) return -1;
    if (size_out) *size_out = 0;
    if (!settle()) return -1;

    // The volume's own root has no directory entry to look up. It exists.
    const char *p = path ? path : "";
    if (!p[0] || (p[0] == '/' && !p[1])) return 0x10;

    uint32_t dir = 0; char name_83[12], leaf[FAT_LFN_MAX + 1];
    if (!resolve_parent(path, &dir, name_83, leaf)) return -1;

    uint32_t cluster = 0, file_size = 0; uint8_t attr = 0;
    if (!find_entry(dir, name_83, leaf, &cluster, &file_size, &attr)) return -1;
    if (size_out) *size_out = file_size;
    return (int32_t)attr;
}

// Reading a file used to cost more than reading the card. Every read_at call
// resolved the path from the root, walked the directory to find the entry, and
// then spooled the cluster chain from the file's first cluster to the offset it
// wanted -- and fat_next_cluster is an SD block read per link. cat asks in
// small pieces, so a 100 kB file took 391 calls, and call k spooled k/16
// clusters: about 4800 block reads of FAT to deliver 100 kB of data. Measured
// at 49 kB/s over four-bit SDIO, on a bus doing 1.5 MB/s underneath. The card
// was never the problem.
//
// So remember where the last read left off. One file, because reading is
// overwhelmingly sequential and a second file simply takes the slot.
static char     ra_path[64];       // as long as the open-file table's own
static bool     ra_valid;
static uint32_t ra_first, ra_size;
static uint32_t ra_index;                 // which link of the chain ra_cluster is
static uint32_t ra_cluster;

// Anything that moves data or entries around drops it. This is deliberately
// blunt: a stale cluster number reads the wrong sector and hands back another
// file's bytes, which is far worse than the walk it saves.
void ubiqos_fat_forget_read_cache(void) { ra_valid = false; }

// How much of the card is worth exposing: everything up to the end of the
// mounted volume, counted from block zero so the partition table comes with it.
// A host then sees what a card reader would show it and mounts it the same way.
bool ubiqos_fat_extent(uint32_t *first_block, uint32_t *block_count) {
    if (!mounted || !volume_sectors) return false;
    if (first_block) *first_block = volume_lba;
    if (block_count) *block_count = volume_lba + volume_sectors;
    return true;
}

static bool same_path(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

int32_t ubiqos_fat_read_at(const char *path, uint32_t offset, uint8_t *buf, uint32_t len) {
    if (!mounted) return -1;

    if (!ra_valid || !same_path(path, ra_path)) {
        if (!settle()) return -1;                        // it may be that very file
        uint32_t dir = 0; char name_83[12], leaf[FAT_LFN_MAX + 1];
        if (!resolve_parent(path, &dir, name_83, leaf)) return -1;

        uint32_t cluster = 0, file_size = 0; uint8_t attr = 0;
        if (!find_entry(dir, name_83, leaf, &cluster, &file_size, &attr)) return -1;
        if (attr & 0x10) return -1;                      // a directory is not readable

        uint32_t n = 0;
        while (path[n] && n < sizeof(ra_path) - 1) { ra_path[n] = path[n]; n++; }
        ra_path[n] = 0;
        ra_first = cluster; ra_size = file_size;
        ra_index = 0; ra_cluster = cluster;
        ra_valid = true;
    }

    uint32_t file_size = ra_size;
    if (offset >= file_size) return 0;                  // end of file
    if (len > file_size - offset) len = file_size - offset;

    // Forward from where the last read stopped, and only backwards from the
    // start -- which is what a seek to somewhere earlier costs, and no worse
    // than every call used to cost.
    const uint32_t bytes_per_cluster = sectors_per_cluster * 512;
    uint32_t want = offset / bytes_per_cluster;
    if (want < ra_index) { ra_index = 0; ra_cluster = ra_first; }
    while (ra_index < want) {
        ra_cluster = fat_next_cluster(ra_cluster);
        if (ra_cluster >= 0x0ffffff8) { ra_valid = false; return -1; }
        ra_index++;
    }
    uint32_t cluster = ra_cluster;

    uint32_t pos = offset % bytes_per_cluster, written = 0;
    while (cluster < 0x0ffffff8 && written < len) {
        for (uint32_t s = pos / 512; s < sectors_per_cluster && written < len; s++) {
            if (!K->sd_read_block(cluster_to_lba(cluster) + s, sector)) return -1;
            for (uint32_t i = pos % 512; i < 512 && written < len; i++) buf[written++] = sector[i];
            pos = 0;
        }
        pos = 0;
        cluster = fat_next_cluster(cluster);
    }
    return (int32_t)written;
}

// Enumerate the root directory. Unlike ubiqos_fat_find_nth this filters on
// nothing: ls should show what is on the card, not what the module loader cares
// about. Hidden entries stay out, which is both what ls does without -a and
// what keeps macOS AppleDouble files off the listing.
int32_t ubiqos_fat_stat_nth(const char *dirpath, uint32_t index,
                            char *name_out, uint32_t *size_out) {
    if (!mounted || !settle()) return -1;

    uint32_t seen = 0, dir_cluster = 0;
    if (!resolve_dir(dirpath, &dir_cluster)) return -1;

    lfn_t lfn;
    lfn_reset(&lfn);

    while (dir_cluster < 0x0ffffff8) {
        for (uint32_t s = 0; s < sectors_per_cluster; s++) {
            if (!K->sd_read_block(cluster_to_lba(dir_cluster) + s, sector)) return -1;
            for (int e = 0; e < 512; e += 32) {
                if (sector[e] == 0x00) return -1;         // end of the directory
                if (sector[e] == 0xe5) { lfn_reset(&lfn); continue; }
                if (sector[e + 11] == 0x0f) { lfn_take(&lfn, &sector[e]); continue; }
                if (sector[e + 11] & 0x08) { lfn_reset(&lfn); continue; }   // volume label
                if (sector[e + 11] & 0x02) { lfn_reset(&lfn); continue; }   // hidden
                bool have_long = lfn.valid && lfn.name[0];
                char kept[FAT_LFN_MAX + 1];
                if (have_long) { uint32_t i = 0; for (; lfn.name[i]; i++) kept[i] = lfn.name[i]; kept[i] = 0; }
                lfn_reset(&lfn);
                if (seen++ != index) continue;

                // The long name if the file has one, and the 8.3 name if not --
                // callers get a name they can hand straight back to open, which
                // is the only kind worth returning.
                if (have_long) {
                    uint32_t i = 0;
                    for (; kept[i] && i < UBIQOS_DIRNAME_MAX - 1; i++) name_out[i] = kept[i];
                    name_out[i] = 0;
                } else {
                    for (int i = 0; i < 11; i++) name_out[i] = (char)sector[e + i];
                    name_out[11] = 0;
                }
                *size_out = rd32(&sector[e + 28]);
                found_stamp = rd32(&sector[e + 22]);
                return (int32_t)(uint8_t)sector[e + 11];
            }
        }
        dir_cluster = fat_next_cluster(dir_cluster);
    }
    return -1;
}

// Turn a name as a person types it into the raw 8.3 form the directory holds:
// "readme.txt" becomes "README  TXT". Without this every utility would have to
// know how FAT pads names, which is the filesystem's business and not theirs.
// False when the name has no 8.3 form at all, and out_11 is then left blank
// rather than half filled.
//
// This used to truncate: a stem past eight characters simply lost its tail, and
// so did an extension past three. That is how "hibouair&" -- a mistyped command,
// with the ampersand meant for the shell -- became "HIBOUAIR" and ran
// hibouair.mod. A typo started the right program for the wrong reason, and the
// only sign of it was the loader saying "Loaded hibouair& from /sd".
//
// A partial name must never match, because a match is an identity. Callers that
// have the name as the user typed it fall back to it -- resolve_parent hands
// back both spellings and find_entry tries each -- and callers that do not, the
// module loader among them, get the refusal they should have had.
bool ubiqos_fat_name_to_83(const char *user, char *out_11) {
    for (int i = 0; i < 11; i++) out_11[i] = ' ';
    out_11[11] = 0;

    const char *dot = 0;
    for (const char *q = user; *q; q++) if (*q == '.') dot = q;

    uint32_t stem = dot ? (uint32_t)(dot - user) : 0;
    if (!dot) { const char *q = user; while (*q) q++; stem = (uint32_t)(q - user); }
    uint32_t ext = 0;
    if (dot) { const char *q = dot + 1; while (*q) { ext++; q++; } }

    if (!stem || stem > 8 || ext > 3) return false;

    // One dot only. "a.b.c" has no short form either, and silently taking the
    // last of them would be the same kind of guess.
    for (const char *q = user; *q; q++)
        if (*q == '.' && q != dot) return false;

    for (uint32_t i = 0; i < stem; i++) {
        char c = user[i];
        out_11[i] = (c >= 'a' && c <= 'z') ? (char)(c - 'a' + 'A') : c;
    }
    for (uint32_t j = 0; j < ext; j++) {
        char c = dot[1 + j];
        out_11[8 + j] = (c >= 'a' && c <= 'z') ? (char)(c - 'a' + 'A') : c;
    }
    return true;
}

// --- WRITING --------------------------------------------------------------
// Everything below can destroy the volume if it is wrong, so it is deliberately
// literal: no cached FAT sectors, no deferred writes, every change on the card
// before the next step begins. Slow, and easy to reason about when a file comes
// back wrong.

static void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

// What fatbuf has that the card has not, in every copy of the FAT. Updating only
// the first leaves the volume inconsistent, and whether that matters depends on
// which copy the next reader trusts -- so it is not a corner to cut.
static bool fat_flush(void) {
    if (!fat_dirty) return true;
    fat_dirty = false;
    if (walk_lba == fatbuf_lba) walk_lba = UINT32_MAX;
    for (uint32_t f = 0; f < num_fats; f++) {
        if (!K->sd_write_block(fatbuf_lba + f * sectors_per_fat, fatbuf)) {
            // It says something the card may not, so it is no longer taken as
            // the card's copy; and the operation this belongs to has failed,
            // whoever notices.
            fatbuf_lba = UINT32_MAX;
            fat_failed = true;
            return false;
        }
    }
    return true;
}

static bool fat_load(uint32_t lba) {
    if (lba == fatbuf_lba) return true;
    if (!fat_flush()) return false;
    if (!K->sd_read_block(lba, fatbuf)) { fatbuf_lba = UINT32_MAX; return false; }
    fatbuf_lba = lba;
    return true;
}

// Every operation that changes the FAT ends here.
static bool fat_done(bool ok) {
    const bool flushed = fat_flush() && !fat_failed;
    fat_failed = false;
    return ok && flushed;
}

// Tell the card what it is owed about the file being written. This uses `sector`,
// so it comes first in whatever wants it.
static bool settle(void) {
    if (!file.owed) return fat_flush();
    file.owed = false;
    file.bytes = 0;
    bool ok = fat_flush() && K->sd_read_block(file.lba, sector);
    if (ok) {
        uint8_t *e = &sector[file.off];
        wr16(e + 20, (uint16_t)(file.first >> 16));
        wr16(e + 26, (uint16_t)(file.first & 0xffff));
        wr32(e + 28, file.size);
        e[11] = 0x20;                                    // archive, an ordinary file
        stamp(e, to_stamp(K->clock_utc()));
        ok = K->sd_write_block(file.lba, sector);
    }
    if (!ok) file.on = false;
    return ok;
}

// And then forget it, before anything that may move it.
static bool let_go(void) {
    const bool ok = settle();
    file.on = false;
    return ok;
}

// For the file server: at once, or only if it has waited long enough. Says
// whether something is still owed, and so whether to come back.
bool ubiqos_fat_settle(bool now) {
    if (now || (file.owed && K->time_us() - file.since > OWED_US)) settle();
    return file.owed || fat_dirty;
}

static uint32_t fat_get(uint32_t cluster) {
    const uint32_t offset = cluster * 4;
    if (!fat_load(fat_start_lba + offset / 512)) return 0x0fffffff;
    return rd32(&fatbuf[offset % 512]) & 0x0fffffff;
}

// One entry, in fatbuf; see fat_dirty.
static bool fat_put(uint32_t cluster, uint32_t value) {
    const uint32_t offset = cluster * 4;
    if (!fat_load(fat_start_lba + offset / 512)) return false;
    // The top four bits are reserved and must be preserved, not overwritten.
    const uint32_t old = rd32(&fatbuf[offset % 512]);
    wr32(&fatbuf[offset % 512], (old & 0xf0000000u) | (value & 0x0fffffffu));
    fat_dirty = true;
    return true;
}

// First free cluster, marked as end-of-chain so a second call cannot hand out
// the same one. Returns 0 when the volume is full.
static uint32_t fat_alloc(void) {
    const uint32_t end = cluster_count + 2;
    if (alloc_hint < 2 || alloc_hint >= end) alloc_hint = 2;
    uint32_t c = alloc_hint;
    for (uint32_t n = 0; n < cluster_count; n++) {
        if (fat_get(c) == 0) {
            if (!fat_put(c, 0x0ffffff8)) return 0;
            alloc_hint = c + 1;
            return c;
        }
        c = c + 1 < end ? c + 1 : 2;      // round to the start, for freed ones
    }
    return 0;
}

static void fat_free_chain(uint32_t cluster) {
    while (cluster >= 2 && cluster < 0x0ffffff8) {
        uint32_t next = fat_get(cluster);
        if (!fat_put(cluster, 0)) return;
        cluster = next;
    }
}

// Locate a directory entry and say where on the card it lives, so the size and
// starting cluster can be written back after the data is on disk.
// --- DIRECTORY ENTRIES, COUNTED FROM THE START ----------------------------
// A file with a long name occupies several consecutive entries: the fragments
// of its name and then the short entry they belong to. That run can straddle a
// sector and can straddle a cluster, so nothing here may hold on to an (lba,
// offset) pair and step it forward by hand.
//
// Instead an entry is addressed by its number counted from the start of the
// directory, and dir_at walks to it. Several walks where one would do, and every
// one of them obviously correct -- the trade this half of the file makes
// everywhere, for the reason at the top of it.
//
// fat_get, never fat_next_cluster: the latter reads the FAT into `sector`, which
// is where the directory entry being worked on is sitting.
static bool dir_at(uint32_t dir_cluster, uint32_t index,
                   uint32_t *lba_out, uint32_t *off_out) {
    const uint32_t per_sector = 512 / 32;
    while (dir_cluster >= 2 && dir_cluster < 0x0ffffff8) {
        uint32_t per_cluster = sectors_per_cluster * per_sector;
        if (index < per_cluster) {
            *lba_out = cluster_to_lba(dir_cluster) + index / per_sector;
            *off_out = (index % per_sector) * 32;
            return true;
        }
        index -= per_cluster;
        dir_cluster = fat_get(dir_cluster);
    }
    return false;
}

// Every fragment carries this, computed over the eleven bytes of the short name
// it belongs to. It is what ties a run of fragments to its entry: a system that
// finds the checksum disagreeing knows the long name is stale and falls back to
// the short one. Getting it wrong does not corrupt anything, it just means
// nothing else will ever show the long name.
static uint8_t lfn_checksum(const uint8_t *name_83) {
    uint8_t sum = 0;
    for (int i = 0; i < 11; i++)
        sum = (uint8_t)(((sum & 1u) << 7) + (sum >> 1) + name_83[i]);
    return sum;
}

// Whether a name needs fragments at all.
//
// Lowercase deliberately does not count. A short name is stored upper case and
// this filesystem's listing lowercases it on the way out, so "readme.txt" comes
// back as it went in -- and writing fragments for every file would double the
// size of every directory to preserve something already preserved. What needs
// them is a name FAT genuinely cannot hold: a stem past eight, an extension
// past three, more than one dot, or a character 8.3 has no room for.
static bool needs_lfn(const char *name) {
    const char *dot = 0;
    for (const char *p = name; *p; p++) if (*p == '.') dot = p;

    uint32_t stem = 0, ext = 0;
    for (const char *p = name; *p; p++) {
        char c = *p;
        if (c == '.') { if (p != dot) return true; continue; }
        if (c == ' ' || c == '+' || c == ',' || c == ';' ||
            c == '=' || c == '[' || c == ']') return true;
        if ((unsigned char)c < 0x20 || (unsigned char)c > 0x7e) return true;
        if (dot && p > dot) ext++; else stem++;
    }
    return stem == 0 || stem > 8 || ext > 3;
}

static char short_char(char c) {
    if (c >= 'a' && c <= 'z') return (char)(c - 'a' + 'A');
    if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) return c;
    if (c == '-' || c == '_' || c == '~' || c == '!' || c == '#' ||
        c == '$' || c == '%' || c == '&' || c == '@' || c == '^') return c;
    return '_';
}

// The 8.3 alias, "PROGRA~1" fashion. Every long name must have one, because it
// is what the rest of the volume identifies the file by -- the fragments are
// decoration on top of an ordinary entry.
//
// The tail eats into the stem rather than being added to it. Eight characters
// is eight characters, and a name built past that is a name another system will
// not agree with.
static void short_from_long(const char *name, uint32_t tail, char *out_11) {
    for (int i = 0; i < 11; i++) out_11[i] = ' ';
    out_11[11] = 0;

    const char *dot = 0;
    for (const char *p = name; *p; p++) if (*p == '.') dot = p;

    char digits[6];
    uint32_t nd = 0, t = tail;
    do { digits[nd++] = (char)('0' + t % 10); t /= 10; } while (t && nd < sizeof(digits));

    uint32_t room = (nd + 1 < 8) ? 8 - (nd + 1) : 1;
    uint32_t i = 0;
    for (const char *p = name; *p && i < room; p++) {
        if (dot && p >= dot) break;
        if (*p == ' ' || *p == '.') continue;
        out_11[i++] = short_char(*p);
    }
    out_11[i++] = '~';
    while (nd && i < 8) out_11[i++] = digits[--nd];

    if (dot) {
        uint32_t j = 0;
        for (const char *p = dot + 1; *p && j < 3; p++) out_11[8 + j++] = short_char(*p);
    }
}

// Find an entry by either spelling, and say where its whole run begins.
//
// first_idx is what deletion needs: the first fragment, or the short entry
// itself when there are none. The accumulator is cleared at every short entry
// whether it matched or not, because a fragment left over from one file must
// never be read as part of another's name.
static bool dir_find(uint32_t dir_cluster, const char *name_83, const char *want_long,
                     uint32_t *lba_out, uint32_t *off_out,
                     uint32_t *first_idx, uint32_t *short_idx) {
    lfn_t lfn;
    lfn_reset(&lfn);
    uint32_t index = 0, run_start = 0;
    bool in_run = false;

    while (dir_cluster >= 2 && dir_cluster < 0x0ffffff8) {
        for (uint32_t s = 0; s < sectors_per_cluster; s++) {
            uint32_t lba = cluster_to_lba(dir_cluster) + s;
            if (!K->sd_read_block(lba, sector)) return false;
            for (uint32_t e = 0; e < 512; e += 32, index++) {
                if (sector[e] == 0x00) return false;
                if (sector[e] == 0xe5) { lfn_reset(&lfn); in_run = false; continue; }
                if (sector[e + 11] == 0x0f) {
                    if (!in_run) { run_start = index; in_run = true; }
                    lfn_take(&lfn, &sector[e]);
                    continue;
                }
                bool hit = name_matches(&sector[e], name_83)
                        || (lfn.valid && want_long && same_name_ci(lfn.name, want_long));
                if (hit) {
                    // Guarded like the two below, which they always were. A
                    // caller that only wants to know whether a name exists has
                    // no use for the position, and passing null for it should
                    // not be a null write -- rename's existence check did
                    // exactly that and was one taken branch away from a fault.
                    if (lba_out) *lba_out = lba;
                    if (off_out) *off_out = e;
                    if (short_idx) *short_idx = index;
                    if (first_idx) *first_idx = in_run ? run_start : index;
                    return true;                 // `sector` still holds this entry
                }
                lfn_reset(&lfn);
                in_run = false;
            }
        }
        dir_cluster = fat_get(dir_cluster);
    }
    return false;
}

static bool dir_locate(uint32_t dir_cluster, const char *name_83,
                       uint32_t *lba_out, uint32_t *off_out) {
    return dir_find(dir_cluster, name_83, 0, lba_out, off_out, 0, 0);
}

// A short name no other entry in this directory holds. Windows does exactly
// this, and for the same reason: the alias has to be unique or two files answer
// to one name.
static bool unique_short(uint32_t dir_cluster, const char *name, char *out_11) {
    for (uint32_t n = 1; n < 1000; n++) {
        short_from_long(name, n, out_11);
        uint32_t lba, off;
        if (!dir_locate(dir_cluster, out_11, &lba, &off)) return true;
    }
    return false;
}

// Enough consecutive free entries for a whole run. A free entry is a deleted one
// or the never-used one that ends the directory, and everything past that is
// free too -- so a run that reaches the end simply continues into the cluster
// added here.
static bool dir_alloc_run(uint32_t dir_cluster, uint32_t count, uint32_t *first_idx) {
    uint32_t index = 0, run = 0, run_start = 0;
    uint32_t last = dir_cluster;

    while (dir_cluster >= 2 && dir_cluster < 0x0ffffff8) {
        for (uint32_t s = 0; s < sectors_per_cluster; s++) {
            if (!K->sd_read_block(cluster_to_lba(dir_cluster) + s, sector)) return false;
            for (uint32_t e = 0; e < 512; e += 32, index++) {
                if (sector[e] != 0x00 && sector[e] != 0xe5) { run = 0; continue; }
                if (!run) run_start = index;
                if (++run == count) { *first_idx = run_start; return true; }
            }
        }
        last = dir_cluster;
        dir_cluster = fat_get(dir_cluster);
    }

    uint32_t fresh = fat_alloc();
    if (!fresh || !fat_put(last, fresh)) return false;
    for (int i = 0; i < 512; i++) sector[i] = 0;
    for (uint32_t s = 0; s < sectors_per_cluster; s++) {
        if (!K->sd_write_block(cluster_to_lba(fresh) + s, sector)) return false;
    }
    *first_idx = run ? run_start : index;
    return true;
}

// The fragments, written where dir_alloc_run said they fit.
//
// They lie on the card in reverse: the fragment holding the END of the name is
// stored first, marked with 0x40, and the one holding the beginning sits right
// before the short entry. Thirteen UTF-16 units each, at three separate offsets,
// because the fields had to fit around a layout that was already fixed.
//
// After the name's last character comes one 0x0000 and then 0xffff to the end of
// the fragment. A name that exactly fills its last fragment gets neither, which
// is why the terminator is written by position rather than after the loop.
static bool dir_write_lfn(uint32_t dir_cluster, uint32_t first_idx,
                          const char *name, const char *short_11, uint32_t frags) {
    static const uint8_t off[13] = { 1,3,5,7,9, 14,16,18,20,22,24, 28,30 };
    uint8_t sum = lfn_checksum((const uint8_t *)short_11);

    uint32_t len = 0;
    while (name[len]) len++;

    for (uint32_t k = 0; k < frags; k++) {
        uint32_t seq = frags - k;                  // what lands at first_idx + k
        uint32_t lba, o;
        if (!dir_at(dir_cluster, first_idx + k, &lba, &o)) return false;
        if (!K->sd_read_block(lba, sector)) return false;

        uint8_t *e = &sector[o];
        for (int i = 0; i < 32; i++) e[i] = 0;
        e[0]  = (uint8_t)(seq | (k == 0 ? 0x40u : 0u));
        e[11] = 0x0f;
        e[13] = sum;

        uint32_t base = (seq - 1) * 13u;
        for (uint32_t i = 0; i < 13; i++) {
            uint32_t at = base + i;
            uint16_t u = (at < len) ? (uint16_t)(uint8_t)name[at]
                       : (at == len) ? 0u : 0xffffu;
            wr16(&e[off[i]], u);
        }
        if (!K->sd_write_block(lba, sector)) return false;
    }
    return true;
}

// Delete a whole run, fragments first and the short entry last.
//
// The order is the safe one. Stopping halfway leaves the short entry intact and
// the file reachable under its 8.3 name, which is untidy and harmless. The other
// way round would leave fragments with no entry of their own, and the next file
// created in those slots would wear the dead file's name.
static bool dir_erase_run(uint32_t dir_cluster, uint32_t first, uint32_t last) {
    for (uint32_t i = first; i <= last; i++) {
        uint32_t lba, off;
        if (!dir_at(dir_cluster, i, &lba, &off)) return false;
        if (!K->sd_read_block(lba, sector)) return false;
        sector[off] = 0xe5;
        if (!K->sd_write_block(lba, sector)) return false;
    }
    return true;
}

// Make the entry for a new name: the fragments if it needs them, then the short
// entry, which the caller fills in and writes. Hands back where that entry is.
//
// The short entry goes last on purpose. Fragments followed by nothing are
// skipped by every reader; a short entry followed by nothing is a file.
static bool dir_create(uint32_t dir_cluster, const char *name_83, const char *leaf_long,
                       uint32_t *lba_out, uint32_t *off_out) {
    char short_11[12];
    uint32_t frags = 0;

    if (leaf_long && leaf_long[0] && needs_lfn(leaf_long)) {
        uint32_t len = 0;
        while (leaf_long[len]) len++;
        frags = (len + 12) / 13;
        if (!unique_short(dir_cluster, leaf_long, short_11)) return false;
    } else {
        for (int i = 0; i < 12; i++) short_11[i] = name_83[i];
    }

    uint32_t first = 0;
    if (!dir_alloc_run(dir_cluster, frags + 1, &first)) return false;
    if (frags && !dir_write_lfn(dir_cluster, first, leaf_long, short_11, frags)) return false;

    if (!dir_at(dir_cluster, first + frags, lba_out, off_out)) return false;
    if (!K->sd_read_block(*lba_out, sector)) return false;
    for (int i = 0; i < 11; i++) sector[*off_out + i] = (uint8_t)short_11[i];
    for (int i = 11; i < 32; i++) sector[*off_out + i] = 0;
    stamp_new(&sector[*off_out]);
    return true;
}

static bool remove_file(const char *path) {
    ubiqos_fat_forget_read_cache();
    if (!mounted) return false;

    uint32_t dir = 0; char name_83[12], leaf[FAT_LFN_MAX + 1];
    if (!resolve_parent(path, &dir, name_83, leaf)) return false;

    uint32_t lba, off, first, last;
    if (!dir_find(dir, name_83, leaf, &lba, &off, &first, &last)) return false;
    if (sector[off + 11] & 0x10) return false;          // a directory, not a file

    uint32_t cluster = ((uint32_t)rd16(&sector[off + 20]) << 16) | rd16(&sector[off + 26]);

    // The entries go first, all of them. If the power fails between this and the
    // next line, a directory that no longer names the file leaks clusters; the
    // other order would leave a name pointing at clusters handed to somebody
    // else. Within the run, fragments before the short entry -- see dir_erase_run.
    if (!dir_erase_run(dir, first, last)) return false;

    fat_free_chain(cluster);
    return true;
}

bool ubiqos_fat_remove(const char *path) { return let_go() && fat_done(remove_file(path)); }

// Give a file another name, which on FAT is an edit of two directory entries
// and touches no data at all: the name lives in the entry and the contents live
// in a cluster chain the entry points at. Copying and deleting would move every
// byte through this machine to achieve the same thing.
//
// It works across directories on this volume for the same reason -- the chain
// does not care which directory names it -- so this is mv as well as rename.
//
// The order is: create the new entry, copy the chain and size into it, then
// erase the old one. A power failure between them leaves two names for one
// chain, which fsck resolves and which the card survives. The other order would
// leave the clusters allocated with nothing naming them, and the file is then
// gone -- so this order risks a duplicate and the other risks the data. See the
// same argument the other way round in ubiqos_fat_remove, where erasing first
// is right because there is no second name to be had.
static bool rename_entry(const char *from, const char *to) {
    ubiqos_fat_forget_read_cache();
    if (!mounted) return false;

    uint32_t src_dir = 0; char src_83[12], src_leaf[FAT_LFN_MAX + 1];
    if (!resolve_parent(from, &src_dir, src_83, src_leaf)) return false;

    uint32_t lba, off, first, last;
    if (!dir_find(src_dir, src_83, src_leaf, &lba, &off, &first, &last)) return false;

    // Everything the new entry has to carry, taken before anything is written:
    // dir_create reuses the same sector buffer, so reading these afterwards
    // would read whatever it left there.
    // That is all that comes after the name: the attributes, the times, which a new
    // name does not change, the first cluster and the length. Not byte 12, which
    // says how the old name was to be shown.
    uint8_t kept[21];
    for (int i = 0; i < 21; i++) kept[i] = sector[off + 11 + i];
    kept[1] = 0;

    uint32_t dst_dir = 0; char dst_83[12], dst_leaf[FAT_LFN_MAX + 1];
    if (!resolve_parent(to, &dst_dir, dst_83, dst_leaf)) return false;

    // A destination that exists is refused rather than replaced. Overwriting
    // would have to free the destination's chain, and doing that before the
    // rename has succeeded is how one loses two files instead of renaming one.
    if (dir_find(dst_dir, dst_83, dst_leaf, 0, 0, 0, 0)) return false;

    uint32_t dst_lba, dst_off;
    if (!dir_create(dst_dir, dst_83, dst_leaf, &dst_lba, &dst_off)) return false;

    // dir_create leaves the new entry IN `sector`, with the name written and
    // the rest zeroed, and deliberately does not write it back: the caller
    // fills in what only it knows and writes once. ubiqos_fat_write_at does
    // exactly that.
    //
    // Re-reading the sector here threw the name away. What was written back was
    // an entry whose first byte is zero, which every reader takes as the end of
    // the directory -- so the destination never appeared, the source had
    // already been erased, and every call in the chain returned true. That cost
    // a file, and the comment above about which order is safe was beside the
    // point: the order was right and the buffer was wrong.
    for (int i = 0; i < 21; i++) sector[dst_off + 11 + i] = kept[i];
    if (!fat_flush() || !K->sd_write_block(dst_lba, sector)) return false;

    // And only now does the old name go. dir_find is repeated because the
    // sector buffer has been used since, and the run it found is what tells
    // this how many entries a long name occupied.
    if (!dir_find(src_dir, src_83, src_leaf, &lba, &off, &first, &last)) return false;
    return dir_erase_run(src_dir, first, last);
}

bool ubiqos_fat_rename(const char *from, const char *to) { return let_go() && fat_done(rename_entry(from, to)); }

// The next cluster of a file being written, which is a new one where it ends.
static bool next_or_new(uint32_t *cluster) {
    uint32_t next = fat_get(*cluster);
    if (next >= 0x0ffffff8) {
        next = fat_alloc();
        if (!next || !fat_put(*cluster, next)) return false;
    }
    *cluster = next;
    return true;
}

// Write a slice of a file, creating it and extending it as needed. The mirror of
// ubiqos_fat_read_at, and for the same reason: a process has 4 kB for data and
// stack, so a utility streams rather than holding a file in memory.
static int32_t write_file(const char *path, uint32_t offset,
                          const uint8_t *buf, uint32_t len) {
    if (!mounted) return -1;

    if (!file.on || !same_path(path, file.path)) {
        if (!let_go()) return -1;
        uint32_t dir = 0; char name_83[12], leaf[FAT_LFN_MAX + 1];
        if (!resolve_parent(path, &dir, name_83, leaf)) return -1;

        uint32_t lba, off;
        if (dir_find(dir, name_83, leaf, &lba, &off, 0, 0)) {
            if (sector[off + 11] & 0x10) return -1;         // a directory
            file.first = ((uint32_t)rd16(&sector[off + 20]) << 16) | rd16(&sector[off + 26]);
            file.size = rd32(&sector[off + 28]);
        } else {
            if (!dir_create(dir, name_83, leaf, &lba, &off)) return -1;
            file.first = file.size = 0;
            if (!fat_flush() || !K->sd_write_block(lba, sector)) return -1;
        }
        file.lba = lba;
        file.off = off;
        file.index = 0;
        file.cluster = file.first;
        file.bytes = 0;
        uint32_t n = 0;
        while (path[n] && n < sizeof(file.path) - 1) { file.path[n] = path[n]; n++; }
        file.path[n] = 0;
        file.on = true;
    }

    // Writing nothing is how an empty file is made: the entry above, no
    // cluster, size zero -- which is what FAT means by an empty file. It was
    // refused until 22 Nov 2026, so an open with O_CREAT made nothing until the
    // first byte, an empty file could not exist at all, and Finder, which
    // makes every new file empty first and fills it after, could not make any.
    if (!len) return 0;

    const uint32_t bytes_per_cluster = sectors_per_cluster * 512;
    if (!file.owed) file.since = K->time_us();

    // What the reader remembers of this file is no longer so. Of another it is:
    // nothing here moves one.
    if (!ra_first || ra_first == file.first) ubiqos_fat_forget_read_cache();

    if (!file.first) {
        file.cluster = fat_alloc();
        if (!file.cluster) return -1;
        file.first = file.cluster;
        file.index = 0;
        file.owed = true;
    }

    // Walk to the cluster holding `offset`, growing the chain where it ends. On
    // from where the last write was, or else from the start.
    if (offset / bytes_per_cluster < file.index) { file.index = 0; file.cluster = file.first; }
    for (; file.index < offset / bytes_per_cluster; file.index++)
        if (!next_or_new(&file.cluster)) return -1;

    uint32_t s = offset % bytes_per_cluster / 512, skip = offset % 512, written = 0;
    while (written < len) {
        if (s == sectors_per_cluster) {
            if (!next_or_new(&file.cluster)) return -1;
            file.index++;
            s = 0;
        }
        const uint32_t dlba = cluster_to_lba(file.cluster) + s++;

        // Read before write: a partial sector must keep the bytes around it.
        if (skip || len - written < 512) {
            if (!K->sd_read_block(dlba, sector)) return -1;
            for (uint32_t i = skip; i < 512 && written < len; i++) sector[i] = buf[written++];
            skip = 0;
            if (!K->sd_write_block(dlba, sector)) return -1;
            continue;
        }

        // Whole ones have nothing to keep, and go from the caller's buffer, as
        // many at a time as follow each other on the card.
        uint32_t run = 1;
        while (len - written >= (run + 1) * 512) {
            if (s == sectors_per_cluster) {
                const uint32_t was = file.cluster;
                if (!next_or_new(&file.cluster)) return -1;
                file.index++;
                s = 0;
                if (file.cluster != was + 1) break;
            }
            run++;
            s++;
        }
        if (!K->sd_write_blocks(dlba, buf + written, run)) return -1;
        written += run * 512;
    }

    // The length is the last thing the card is told, so a file only ever claims
    // bytes that are already there -- and clusters that are already its own. And
    // with it when, which is news even if the length is not.
    if (offset + len > file.size) file.size = offset + len;
    file.owed = true;
    file.bytes += len;
    return (int32_t)len;
}

int32_t ubiqos_fat_write_at(const char *path, uint32_t offset, const uint8_t *buf, uint32_t len) {
    int32_t n = write_file(path, offset, buf, len);
    if (n < 0 || file.bytes >= OWED_BYTES || strlen(path) >= sizeof(file.path)) {
        // What went before this is good, and what the FAT was given for the rest
        // belongs to the file, if not to its length.
        if (!let_go()) n = -1;
        return fat_done(n >= 0) ? n : -1;
    }
    ubiqos_fat_settle(false);
    if (!fat_failed && file.on) return n;
    fat_failed = file.on = file.owed = false;
    return -1;
}

// Make a directory. A new cluster is zeroed, given its own "." and "..", and
// only then named in the parent -- so a half-made directory is never reachable.
//
// The ".." of a directory whose parent is the root holds zero, not the root's
// cluster number. FAT has said so since the beginning, and resolve_dir turns it
// back into root_cluster on the way up.
static bool make_dir(const char *path) {
    ubiqos_fat_forget_read_cache();
    if (!mounted) return false;

    uint32_t dir = 0;
    char name_83[12], leaf[FAT_LFN_MAX + 1];
    if (!resolve_parent(path, &dir, name_83, leaf)) return false;

    uint32_t lba, off;
    if (dir_find(dir, name_83, leaf, &lba, &off, 0, 0)) return false;   // taken

    uint32_t fresh = fat_alloc();
    if (!fresh) return false;

    for (int i = 0; i < 512; i++) sector[i] = 0;
    for (uint32_t s = 0; s < sectors_per_cluster; s++) {
        if (!K->sd_write_block(cluster_to_lba(fresh) + s, sector)) return false;
    }

    for (int i = 0; i < 11; i++) { sector[i] = ' '; sector[32 + i] = ' '; }
    sector[0] = '.';
    sector[11] = 0x10;
    wr16(&sector[20], (uint16_t)(fresh >> 16));
    wr16(&sector[26], (uint16_t)(fresh & 0xffff));
    sector[32] = '.'; sector[33] = '.';
    sector[32 + 11] = 0x10;
    stamp_new(&sector[0]);
    stamp_new(&sector[32]);
    uint32_t up = (dir == root_cluster) ? 0 : dir;
    wr16(&sector[32 + 20], (uint16_t)(up >> 16));
    wr16(&sector[32 + 26], (uint16_t)(up & 0xffff));
    if (!K->sd_write_block(cluster_to_lba(fresh), sector)) return false;

    if (!dir_create(dir, name_83, leaf, &lba, &off)) return false;
    sector[off + 11] = 0x10;
    wr16(&sector[off + 20], (uint16_t)(fresh >> 16));
    wr16(&sector[off + 26], (uint16_t)(fresh & 0xffff));
    return fat_flush() && K->sd_write_block(lba, sector);
}

bool ubiqos_fat_mkdir(const char *path) { return let_go() && fat_done(make_dir(path)); }

// Remove a directory, provided it is empty. "Empty" means nothing in it but its
// own "." and "..", which every directory has and neither of which counts.
//
// The entry is deleted before the clusters are freed, the same order as for a
// file: the other way round would leave a name pointing at clusters that had
// been handed to somebody else.
static bool remove_dir(const char *path) {
    ubiqos_fat_forget_read_cache();
    if (!mounted) return false;

    uint32_t dir = 0;
    char name_83[12], leaf[FAT_LFN_MAX + 1];
    if (!resolve_parent(path, &dir, name_83, leaf)) return false;
    if (name_83[0] == '.') return false;              // never "." or ".."

    uint32_t lba, off, first, last;
    if (!dir_find(dir, name_83, leaf, &lba, &off, &first, &last)) return false;
    if (!(sector[off + 11] & 0x10)) return false;     // a file, not a directory

    uint32_t cluster = ((uint32_t)rd16(&sector[off + 20]) << 16) | rd16(&sector[off + 26]);
    if (cluster < 2 || cluster == root_cluster) return false;

    bool empty = true, done = false;
    uint32_t c = cluster;
    while (!done && c >= 2 && c < 0x0ffffff8) {
        for (uint32_t s = 0; s < sectors_per_cluster && !done; s++) {
            if (!K->sd_read_block(cluster_to_lba(c) + s, sector)) return false;
            for (int e = 0; e < 512; e += 32) {
                if (sector[e] == 0x00) { done = true; break; }   // end of the directory
                if (sector[e] == 0xe5) continue;                 // deleted
                if (sector[e + 11] == 0x0f) continue;            // long-name fragment
                if (sector[e] == '.') continue;                  // "." and ".."
                empty = false;
                done = true;
                break;
            }
        }
        if (done) break;
        c = fat_next_cluster(c);
    }
    if (!empty) return false;

    if (!dir_erase_run(dir, first, last)) return false;

    fat_free_chain(cluster);
    return true;
}

bool ubiqos_fat_rmdir(const char *path) { return let_go() && fat_done(remove_dir(path)); }

// One entry, or the nth of a directory, and when it was changed.
static int32_t fat_info(const char *path, uint32_t index, char *name_out, uint32_t *size_out, uint32_t *mtime_out) {
    const int32_t attr = index == UBIQOS_FS_ITSELF ? ubiqos_fat_stat(path, size_out)
                                                   : ubiqos_fat_stat_nth(path, index, name_out, size_out);
    *mtime_out = attr < 0 ? 0 : from_stamp(found_stamp);
    return attr;
}

// Change only that. What the file is owed goes first, or the next quiet moment
// would put today's date over this one.
static bool fat_touch(const char *path, uint32_t utc) {
    if (!mounted || !settle()) return false;
    const uint32_t when = to_stamp(utc ? utc : K->clock_utc());
    uint32_t dir = 0, lba, off; char name_83[12], leaf[FAT_LFN_MAX + 1];
    if (!when || !resolve_parent(path, &dir, name_83, leaf)) return false;
    if (!dir_find(dir, name_83, leaf, &lba, &off, 0, 0)) return false;
    stamp(&sector[off], when);
    return K->sd_write_block(lba, sector);
}

// Take the card again from the beginning. Mounting happens once at startup, so
// a card swapped while the board is running is not seen -- and a swapped card
// needs the whole conversation repeated, not just the boot sector reread, since
// a fresh card comes up idle and knows nothing of what was asked before.
bool ubiqos_fat_remount(void) {
    // SDIO first, and the order is the whole point. A card latches into SPI mode
    // the moment it is addressed that way and stays there until the power is
    // cut, so asking afterwards -- as this did -- asks a card that does not
    // speak it any more. Measured on the debugger while this hung: PIO1's clock
    // was toggling, CMD was released to an input, every RX FIFO was empty and
    // the command DMA sat with two words remaining and never moved. The card
    // was being asked correctly and said nothing, which is what a card in SPI
    // mode does.
    //
    // Still here rather than at startup, and now for a second reason as well as
    // the first: the driver has unbounded waits that upstream itself marks
    // "todo not forever". In this process a hang costs one process. Before the
    // scheduler it costs the board, which is what it did.
    if (K->sd_try_sdio() && ubiqos_fat_mount()) return true;
    if (!K->sd_init()) return false;
    return ubiqos_fat_mount();
}

// See vfs.h. Nothing above needed changing -- every one of these already takes
// an absolute path in this filesystem's own terms, which is exactly what the
// server hands over once it has stripped the volume name off the front.
const ubiqos_fsops_t ubiqos_fat_ops = {
    .read_at   = ubiqos_fat_read_at,
    .write_at  = ubiqos_fat_write_at,
    .remove    = ubiqos_fat_remove,
    .rename    = ubiqos_fat_rename,
    .mkdir     = ubiqos_fat_mkdir,
    .rmdir     = ubiqos_fat_rmdir,
    .stat_nth  = ubiqos_fat_stat_nth,
    .stat      = ubiqos_fat_stat,
    .find_nth  = ubiqos_fat_find_nth,
    .read_file = ubiqos_fat_read_file,
    .info      = fat_info,
    .touch     = fat_touch,
};

// --- WHAT THE KERNEL CALLS -------------------------------------------------
// Entry zero takes the kernel's table and must be called first. Entry two is
// not a function but the volume's operation table, which the file server hands
// straight to ubiqos_vfs_add -- so a mounted card is nine function pointers
// into PSRAM, relocated at load like everything else in the module.
static bool fat_lib_init(const ubiqos_kernel_api_t *api)
{
    if (!api || api->abi != UBIQOS_KERNEL_API_ABI) return false;
    K = api;
    return true;
}

const ubiqos_lib_table_t ubiqos_lib = {
    .abi   = UBIQOS_LIB_ABI,
    .count = 6,
    .fn    = {
        (void*)fat_lib_init,          // 0: take the kernel's table
        (void*)ubiqos_fat_mount,      // 1: find the volume on the card
        (void*)&ubiqos_fat_ops,       // 2: the operations, for ubiqos_vfs_add
        (void*)ubiqos_fat_stat,       // 3: one named entry
        (void*)ubiqos_fat_extent,     // 4: where the volume sits, for usbmsc
        (void*)ubiqos_fat_settle,     // 5: tell the card what it is owed
    },
};
