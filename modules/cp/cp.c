#include "../../common/ubiqos_abi.h"

// cp -- copies a file, in pieces, so that its size is not bounded by memory.
//
// In large ones, because every piece is a command to the card and waits for it:
// half a megabyte took 97 seconds 256 bytes at a time.
#define PIECE 32768u
#define LEAST 512u

// The copy is made beside the destination and takes its name when it is whole.
// The old file used to be removed first, before anybody had looked whether there
// was anything to copy: a misspelt source cost the destination, and a file copied
// to itself was gone.
#define BESIDE ".cp~"
#define PATH_MOST 124u                           // the file server's own limit

static uint32_t cwd_length(void) {
    char cwd[128];
    const int32_t n = ubiqos_getcwd(cwd, sizeof cwd);
    return n > 0 ? (uint32_t)n : 0;
}

static void fail(const char *what, const char *name) {
    ubiqos_line_t l;
    ubiqos_line_reset(&l);
    ubiqos_line_str(&l, "cp: ");
    ubiqos_line_str(&l, name);
    ubiqos_line_str(&l, ": ");
    ubiqos_line_str(&l, what);
    ubiqos_line_str(&l, "\n");
    ubiqos_line_flush(UBIQOS_STDERR, &l);
}

static bool copy(const char *src, const char *to, uint8_t *buf, uint32_t piece, uint32_t *done) {
    // Writing nothing makes the file, which is all there is to do for an empty one.
    if (ubiqos_fs_write(to, 0, buf, 0) < 0) { fail("cannot write there", to); return false; }
    for (;;) {
        const int32_t n = ubiqos_fs_read(src, *done, buf, piece);
        if (n < 0) { fail(n == UBIQOS_FS_REFUSED ? "is not to be read" : "cannot be read", src); return false; }
        if (n == 0) return true;
        if (ubiqos_fs_write(to, *done, buf, (uint32_t)n) != n) { fail("write failed; is it full?", to); return false; }
        *done += (uint32_t)n;
    }
}

void module_main(int argc, char **argv) {
    if (ubiqos_help(argc, argv,
            "usage: cp SOURCE DEST\n\n"
            "Copies a file. One that is at DEST already is replaced when the copy\n"
            "is whole, and not before.\n")) return;

    if (argc != 3) {
        ubiqos_write_str(UBIQOS_STDERR, "usage: cp SOURCE DEST\n");
        return;
    }
    const char *src = argv[1], *dst = argv[2];

    uint32_t size;
    int32_t attr = ubiqos_fs_stat(src, &size);
    if (attr < 0) { fail("no such file", src); return; }
    if (attr & UBIQOS_ATTR_DIRECTORY) { fail("is a directory", src); return; }
    attr = ubiqos_fs_stat(dst, &size);
    if (attr >= 0 && (attr & UBIQOS_ATTR_DIRECTORY)) { fail("is a directory", dst); return; }

    // The file server cuts short a name or a path that is too long, without a word,
    // and cut short this one could be the destination itself.
    char beside[PATH_MOST + 1];
    uint32_t n = 0, name = 0;
    while (dst[n] && n < PATH_MOST) { beside[n] = dst[n]; name = dst[n] == '/' ? 0 : name + 1; n++; }
    const uint32_t before = dst[0] == '/' ? 0 : cwd_length() + 1;
    if (dst[n] || before + n + sizeof BESIDE > PATH_MOST || name + sizeof BESIDE > UBIQOS_DIRNAME_MAX) {
        fail("the name is too long", dst);
        return;
    }
    for (uint32_t i = 0; i < sizeof BESIDE; i++) beside[n + i] = BESIDE[i];

    uint32_t piece = PIECE;
    uint8_t *buf = ubiqos_alloc_bulk(piece);
    while (!buf && piece > LEAST) buf = ubiqos_alloc_bulk(piece /= 2);
    if (!buf) { fail("no memory to copy with", src); return; }

    uint32_t done = 0;
    ubiqos_fs_remove(beside);                    // one that was interrupted
    const bool whole = copy(src, beside, buf, piece, &done);
    ubiqos_free(buf);
    if (!whole) { ubiqos_fs_remove(beside); return; }

    if (attr >= 0 && ubiqos_fs_remove(dst) != 0) {
        fail("cannot be replaced", dst);
        ubiqos_fs_remove(beside);
        return;
    }
    if (ubiqos_fs_rename(beside, dst) != 0) { fail("is the copy; it could not be given its name", beside); return; }

    ubiqos_line_t l;
    ubiqos_line_reset(&l);
    ubiqos_line_u32(&l, done);
    ubiqos_line_str(&l, " bytes copied\n");
    ubiqos_line_flush(UBIQOS_STDOUT, &l);
}
