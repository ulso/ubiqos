// The SFTP half of sshd: files over the same connection as the shell.
//
// SFTP version 3, draft-ietf-secsh-filexfer-02, which is the one OpenSSH
// speaks and therefore the one sftp, scp and sshfs do. Requests come in on the
// channel with a number each, and every one is answered with that number.
//
// NOTHING HERE HOLDS A WHOLE REQUEST. A client reads and writes 32 kB at a
// time, sshfs up to 64, and a board may have 30 kB left in all. So a READ is
// answered with its length first and the file after it, a piece at a time as
// the network takes them; and a WRITE is put on the card as it arrives. What
// that costs is that the length is promised before the last byte has been
// read: if the card fails in the middle there is no way to say so but to end
// the session, and a short file that looks whole is not an alternative.
//
// Files are read and written by name and offset rather than through
// descriptors. A process has twelve of those, a sync client wants more, and
// the file server resolves the name on every call either way.

#include <stdio.h>

#include "sshd.h"

#define FXP_INIT      1
#define FXP_VERSION   2
#define FXP_OPEN      3
#define FXP_CLOSE     4
#define FXP_READ      5
#define FXP_WRITE     6
#define FXP_LSTAT     7
#define FXP_FSTAT     8
#define FXP_SETSTAT   9
#define FXP_FSETSTAT  10
#define FXP_OPENDIR   11
#define FXP_READDIR   12
#define FXP_REMOVE    13
#define FXP_MKDIR     14
#define FXP_RMDIR     15
#define FXP_REALPATH  16
#define FXP_STAT      17
#define FXP_RENAME    18
#define FXP_STATUS    101
#define FXP_HANDLE    102
#define FXP_DATA      103
#define FXP_NAME      104
#define FXP_ATTRS     105
#define FXP_EXTENDED  200

#define FX_OK                0
#define FX_EOF               1
#define FX_NO_SUCH_FILE      2
#define FX_PERMISSION_DENIED 3
#define FX_FAILURE           4
#define FX_BAD_MESSAGE       5
#define FX_OP_UNSUPPORTED    8

#define PF_READ   0x01u
#define PF_WRITE  0x02u
#define PF_APPEND 0x04u
#define PF_CREAT  0x08u
#define PF_TRUNC  0x10u
#define PF_EXCL   0x20u

#define ATTR_SIZE   0x01u
#define ATTR_UIDGID 0x02u
#define ATTR_PERM   0x04u
#define ATTR_TIME   0x08u
#define ATTR_EXT    0x80000000u

#define PATH_CAP    128u                 // the file server's own limit
#define HANDLES     16u
#define QUEUE_BIG   16384u
#define QUEUE_SMALL 4096u
#define READ_CAP    65536u               // the most one READ is answered with
// Two things FAT here cannot do in one step -- cut a file short, and grow one
// with zeroes -- are done by copying, and only up to this. Everything else in
// sshd waits meanwhile.
#define RESIZE_CAP  (256u * 1024u)
#define ANSWER_ROOM 1024u

typedef struct {
    bool     used, dir;
    uint8_t  gen;                        // so that a closed handle is not the next one
    uint8_t  flags;                      // PF_*
    uint32_t size;                       // a file's, as last known
    uint32_t index;                      // a directory's next entry
    char     path[PATH_CAP];
} handle_t;

struct sftp {
    handle_t h[HANDLES];
    uint32_t skip;                       // of the current request, still to be dropped

    bool     reading;                    // a READ being answered
    uint32_t r_off, r_left;
    handle_t *r_h;

    bool     writing;                    // a WRITE being carried out
    uint32_t w_id, w_off, w_left;
    handle_t *w_h;                       // none: take the data and say no
    uint32_t w_status;

    uint8_t  io[DATA_MAX];               // a piece of a file, or an answer
    uint8_t  queue[];
};

// --- PATHS -------------------------------------------------------------------

// The client's path, absolute and tidied. Home is the root, where the shell
// also starts: `sftp board:` shows /sd and /tmp, and `scp f board:/sd/` says
// which. Done here and not left to the file server, which would cut a name
// that is too long and go on with another file's.
static bool tidy(const uint8_t *in, uint32_t n, char out[PATH_CAP]) {
    uint32_t o = 0;
    out[o++] = '/';
    for (uint32_t i = 0; i < n; ) {
        if (in[i] == '/') { i++; continue; }
        uint32_t j = i;
        while (j < n && in[j] != '/') { if (!in[j]) return false; j++; }
        const uint32_t len = j - i;
        if (len == 1 && in[i] == '.') { i = j; continue; }
        if (len == 2 && in[i] == '.' && in[i + 1] == '.') {
            while (o > 1 && out[o - 1] != '/') o--;
            if (o > 1) o--;                              // its slash too
            i = j;
            continue;
        }
        if (len >= UBIQOS_DIRNAME_MAX) return false;
        if (out[o - 1] != '/') out[o++] = '/';
        // The file server works in 128 bytes and wants two of them itself.
        if (o + len >= PATH_CAP - 2) return false;
        memcpy(out + o, in + i, len);
        o += len;
        i = j;
    }
    out[o] = 0;
    return true;
}

static bool same_ci(const char *a, const char *b) {
    for (;; a++, b++) {
        const char x = (*a >= 'A' && *a <= 'Z') ? (char)(*a + 32) : *a;
        const char y = (*b >= 'A' && *b <= 'Z') ? (char)(*b + 32) : *b;
        if (x != y) return false;
        if (!x) return true;
    }
}

static int32_t attr_of(const char *path, uint32_t *size) {
    *size = 0;
    return ubiqos_fs_stat(path, size);
}
static bool is_dir(int32_t attr) { return attr >= 0 && (attr & UBIQOS_ATTR_DIRECTORY); }

// Is there a directory for this to be in? A create that fails for want of one
// should say "no such file" and not only "failure".
static bool parent_ok(const char *path) {
    char up[PATH_CAP];
    uint32_t n = (uint32_t)strlen(path), size;
    memcpy(up, path, n + 1);
    while (n > 1 && up[n - 1] != '/') n--;
    up[n > 1 ? n - 1 : 1] = 0;
    return is_dir(attr_of(up, &size));
}

// --- TIMES -------------------------------------------------------------------

// A file nothing knows the date of: the board wrote it before it kept times, or
// before its clock was set. The first day FAT can say, and always the same, so
// that a client takes it for old and not for changed.
#define UNDATED 315532800u

static uint32_t number_in(const char *path) {
    char t[24];
    const int32_t n = ubiqos_fs_read(path, 0, t, sizeof t - 1);
    uint32_t v = 0;
    for (int32_t i = 0; i < n && t[i] >= '0' && t[i] <= '9'; i++) v = v * 10u + (uint32_t)(t[i] - '0');
    return v;
}

// "Dec 19 08:33", or "Dec 19  2025" for half a year ago and more, as ls -l has it.
static void short_date(uint32_t t, uint32_t now, char out[16]) {
    static const char mon[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    uint32_t c[6];
    ubiqos_civil(t, c);
    const char *m = mon + (c[1] - 1u) * 3u;
    if (now - t < 183u * 86400u) snprintf(out, 16, "%.3s %2u %02u:%02u", m, (unsigned)c[2], (unsigned)c[3], (unsigned)c[4]);
    else snprintf(out, 16, "%.3s %2u  %4u", m, (unsigned)c[2], (unsigned)(c[0] % 10000u));
}

// --- ANSWERS -----------------------------------------------------------------
//
// Each is one SFTP packet: a length, a type, the request's number, and the
// rest. The length goes in last.

static wr_t answer(sftp_t *s, uint8_t type, uint32_t id) {
    wr_t w = { s->io, sizeof s->io, 4, false };
    w_byte(&w, type);
    w_u32(&w, id);
    return w;
}

static void send_answer(conn_t *c, wr_t *w) {
    const uint32_t n = w->n - 4;
    w->b[0] = (uint8_t)(n >> 24); w->b[1] = (uint8_t)(n >> 16);
    w->b[2] = (uint8_t)(n >> 8);  w->b[3] = (uint8_t)n;
    if (w->over || !chan_send(c, w->b, w->n)) c->gone = true;
}

static void status(conn_t *c, uint32_t id, uint32_t code) {
    static const char *const words[] = {
        "ok", "end of file", "no such file", "permission denied", "failure",
        "bad message", "no connection", "connection lost", "not supported",
    };
    wr_t w = answer(c->sftp, FXP_STATUS, id);
    w_u32(&w, code);
    w_str(&w, words[code <= 8 ? code : 4]);
    w_str(&w, "");
    send_answer(c, &w);
}

static void put_attrs(wr_t *w, bool dir, uint32_t size, uint32_t mtime) {
    if (!mtime) mtime = UNDATED;
    w_u32(w, ATTR_SIZE | ATTR_UIDGID | ATTR_PERM | ATTR_TIME);
    w_u32(w, 0);
    w_u32(w, size);
    w_u32(w, 0);                         // nobody's, or everybody's
    w_u32(w, 0);
    w_u32(w, dir ? 0040755u : 0100644u);
    w_u32(w, mtime);
    w_u32(w, mtime);
}

static void put_name(wr_t *w, const char *name, bool dir, const ubiqos_fs_info_t *i, uint32_t now) {
    char when[16], line[UBIQOS_DIRNAME_MAX + PATH_CAP];
    short_date(i->local ? i->local : UNDATED, now, when);
    const int n = snprintf(line, sizeof line, "%s    1 ubiqos   ubiqos   %10lu %s %s",
                           dir ? "drwxr-xr-x" : "-rw-r--r--", (unsigned long)i->size, when, name);
    w_str(w, name);
    w_strn(w, line, n < (int)sizeof line ? (uint32_t)n : sizeof line - 1);
    put_attrs(w, dir, i->size, i->mtime);
}

// What STAT and FSTAT say of a path.
static void send_attrs(conn_t *c, uint32_t id, const char *path) {
    ubiqos_fs_info_t i = { path, UBIQOS_FS_ITSELF, NULL, 0, 0, 0 };
    const int32_t attr = ubiqos_fs_info(&i);
    if (attr < 0) { status(c, id, FX_NO_SUCH_FILE); return; }
    wr_t w = answer(c->sftp, FXP_ATTRS, id);
    put_attrs(&w, (attr & UBIQOS_ATTR_DIRECTORY) != 0, i.size, i.mtime);
    send_answer(c, &w);
}

// --- HANDLES -----------------------------------------------------------------

static handle_t *new_handle(sftp_t *s) {
    for (uint32_t i = 0; i < HANDLES; i++) {
        handle_t *h = &s->h[i];
        if (h->used) continue;
        const uint8_t gen = (uint8_t)(h->gen + 1);
        memset(h, 0, sizeof *h);
        h->gen = gen;
        h->used = true;
        return h;
    }
    return NULL;
}

static handle_t *handle_of(sftp_t *s, const uint8_t *p, uint32_t n) {
    if (n != 2 || p[0] >= HANDLES) return NULL;
    handle_t *h = &s->h[p[0]];
    return h->used && h->gen == p[1] ? h : NULL;
}

static void send_handle(conn_t *c, uint32_t id, const handle_t *h) {
    const uint8_t b[2] = { (uint8_t)(h - c->sftp->h), h->gen };
    wr_t w = answer(c->sftp, FXP_HANDLE, id);
    w_strn(&w, b, sizeof b);
    send_answer(c, &w);
}

// A file has a new length: every handle on it should know.
static void resized(sftp_t *s, const char *path, uint32_t size) {
    for (uint32_t i = 0; i < HANDLES; i++)
        if (s->h[i].used && !s->h[i].dir && same_ci(s->h[i].path, path)) s->h[i].size = size;
}

// Or a new name, and an open handle follows the file and not the name.
static void renamed(sftp_t *s, const char *from, const char *to) {
    for (uint32_t i = 0; i < HANDLES; i++)
        if (s->h[i].used && same_ci(s->h[i].path, from)) memcpy(s->h[i].path, to, strlen(to) + 1);
}

// --- WHAT IS ASKED FOR ---------------------------------------------------------

// What a failure to make or write something was about.
static uint32_t why_not(const char *path) {
    return parent_ok(path) ? FX_FAILURE : FX_NO_SUCH_FILE;
}

static void do_open(conn_t *c, uint32_t id, const char *path, uint32_t flags) {
    sftp_t *s = c->sftp;
    uint32_t size;
    const int32_t attr = attr_of(path, &size);
    if (is_dir(attr)) { status(c, id, FX_FAILURE); return; }
    if (attr < 0 && !(flags & PF_CREAT)) { status(c, id, FX_NO_SUCH_FILE); return; }
    if (attr >= 0 && (flags & PF_CREAT) && (flags & PF_EXCL)) { status(c, id, FX_FAILURE); return; }

    // A file there but not to be read: the ones with passwords in them, which
    // the file server refuses by name, and devices. Found out now and not at
    // the first READ, so that what the client says is "permission denied".
    if (attr >= 0 && (flags & PF_READ) && ubiqos_fs_read(path, 0, s->io, 1) < 0) {
        status(c, id, FX_PERMISSION_DENIED);
        return;
    }
    handle_t *h = new_handle(s);
    if (!h) { status(c, id, FX_FAILURE); return; }
    h->flags = (uint8_t)flags;
    h->size = size;
    memcpy(h->path, path, strlen(path) + 1);

    bool make = attr < 0;
    if (attr >= 0 && (flags & PF_TRUNC) && size) {
        if (ubiqos_fs_remove(path) != 0) { h->used = false; status(c, id, FX_PERMISSION_DENIED); return; }
        make = true;
    }
    if (make) {
        if (ubiqos_fs_write(path, 0, "", 0) < 0) { h->used = false; status(c, id, why_not(path)); return; }
        resized(s, path, 0);
    }
    send_handle(c, id, h);
}

// Make a file exactly this long. True if it is.
static bool set_size(sftp_t *s, const char *path, uint32_t want) {
    uint32_t size;
    const int32_t attr = attr_of(path, &size);
    if (attr < 0 || is_dir(attr)) return false;
    if (want == size) return true;
    if (want == 0) {
        if (ubiqos_fs_remove(path) != 0 || ubiqos_fs_write(path, 0, "", 0) < 0) return false;
        resized(s, path, 0);
        return true;
    }
    if (want > size) {
        if (want - size > RESIZE_CAP) return false;
        memset(s->io, 0, sizeof s->io);
        while (size < want) {
            const uint32_t n = want - size < sizeof s->io ? want - size : sizeof s->io;
            if (ubiqos_fs_write(path, size, s->io, n) != (int32_t)n) return false;
            size += n;
        }
        resized(s, path, want);
        return true;
    }
    // Shorter. Nothing under us can do that, so what is kept goes to another
    // file, and that one takes the name.
    char tmp[PATH_CAP];
    const uint32_t len = (uint32_t)strlen(path);
    if (want > RESIZE_CAP || len + 5 >= PATH_CAP - 2) return false;
    memcpy(tmp, path, len);
    memcpy(tmp + len, ".cut", 5);
    uint32_t there;
    if (attr_of(tmp, &there) >= 0) return false;
    bool ok = true;
    for (uint32_t at = 0; ok && at < want; ) {
        const uint32_t n = want - at < sizeof s->io ? want - at : sizeof s->io;
        ok = ubiqos_fs_read(path, at, s->io, n) == (int32_t)n
          && ubiqos_fs_write(tmp, at, s->io, n) == (int32_t)n;
        at += n;
    }
    if (!ok) { ubiqos_fs_remove(tmp); return false; }
    if (ubiqos_fs_remove(path) != 0) { ubiqos_fs_remove(tmp); return false; }
    if (ubiqos_fs_rename(tmp, path) != 0) return false;
    resized(s, path, want);
    return true;
}

// A size and a time mean something here. Owners and permissions are accepted and
// dropped: refusing them makes `scp -p` and every sync client report an error
// for a file that arrived whole. The time goes last, since a size is a change.
static void do_setstat(conn_t *c, uint32_t id, const char *path, rd_t *r) {
    const uint32_t flags = r_u32(r);
    uint32_t hi = 0, lo = 0, mtime = 0;
    if (flags & ATTR_SIZE) { hi = r_u32(r); lo = r_u32(r); }
    if (flags & ATTR_UIDGID) { r_u32(r); r_u32(r); }
    if (flags & ATTR_PERM) r_u32(r);
    if (flags & ATTR_TIME) { r_u32(r); mtime = r_u32(r); }
    if (r->over) { status(c, id, FX_BAD_MESSAGE); return; }
    uint32_t size;
    if (attr_of(path, &size) < 0) { status(c, id, FX_NO_SUCH_FILE); return; }
    if ((flags & ATTR_SIZE) && (hi || !set_size(c->sftp, path, lo))) { status(c, id, FX_FAILURE); return; }
    // One that cannot be kept -- before 1980, or on a volume without them -- is
    // dropped like the rest.
    if (mtime) ubiqos_fs_touch(path, mtime);
    status(c, id, FX_OK);
}

// As many entries as fit in one answer. "." and ".." first, which clients
// expect and FAT's root does not have.
static void do_readdir(conn_t *c, uint32_t id, handle_t *h) {
    sftp_t *s = c->sftp;
    wr_t w = answer(s, FXP_NAME, id);
    const uint32_t count_at = w.n;
    uint32_t count = 0;
    w_u32(&w, 0);
    const uint32_t now = number_in("/var/utc");
    if (h->index == 0) {
        const ubiqos_fs_info_t none = { 0 };
        put_name(&w, ".", true, &none, now);
        put_name(&w, "..", true, &none, now);
        count = 2;
    }
    // The longest entry there can be: a name twice, the columns, the attributes.
    const uint32_t most = 2 * UBIQOS_DIRNAME_MAX + 120;
    const uint32_t room = chan_room(c) < w.cap ? chan_room(c) : w.cap;
    while (w.n + most < room) {
        char raw[UBIQOS_DIRNAME_MAX], name[UBIQOS_DIRNAME_MAX];
        ubiqos_fs_info_t i = { h->path, h->index, raw, 0, 0, 0 };
        const int32_t attr = ubiqos_fs_info(&i);
        if (attr < 0) break;
        h->index++;
        ubiqos_pretty_name(raw, name);
        if (name[0] == '.' && (!name[1] || (name[1] == '.' && !name[2]))) continue;
        put_name(&w, name, is_dir(attr), &i, now);
        count++;
    }
    if (!h->index) h->index = 0xffffffffu;       // an empty one: "." only once
    if (!count) { status(c, id, FX_EOF); return; }
    w.b[count_at + 2] = (uint8_t)(count >> 8);
    w.b[count_at + 3] = (uint8_t)count;
    send_answer(c, &w);
}

// The old rename, which refuses an existing target, and OpenSSH's
// posix-rename, which replaces it -- how an editor saves: the new text under
// another name, then that name moved over the old file. FAT here will not
// replace either, so the old file is moved aside first and only removed once
// the new one has its name. If the second move fails, the first is undone.
static uint32_t do_rename(sftp_t *s, const char *from, const char *to, bool replace) {
    uint32_t size, to_size;
    if (attr_of(from, &size) < 0) return FX_NO_SUCH_FILE;
    const int32_t there = attr_of(to, &to_size);
    if (there >= 0 && !replace) return FX_FAILURE;
    if (strcmp(from, to) == 0) return FX_OK;

    if (there < 0) {
        const int32_t rc = ubiqos_fs_rename(from, to);
        if (rc == UBIQOS_FS_REFUSED) return FX_PERMISSION_DENIED;
        if (rc != 0) return why_not(to);
        renamed(s, from, to);
        return FX_OK;
    }
    const bool itself = same_ci(from, to);       // only the case changes
    if (is_dir(there) && !itself) return FX_FAILURE;

    char aside[PATH_CAP];
    const uint32_t len = (uint32_t)strlen(to);
    if (len + 5 >= PATH_CAP - 2) return FX_FAILURE;
    memcpy(aside, to, len);
    memcpy(aside + len, ".old", 5);
    uint32_t old_size;
    if (attr_of(aside, &old_size) >= 0) return FX_FAILURE;
    const int32_t rc = ubiqos_fs_rename(to, aside);
    if (rc == UBIQOS_FS_REFUSED) return FX_PERMISSION_DENIED;
    if (rc != 0) return FX_FAILURE;
    if (ubiqos_fs_rename(itself ? aside : from, to) != 0) {
        ubiqos_fs_rename(aside, to);
        return FX_FAILURE;
    }
    if (!itself) ubiqos_fs_remove(aside);
    resized(s, to, size);
    renamed(s, from, to);
    return FX_OK;
}

// --- ONE REQUEST ---------------------------------------------------------------

static void do_request(conn_t *c, uint8_t type, rd_t *r) {
    sftp_t *s = c->sftp;
    if (type == FXP_INIT) {
        wr_t w = { s->io, sizeof s->io, 4, false };
        w_byte(&w, FXP_VERSION);
        w_u32(&w, 3);
        w_str(&w, "posix-rename@openssh.com"); w_str(&w, "1");
        w_str(&w, "fsync@openssh.com");        w_str(&w, "1");
        send_answer(c, &w);
        return;
    }

    const uint32_t id = r_u32(r);
    if (type == FXP_EXTENDED) {
        uint32_t en, an, bn;
        const uint8_t *e = r_str(r, &en);
        if (r_is(e, en, "posix-rename@openssh.com")) {
            char from[PATH_CAP], to[PATH_CAP];
            const uint8_t *a = r_str(r, &an), *b = r_str(r, &bn);
            if (r->over || !tidy(a, an, from) || !tidy(b, bn, to)) status(c, id, FX_FAILURE);
            else status(c, id, do_rename(s, from, to, true));
        } else if (r_is(e, en, "fsync@openssh.com")) {
            // Asking after any file has the card told all there is about this one.
            uint32_t size;
            ubiqos_fs_stat("/sd", &size);
            status(c, id, FX_OK);
        } else {
            status(c, id, FX_OP_UNSUPPORTED);
        }
        return;
    }

    // Everything else names one thing first: a handle, or a path.
    uint32_t n;
    const uint8_t *p = r_str(r, &n);
    if (r->over) { status(c, id, FX_BAD_MESSAGE); return; }

    switch (type) {
    case FXP_CLOSE: case FXP_READ: case FXP_FSTAT: case FXP_FSETSTAT: case FXP_READDIR: {
        handle_t *h = handle_of(s, p, n);
        if (!h) { status(c, id, FX_FAILURE); return; }
        uint32_t size;
        switch (type) {
        case FXP_CLOSE:
            h->used = false;
            status(c, id, FX_OK);
            return;
        case FXP_READDIR:
            if (!h->dir) status(c, id, FX_FAILURE);
            else if (h->index == 0xffffffffu) status(c, id, FX_EOF);
            else do_readdir(c, id, h);
            return;
        case FXP_FSETSTAT:
            do_setstat(c, id, h->path, r);
            return;
        case FXP_FSTAT:
            send_attrs(c, id, h->path);
            return;
        default: break;
        }

        // READ.
        const uint32_t hi = r_u32(r), off = r_u32(r);
        uint32_t len = r_u32(r);
        if (r->over) { status(c, id, FX_BAD_MESSAGE); return; }
        if (h->dir || !(h->flags & PF_READ)) { status(c, id, FX_FAILURE); return; }
        if (hi) { status(c, id, FX_EOF); return; }
        // Past the end as far as we know -- and then it is looked at again,
        // because the board may be writing to it: a log grows.
        if (off >= h->size || len > h->size - off) {
            if (attr_of(h->path, &size) < 0) { status(c, id, FX_NO_SUCH_FILE); return; }
            h->size = size;
        }
        if (off >= h->size || !len) { status(c, id, len ? FX_EOF : FX_OK); return; }
        if (len > h->size - off) len = h->size - off;
        if (len > READ_CAP) len = READ_CAP;

        // The first piece is read before anything is promised, so that the
        // ordinary failures -- the file is gone, the card is out -- are an
        // answer and not a broken session. Up to a whole number of sectors.
        uint32_t first = (chan_room(c) < sizeof s->io ? chan_room(c) : sizeof s->io) - 13;
        first -= (off + first) % 512u;
        if (first > len) first = len;
        // Four for the packet's length, one for its type, four for the
        // number and four for the data's own length come before it.
        const int32_t got = ubiqos_fs_read(h->path, off, s->io + 13, first);
        if (got < 0) { status(c, id, FX_FAILURE); return; }
        if (got == 0) { status(c, id, FX_EOF); return; }
        if ((uint32_t)got < first) len = first = (uint32_t)got;   // it ends here after all
        wr_t w = { s->io, 13, 0, false };
        w_u32(&w, 9 + len);
        w_byte(&w, FXP_DATA);
        w_u32(&w, id);
        w_u32(&w, len);
        if (!chan_send(c, s->io, 13 + first)) { c->gone = true; return; }
        s->reading = len > first;
        s->r_h = h;
        s->r_off = off + first;
        s->r_left = len - first;
        return;
    }
    default: break;
    }

    char path[PATH_CAP];
    if (!tidy(p, n, path)) { status(c, id, FX_FAILURE); return; }
    uint32_t size;
    switch (type) {
    case FXP_OPEN: {
        const uint32_t flags = r_u32(r);
        if (r->over) { status(c, id, FX_BAD_MESSAGE); return; }
        do_open(c, id, path, flags & 0x3fu);
        return;
    }
    case FXP_STAT: case FXP_LSTAT:
        send_attrs(c, id, path);
        return;
    case FXP_SETSTAT:
        do_setstat(c, id, path, r);
        return;
    case FXP_OPENDIR: {
        const int32_t attr = attr_of(path, &size);
        if (attr < 0) { status(c, id, FX_NO_SUCH_FILE); return; }
        if (!is_dir(attr)) { status(c, id, FX_FAILURE); return; }
        handle_t *h = new_handle(s);
        if (!h) { status(c, id, FX_FAILURE); return; }
        h->dir = true;
        memcpy(h->path, path, strlen(path) + 1);
        send_handle(c, id, h);
        return;
    }
    case FXP_REMOVE: {
        const int32_t attr = attr_of(path, &size);
        status(c, id, attr < 0 ? FX_NO_SUCH_FILE
                    : is_dir(attr) || ubiqos_fs_remove(path) != 0 ? FX_FAILURE : FX_OK);
        return;
    }
    case FXP_MKDIR:
        if (attr_of(path, &size) >= 0) status(c, id, FX_FAILURE);
        else status(c, id, ubiqos_mkdir(path) == 0 ? FX_OK : why_not(path));
        return;
    case FXP_RMDIR: {
        const int32_t attr = attr_of(path, &size);
        status(c, id, attr < 0 ? FX_NO_SUCH_FILE
                    : !is_dir(attr) || ubiqos_rmdir(path) != 0 ? FX_FAILURE : FX_OK);
        return;
    }
    case FXP_REALPATH: {
        wr_t w = answer(s, FXP_NAME, id);
        w_u32(&w, 1);
        ubiqos_fs_info_t i = { path, UBIQOS_FS_ITSELF, NULL, 0, 0, 0 };
        const bool dir = is_dir(ubiqos_fs_info(&i));
        put_name(&w, path, dir, &i, number_in("/var/utc"));
        send_answer(c, &w);
        return;
    }
    case FXP_RENAME: {
        uint32_t tn;
        char to[PATH_CAP];
        const uint8_t *t = r_str(r, &tn);
        if (r->over || !tidy(t, tn, to)) status(c, id, FX_FAILURE);
        else status(c, id, do_rename(s, path, to, false));
        return;
    }
    default:                             // links, which FAT has none of
        status(c, id, FX_OP_UNSUPPORTED);
        return;
    }
}

// --- THE LOOP ------------------------------------------------------------------

// The next piece of a READ. False if it must wait for the network.
static bool read_on(conn_t *c) {
    sftp_t *s = c->sftp;
    uint32_t n = chan_room(c);
    if (n > sizeof s->io) n = sizeof s->io;
    if (n > s->r_left) n = s->r_left;
    // Whole sectors, unless this is the end or the client's packets are tiny.
    const uint32_t odd = (s->r_off + n) % 512u;
    if (n < s->r_left && n > odd) n -= odd;
    // Not a sliver because the window happens to be nearly shut.
    if (!n || (n < s->r_left && n < 512u && c->chan_packet >= 512u)) return false;
    if (ubiqos_fs_read(s->r_h->path, s->r_off, s->io, n) != (int32_t)n) {
        // Promised and not to be had. See the top of the file.
        ubiqos_write_str(UBIQOS_STDOUT, "sshd: a file could not be read to the end -- ending the session\r\n");
        c->gone = true;
        return true;
    }
    if (!chan_send(c, s->io, n)) { c->gone = true; return true; }
    s->r_off += n;
    s->r_left -= n;
    if (!s->r_left) s->reading = false;
    return true;
}

// The next piece of a WRITE, in pieces as large as the queue allows: every
// call on the card's file system ends with the directory entry written again.
static bool write_on(conn_t *c) {
    sftp_t *s = c->sftp;
    uint32_t n = inq_have(c);
    if (n >= s->w_left) n = s->w_left;
    else {
        if (n < c->inq_cap / 2 && !c->chan_eof) return false;
        const uint32_t odd = (s->w_off + n) % 512u;
        if (n > odd) n -= odd;
    }
    if (!n) return false;
    if (s->w_h && s->w_status == FX_OK) {
        if (ubiqos_fs_write(s->w_h->path, s->w_off, inq_ptr(c), n) != (int32_t)n) s->w_status = FX_FAILURE;
        else if (s->w_off + n > s->w_h->size) resized(s, s->w_h->path, s->w_off + n);
    }
    inq_take(c, n);
    s->w_off += n;
    s->w_left -= n;
    return true;
}

static bool one(conn_t *c) {
    sftp_t *s = c->sftp;
    if (s->reading) return read_on(c);
    if (s->writing && s->w_left) return write_on(c);
    if (s->skip) {
        const uint32_t n = inq_have(c) < s->skip ? inq_have(c) : s->skip;
        inq_take(c, n);
        s->skip -= n;
        return n != 0;
    }

    // From here there is an answer to send, and nothing is begun without room
    // for one. A listing takes what there is; everything else fits in this.
    if (chan_room(c) < ANSWER_ROOM) return false;
    if (s->writing) {
        s->writing = false;
        status(c, s->w_id, s->w_status);
        return true;
    }

    const uint32_t have = inq_have(c);
    if (have < 5) return false;
    rd_t r = { inq_ptr(c), have, 0, false };
    const uint32_t len = r_u32(&r);
    const uint8_t type = r_byte(&r);
    if (!len || len > 0x40000u) {                // OpenSSH's own limit is 256 kB
        ubiqos_write_str(UBIQOS_STDOUT, "sshd: that is not SFTP -- ending the session\r\n");
        c->gone = true;
        return true;
    }

    if (type == FXP_WRITE) {
        // The head of it: number, handle, offset, length. The data stays.
        uint32_t hn;
        const uint32_t id = r_u32(&r);
        const uint8_t *hp = r_str(&r, &hn);
        const uint32_t hi = r_u32(&r), off = r_u32(&r), n = r_u32(&r);
        if (r.over) {
            // Not all here yet -- or never will be.
            if (have - 4 < len && have < c->inq_cap / 2) return false;
            c->gone = true;
            return true;
        }
        if (n > len || r.at - 4 + n > len) { c->gone = true; return true; }
        handle_t *h = handle_of(s, hp, hn);
        if (h && (h->dir || !(h->flags & PF_WRITE))) h = NULL;
        s->writing = true;
        s->w_id = id;
        s->w_h = h;
        s->w_left = n;
        s->w_off = h && (h->flags & PF_APPEND) ? h->size : off;
        s->w_status = h && !hi && off + n >= off ? FX_OK : FX_FAILURE;
        s->skip = len - (r.at - 4) - n;
        // Past the end of the file: what is between must read as zeroes, and
        // FAT would leave it as whatever the card held there before.
        if (s->w_status == FX_OK && n && s->w_off > h->size) {
            uint32_t size;
            if (attr_of(h->path, &size) >= 0) h->size = size;
            if (s->w_off > h->size && !set_size(s, h->path, s->w_off)) s->w_status = FX_FAILURE;
        }
        inq_take(c, r.at);
        return true;
    }

    // Any other request is whole in the queue before it is looked at. One that
    // could never fit is dropped as it arrives, and refused.
    if (len > c->inq_cap - 4) {
        if (have < 9) return false;
        const uint32_t id = r_u32(&r);
        inq_take(c, 9);
        s->skip = len - 5;
        status(c, id, FX_FAILURE);
        return true;
    }
    if (have - 4 < len) return false;
    r.n = 4 + len;
    do_request(c, type, &r);
    inq_take(c, 4 + len);
    return true;
}

bool sftp_step(conn_t *c) {
    bool moved = false;
    // Bounded, so that a long copy does not keep another client's shell waiting.
    for (uint32_t i = 0; i < 4 && !c->gone; i++) {
        if (!one(c)) break;
        moved = true;
    }
    return moved;
}

bool sftp_idle(const conn_t *c) {
    const sftp_t *s = c->sftp;
    // A WRITE whose data stopped in the middle is over too: the client was
    // killed, and over a shared login (ControlMaster) the connection lives on.
    // Waiting for the rest kept the channel, and with it that login, for ever.
    return !s->reading && (!s->writing || s->w_left) && chan_room(c) >= ANSWER_ROOM;
}

bool sftp_start(conn_t *c) {
    uint32_t cap = QUEUE_BIG;
    sftp_t *s = ubiqos_alloc_bulk(sizeof *s + cap);
    if (!s) s = ubiqos_alloc_bulk(sizeof *s + (cap = QUEUE_SMALL));
    if (!s) {
        ubiqos_write_str(UBIQOS_STDOUT, "sshd: no memory for an sftp session\r\n");
        return false;
    }
    memset(s, 0, sizeof *s);
    // The client may already have sent into the small queue: it has a window
    // from the moment the channel opened.
    const uint32_t n = inq_have(c);
    memcpy(s->queue, inq_ptr(c), n);
    c->credit += cap - c->inq_cap;
    c->inq = s->queue;
    c->inq_cap = cap;
    c->inq_at = 0;
    c->inq_n = n;
    c->sftp = s;
    return true;
}

void sftp_end(conn_t *c) {
    if (c->sftp) ubiqos_free(c->sftp);
    c->sftp = NULL;
}
