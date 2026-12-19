// The filesystem as a service process.
//
// Every filesystem call used to run inside the caller's trap, with interrupts
// off for its whole duration. Reading a few sectors survives that; zeroing a
// cluster for a new directory does not -- eight or more SPI transactions, some
// milliseconds, during which no process runs at all. The USB task is a process,
// the keyboard is bit-banged on PIO and polled every millisecond, and it was
// simply lost. That was the fourth appearance of one root cause: long work in a
// trap.
//
// So the work moves out. A filesystem call becomes a message to this process,
// which does the same thing in process context where the scheduler can take the
// processor away from it. The caller blocks in send until the reply, which is
// what it did before anyway -- a read is synchronous by nature and the client
// has nothing to do until it has its bytes.
//
// The request itself is never copied. It points into the calling process's own
// memory, which cannot change because the process is stopped, so this reads the
// same struct the utility filled in.

#include <stdint.h>
#include <stdbool.h>
#include "../common/modules.h"
#include "fat32.h"
#include "clock.h"
#include "vfs.h"
#include "io.h"
#include "usbdev.h"
#include "sdcard.h"
#include "moddir.h"
#include "keystore.h"
#include "board.h"
#include "flashmod.h"
#include "tlsf.h"
#include "config.h"

void ubiqos_print(const char *s);
// No header declares this one; main.c reaches for it the same way.
int32_t ubiqos_process_create(const ubiqos_module_header_t *module_ptr, const char *args);
void    ubiqos_cwd_inherit(int32_t parent, int32_t child);
int32_t ubiqos_kernel_thread(void (*entry)(void), uint32_t stack_bytes, uint32_t priority);
const char *ubiqos_cwd_of(int32_t pid);
static bool card_bring_up(bool try_sdio);
static bool card_mounted;
static bool load_module_from_card(const char *name);
static int32_t path_request(const ubiqos_fs_path_t *r);
bool ubiqos_msc_hand_over(void);
void ubiqos_msc_take_back(void);
bool ubiqos_msc_host_has_card(void);
// Which pool a module belongs in: SRAM if it is real-time, PSRAM otherwise.
tlsf_pool_t ubiqos_pool_for(const ubiqos_module_header_t *m);
bool ubiqos_cwd_set_of(int32_t pid, const char *abs);

static int32_t server_pid = -1;

int32_t ubiqos_fs_server_pid(void) { return server_pid; }

// Build an absolute, tidied path from one as the client typed it. Relative
// paths start at the client's current directory -- the client's, not the
// server's -- and "." and ".." are folded away here so that what the shell
// shows and what the filesystem walks are the same thing.
static void make_abs(int32_t pid, const char *in, char *out, uint32_t out_len) {
    char buf[128];
    uint32_t n = 0;

    if (!in) in = "";
    if (in[0] != '/') {
        const char *cwd = ubiqos_cwd_of(pid);
        while (cwd[n] && n < sizeof(buf) - 2) { buf[n] = cwd[n]; n++; }
        if (n == 0 || buf[n - 1] != '/') buf[n++] = '/';
    } else {
        buf[n++] = '/';
    }

    uint32_t i = 0;
    while (in[i] && n < sizeof(buf) - 2) {
        if (in[i] == '/') { i++; continue; }

        // As long as a name may now be: a component cut short here would turn
        // "/sd/a-long-name.wasm" into a path to something that is not there.
        char comp[UBIQOS_DIRNAME_MAX];
        uint32_t c = 0;
        while (in[i] && in[i] != '/' && c < sizeof(comp) - 1) comp[c++] = in[i++];
        comp[c] = 0;
        while (in[i] && in[i] != '/') i++;          // a longer component is cut

        if (comp[0] == '.' && comp[1] == 0) continue;
        if (comp[0] == '.' && comp[1] == '.' && comp[2] == 0) {
            if (n > 1) { n--; while (n > 1 && buf[n - 1] != '/') n--; }
            continue;
        }
        for (uint32_t k = 0; k < c && n < sizeof(buf) - 2; k++) buf[n++] = comp[k];
        buf[n++] = '/';
    }

    if (n > 1 && buf[n - 1] == '/') n--;            // no trailing slash except at the root
    buf[n] = 0;

    uint32_t k = 0;
    while (buf[k] && k < out_len - 1) { out[k] = buf[k]; k++; }
    out[k] = 0;
}

// A path names its volume first -- "/sd/docs/x" -- so every request begins by
// splitting that off and finding who owns the rest. A volume that is not
// mounted, and the root itself, own no files: both come back as null here and
// the request is refused, which is the same answer a missing file has always
// given.
#define VOLUME_OR_FAIL(op)                                       \
    const char *rest;                                            \
    const ubiqos_fsops_t *ops = ubiqos_vfs_split(abs, &rest);    \
    if (!ops || !ops->op) return -1

// A card that has stopped answering loses its volume.
//
// Without this the card stayed mounted and every path under /sd went on being
// accepted and failing -- and pulling a card out of a running board produced a
// screen full of driver complaints rather than "no such directory". Now the
// first failure takes /sd out of the volume table, so the answer is the one the
// user can act on, and `mount` is what puts it back.
//
// Checked here rather than in the driver because unmounting is the filesystem's
// business, and this is the one place every filesystem request passes through.
static void drop_card_if_dead(void) {
    if (!card_mounted || !ubiqos_sd_failed()) return;
    ubiqos_vfs_remove("sd");
    ubiqos_sd_forget();          // so the next mount starts from CMD0
    card_mounted = false;
    ubiqos_print("SD: the card stopped answering; /sd is unmounted\n");
}

// The files a process may not read. The kernel reads them at boot -- see
// kernel/config.c -- and what is in them is a password, so `cat /sd/config.txt`
// must not be the way round the rule that a password is typed and never shown.
//
// Both, not one: the network's credentials moved to /sd/wificfg.txt and are
// still read from config.txt for cards written before that. A rule that
// covered only the old place would have made the new one the hole.
//
// Writing is still allowed, so an editor can replace them, and so is removing.
// Renaming one is not: the new name would be readable.
// This is not a permission system: UbiqOS has no users to have permissions. It
// is two paths with one rule, which is what the secrets on the card need.
static bool is_path(const char *abs, const char *secret) {
    uint32_t i = 0;
    for (; secret[i]; i++) {
        char c = abs[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);   // FAT gives it back in caps
        if (c != secret[i]) return false;
    }
    return abs[i] == 0;
}

static bool is_secret(const char *abs) {
    return is_path(abs, "/sd/config.txt") || is_path(abs, "/sd/wificfg.txt")
        || is_path(abs, UBIQOS_KEY_FILE);
}

// The key file, which only the kernel reads or writes. Its bytes open the key
// store, so they go from the store to the card and back without passing
// through any process -- `key unattended on` asks for one and never sees it.
static int32_t key_file_read(uint8_t out[32]) {
    const char *rest = "/";
    const ubiqos_fsops_t *ops = ubiqos_vfs_split(UBIQOS_KEY_FILE, &rest);
    uint32_t size = 0;
    if (!ops || !ops->stat || !ops->read_at) return -1;
    if (ops->stat(rest, &size) < 0 || size != 32) return -1;
    return ops->read_at(rest, 0, out, 32) == 32 ? 0 : -1;
}

static bool key_file_present(void) {
    const char *rest = "/";
    const ubiqos_fsops_t *ops = ubiqos_vfs_split(UBIQOS_KEY_FILE, &rest);
    uint32_t size = 0;
    return ops && ops->stat && ops->stat(rest, &size) >= 0;
}

static int32_t key_file_write(const uint8_t token[32]) {
    const char *rest = "/";
    const ubiqos_fsops_t *ops = ubiqos_vfs_split(UBIQOS_KEY_FILE, &rest);
    if (!ops || !ops->write_at) return -1;
    if (ops->remove) ops->remove(rest);          // a fresh file, not one written over
    return ops->write_at(rest, 0, token, 32) == 32 ? 0 : -1;
}

static void key_file_remove(void) {
    const char *rest = "/";
    const ubiqos_fsops_t *ops = ubiqos_vfs_split(UBIQOS_KEY_FILE, &rest);
    if (ops && ops->remove) ops->remove(rest);
}

// -8: the wrapping is in flash but the file could not be written -- no card,
// or a card that would not take it. The store is as usable as before; asking
// again makes another file.
static int32_t key_unattended(uint32_t what) {
    if (what == 2)
        return (ubiqos_keys_unattended() ? 1 : 0) | (key_file_present() ? 2 : 0);
    if (what == 0) {
        const int32_t rc = ubiqos_keys_unattended_off();
        if (rc == 0) key_file_remove();
        return rc;
    }
    uint8_t token[32];
    int32_t rc = ubiqos_keys_unattended_on(token);
    if (rc == 0 && key_file_write(token) != 0) rc = -8;
    for (uint32_t i = 0; i < sizeof token; i++) token[i] = 0;
    return rc;
}

static int32_t handle(int32_t from, const ubiqos_msg_t *m) {
    char abs[128];

    drop_card_if_dead();

    switch (m->type) {
    case UBIQOS_MSG_FS_READ: {
        const ubiqos_fs_io_t *r = (const ubiqos_fs_io_t*)m->data;
        make_abs(from, r->name, abs, sizeof(abs));
        if (is_secret(abs)) return UBIQOS_FS_REFUSED;
        VOLUME_OR_FAIL(read_at);
        return ops->read_at(rest, r->offset, r->buf, r->len);
    }
    case UBIQOS_MSG_FS_WRITE: {
        const ubiqos_fs_io_t *r = (const ubiqos_fs_io_t*)m->data;
        make_abs(from, r->name, abs, sizeof(abs));
        VOLUME_OR_FAIL(write_at);
        return ops->write_at(rest, r->offset, r->buf, r->len);
    }
    case UBIQOS_MSG_FS_REMOVE: {
        make_abs(from, (const char*)m->data, abs, sizeof(abs));
        VOLUME_OR_FAIL(remove);
        return ops->remove(rest) ? 0 : -1;
    }
    case UBIQOS_MSG_FS_KEYSET: {
        // Here rather than in the trap: an erase holds the flash for tens of
        // milliseconds, and this thread can afford that while a trap cannot.
        ubiqos_keyreq_t *r = (ubiqos_keyreq_t*)m->data;
        if (r->op == UBIQOS_KEY_OP_DESTROY) {
            // The file goes with the store: it would open nothing now, and
            // a file that looks like a key and is not one is a puzzle later.
            const int32_t rc = ubiqos_keys_destroy();
            if (rc == 0) key_file_remove();
            return rc;
        }
        if (r->op == UBIQOS_KEY_OP_UNATTENDED) return key_unattended(r->index);
        if (r->op == UBIQOS_KEY_OP_UNLOCK) {
            const int32_t rc = ubiqos_keys_unlock(r->value, r->len);
            for (uint32_t i = 0; i < sizeof r->value; i++) r->value[i] = 0;
            return rc;
        }
        return r->len ? ubiqos_keys_set(r->name, r->value, r->len)
                      : ubiqos_keys_remove(r->name);
    }
    case UBIQOS_MSG_FS_CONFIG: {
        // An erase, like the key store's: this thread can wait it out.
        const ubiqos_cfgreq_t *r = (const ubiqos_cfgreq_t *)m->data;
        return ubiqos_config_store(r->key, r->value);
    }
    case UBIQOS_MSG_FS_RENAME: {
        const ubiqos_fs_rename_t *r = (const ubiqos_fs_rename_t*)m->data;
        char abs2[128];
        make_abs(from, r->from, abs,  sizeof(abs));
        make_abs(from, r->to,   abs2, sizeof(abs2));

        // Both ends must be the same volume. A cluster chain belongs to one
        // filesystem, so there is nothing to rename across a boundary -- it
        // would have to be a copy, and a copy that answers to "mv" is how a
        // full card loses the file it was moving.
        const char *rest_from = 0, *rest_to = 0;
        const ubiqos_fsops_t *a = ubiqos_vfs_split(abs,  &rest_from);
        const ubiqos_fsops_t *b = ubiqos_vfs_split(abs2, &rest_to);
        if (!a || a != b) return -1;
        if (!a->rename) return -1;
        // A secret may be replaced or removed, but not moved: a new name is
        // one this guard does not know, and `cat` would read it there.
        if (is_secret(abs)) return UBIQOS_FS_REFUSED;
        return a->rename(rest_from, rest_to) ? 0 : -1;
    }
    case UBIQOS_MSG_FS_MKDIR: {
        make_abs(from, (const char*)m->data, abs, sizeof(abs));
        VOLUME_OR_FAIL(mkdir);
        return ops->mkdir(rest) ? 0 : -1;
    }
    case UBIQOS_MSG_FS_RMDIR: {
        make_abs(from, (const char*)m->data, abs, sizeof(abs));
        VOLUME_OR_FAIL(rmdir);
        return ops->rmdir(rest) ? 0 : -1;
    }
    case UBIQOS_MSG_FS_OPEN: {
        const ubiqos_fs_open_t *o = (const ubiqos_fs_open_t*)m->data;
        make_abs(from, o->name, abs, sizeof(abs));
        // Write-only is allowed on the secret; anything that could read is not.
        if (is_secret(abs) && (o->flags & 3u) != UBIQOS_O_WRONLY) return UBIQOS_FS_REFUSED;
        const char *rest;
        const ubiqos_fsops_t *ops = ubiqos_vfs_split(abs, &rest);
        if (!ops) return -1;

        uint32_t size = 0;
        int32_t attr = ops->stat ? ops->stat(rest, &size) : -1;
        bool exists = attr >= 0;
        bool creating = (o->flags & (UBIQOS_O_CREAT | UBIQOS_O_TRUNC)) != 0;

        // A directory is not a file and must not open as one. It used to: the
        // check was only that the name existed, so opening a directory gave a
        // descriptor onto something with no bytes in it, and writing through
        // that descriptor was a question nobody had an answer for. UbiqOS has a
        // separate way to read a directory -- the nth entry -- and that is the
        // only way it can be read.
        if (exists && (attr & UBIQOS_ATTR_DIRECTORY)) return -1;

        // Reading something that is not there is an error, and this is the
        // moment to say so: leaving it to the first read means the caller has a
        // descriptor onto nothing and finds out later, which is how cat had to
        // tell a missing file from an empty one by the sign of a return value.
        if (!exists && !creating) return -1;

        if ((o->flags & UBIQOS_O_TRUNC) && exists && ops->remove) {
            ops->remove(rest);
            size = 0;
            exists = false;
        }

        // O_CREAT creates, now, as POSIX says: a write of nothing makes the
        // entry. It used to leave that to the first write, so an empty file
        // could not be made at all, and a create into a directory that is not
        // there was only found out at that first write. A volume with no
        // write_at is left as it was.
        if (creating && !exists && ops->write_at) {
            if (ops->write_at(rest, 0, (const uint8_t *)"", 0) < 0) return -1;
        }

        int32_t fd = ubiqos_io_open_file(abs, from);
        if (fd < 0) return -1;
        // Appending is a position, and setting it here means the caller never
        // holds a descriptor that is pointing at the wrong place.
        if ((o->flags & UBIQOS_O_APPEND) && size)
            ubiqos_io_file_seek(fd, from, (int32_t)size, UBIQOS_SEEK_SET);
        return fd;
    }
    // Seek from the end, sent here because it needs the file's length. Asked
    // of the filesystem at this moment rather than remembered from open: a
    // descriptor that has been written through is longer than it was, and a
    // cached length would send the caller to the wrong place with no sign.
    case UBIQOS_MSG_FS_SEEK: {
        const ubiqos_fs_seek_t *k = (const ubiqos_fs_seek_t*)m->data;
        const char *stored;
        uint32_t pos = 0;
        if (!ubiqos_io_file_at(k->fd, from, &stored, &pos)) return -1;

        const char *rest;
        const ubiqos_fsops_t *ops = ubiqos_vfs_split(stored, &rest);
        if (!ops || !ops->stat) return -1;

        uint32_t size = 0;
        if (ops->stat(rest, &size) < 0) return -1;

        return ubiqos_io_file_seek(k->fd, from, (int32_t)size + k->offset,
                                   UBIQOS_SEEK_SET);
    }
    case UBIQOS_MSG_FS_FDIO: {
        const ubiqos_fs_fdio_t *r = (const ubiqos_fs_fdio_t*)m->data;
        const char *stored;
        uint32_t pos = 0;
        if (!ubiqos_io_file_at(r->fd, from, &stored, &pos)) return -1;

        // The stored path is already absolute -- it was resolved when the
        // descriptor was opened, against the working directory of that moment.
        // A process that has since done cd does not move its open files.
        const char *rest;
        const ubiqos_fsops_t *ops = ubiqos_vfs_split(stored, &rest);
        if (!ops) return -1;

        int32_t n;
        if (r->write) {
            if (!ops->write_at) return -1;
            n = ops->write_at(rest, pos, r->buf, r->len);
        } else {
            if (!ops->read_at) return -1;
            n = ops->read_at(rest, pos, r->buf, r->len);
        }
        if (n > 0) ubiqos_io_file_advance(r->fd, from, (uint32_t)n);
        return n;
    }
    case UBIQOS_MSG_FS_INFO: {
        ubiqos_fs_info_t *i = (ubiqos_fs_info_t*)m->data;
        char unwanted[UBIQOS_DIRNAME_MAX];
        char *name = i->name ? i->name : unwanted;
        const bool itself = i->index == UBIQOS_FS_ITSELF;
        i->size = i->mtime = i->local = 0;
        make_abs(from, i->path, abs, sizeof(abs));
        if (!abs[1]) return itself ? UBIQOS_ATTR_DIRECTORY : ubiqos_vfs_root_nth(i->index, name, &i->size);
        const char *rest;
        const ubiqos_fsops_t *ops = ubiqos_vfs_split(abs, &rest);
        if (!ops) return -1;
        // A volume that has no times says the rest as it always did.
        if (!ops->info) {
            if (itself) return ops->stat ? ops->stat(rest, &i->size) : -1;
            return ops->stat_nth ? ops->stat_nth(rest, i->index, name, &i->size) : -1;
        }
        const int32_t attr = ops->info(rest, i->index, name, &i->size, &i->mtime);
        if (i->mtime) i->local = ubiqos_clock_to_local(i->mtime);
        return attr;
    }
    case UBIQOS_MSG_FS_TOUCH: {
        const ubiqos_fs_touch_t *t = (const ubiqos_fs_touch_t*)m->data;
        make_abs(from, t->path, abs, sizeof(abs));
        VOLUME_OR_FAIL(touch);
        return ops->touch(rest, t->utc) ? 0 : -1;
    }
    case UBIQOS_MSG_FS_STAT: {
        const ubiqos_fs_stat_t *r = (const ubiqos_fs_stat_t*)m->data;
        make_abs(from, r->name, abs, sizeof(abs));
        // The machine root is a directory that no volume owns, and saying so is
        // better than saying it does not exist.
        if (!abs[1]) { if (r->size) *r->size = 0; return UBIQOS_ATTR_DIRECTORY; }
        VOLUME_OR_FAIL(stat);
        return ops->stat(rest, r->size);
    }
    // Handing the card to the host, and taking it back. It goes through here
    // rather than straight to the USB code so that it queues behind whatever
    // the server was doing: a reply means the last write has landed, which is
    // the difference between a clean volume and one the host will find halfway
    // through a directory update.
    // Making a process, which is here rather than in the trap that asked for it
    // because a single-instance module has to be copied to the address it was
    // linked for, and that is a third of a megabyte from flash into PSRAM for
    // the interpreter. In a trap the copy runs with interrupts off and the USB
    // bus dies underneath it; here the rest of the machine keeps running.
    //
    // This server rather than a new one, because it is already the place where
    // the slow parts of starting something live: a module read off the card
    // arrives through UBIQOS_MSG_FS_LOADMOD a few lines from here.
    //
    // The descriptors and the working directory are inherited from the SENDER,
    // not from this thread. It is the shell that is starting a command, and it
    // is the shell's stdin the command should read.
    case UBIQOS_MSG_FS_EXEC: {
        const ubiqos_fs_exec_t *e = (const ubiqos_fs_exec_t*)m->data;
        extern int32_t ubiqos_process_create_for(const ubiqos_module_header_t *m,
                                                 const char *args, int32_t parent);
        int32_t pid = ubiqos_process_create_for(e->module, e->args, from);
        if (pid >= 0) {
            ubiqos_io_inherit(from, pid);
            ubiqos_cwd_inherit(from, pid);
        }
        return pid;
    }

    case UBIQOS_MSG_FS_USBDISK: {
        uintptr_t what = (uintptr_t)m->data;
        bool give_away = (what == 1);
        bool force     = (what == 2);
        if (give_away) {
            if (!card_mounted) return -1;
            ubiqos_fat_settle(true);
            if (!ubiqos_msc_hand_over()) return -1;
            ubiqos_vfs_remove("sd");
            card_mounted = false;
            ubiqos_print("USB disk: the card is the host's now; eject it there\n");
            return 0;
        }
        // Taking it back is not a mount. The card was never lost -- only lent --
        // so it is still on whatever bus it was, still initialised, and the
        // driver's state is intact. Re-running the bring-up would call
        // ubiqos_sd_init, which speaks SPI to it, and a card latches into SPI
        // the moment it is addressed that way and stays there until the power
        // is cut. Lending the card out would then cost four-bit SDIO for the
        // rest of the session, which is a steep price for copying a file.
        //
        // What does have to happen is re-reading the filesystem, because the
        // host has been writing to it: the boot sector, the FAT and every
        // cached thing this side believed about the directory are out of date.
        // Refuse while the host still has it, because it means no eject has
        // arrived. A host that ejects properly sends START_STOP_UNIT, which
        // clears this by itself -- measured 2 Sep 2026: macOS sends no
        // PREVENT/ALLOW and no SYNCHRONIZE CACHE, but it does send the eject
        // when the volume is ejected. So the flag still being set says the
        // host is holding a mounted volume, and taking the card from under it
        // leaves it hung against a device that has stopped answering. Finder
        // hangs, diskutil hangs, and the way out is to give the card back.
        //
        // Not a hard refusal: a host that has gone away -- an unplugged cable,
        // a sleeping machine -- will never send anything, and then this is the
        // only way back. `usbdisk force` says so deliberately.
        if (ubiqos_msc_host_has_card() && !force) {
            ubiqos_print("USB disk: the host has not ejected it\n");
            return -2;
        }
        ubiqos_msc_take_back();
        if (!ubiqos_fat_mount()) {
            ubiqos_print("USB disk: the card came back unreadable\n");
            return -1;
        }
        if (!card_mounted && !ubiqos_vfs_add("sd", ubiqos_fat_ops_ptr())) {
            ubiqos_print("USB disk: no room in the volume table\n");
            return -1;
        }
        card_mounted = true;
        return 0;
    }
    case UBIQOS_MSG_FS_LOADMOD:
        return load_module_from_card((const char*)m->data) ? 0 : -1;
    case UBIQOS_MSG_FS_PATH:
        return path_request((const ubiqos_fs_path_t*)m->data);
    case UBIQOS_MSG_FS_MOUNT:
        // A distinct answer, so `mount` can say which of the two it is. Saying
        // "no card, or not FAT32" about a card the host is holding sends the
        // reader looking for the wrong problem entirely.
        if (ubiqos_msc_host_has_card()) return -2;
        // Asking must not answer by doing. A bare `mount` used to mean "mount
        // over SPI", so asking which bus the card was on took it off SDIO --
        // and back is a power cycle away.
        if ((uintptr_t)m->data == UBIQOS_MOUNT_QUERY)
            return card_mounted
                       ? (int32_t)(ubiqos_sd_is_sdio() ? UBIQOS_MOUNT_SDIO
                                                       : UBIQOS_MOUNT_SPI)
                       : -1;
        // Talking to the card can take a second when there is none in the slot,
        // which is a reason for this to be asked for rather than attempted
        // behind every failed listing.
        return card_bring_up((uintptr_t)m->data == UBIQOS_MOUNT_SDIO) ? 0 : -1;
    case UBIQOS_MSG_FS_DIR: {
        const ubiqos_fs_dir_t *d = (const ubiqos_fs_dir_t*)m->data;
        make_abs(from, d->path, abs, sizeof(abs));
        // The root is owned by nobody, so listing it lists the volumes. That is
        // the one directory no filesystem can answer for.
        if (!abs[1]) return ubiqos_vfs_root_nth(d->index, d->name, d->size);
        VOLUME_OR_FAIL(stat_nth);
        return ops->stat_nth(rest, d->index, d->name, d->size);
    }
    case UBIQOS_MSG_FS_CHDIR: {
        make_abs(from, (const char*)m->data, abs, sizeof(abs));
        // The directory has to exist, and listing its first entry is the
        // cheapest way to ask: even an empty one still has "." in it, so a real
        // directory always answers. The root is taken on trust.
        char name[UBIQOS_DIRNAME_MAX];
        uint32_t size = 0;
        if (abs[1]) {
            const char *rest;
            const ubiqos_fsops_t *ops = ubiqos_vfs_split(abs, &rest);
            if (!ops) return -1;
            // A volume's own root is taken on trust, as the machine root always
            // was: an empty FAT root has no entries to prove itself with.
            if (rest[1] && (!ops->stat_nth || ops->stat_nth(rest, 0, name, &size) < 0))
                return -1;
        }
        return ubiqos_cwd_set_of(from, abs) ? 0 : -1;
    }
    default:
        return -1;
    }
}

// --- THE CARD ------------------------------------------------------------
// All of it, here, and none of it in main. Two reasons, and the second is the
// one that cost a boot.
//
// The card must be asked for SDIO before anything speaks SPI to it: it latches
// into SPI mode the moment it is addressed that way and stays there until the
// power is cut. So whoever brings it up has to be the first to touch it, and
// that used to be main.
//
// And it cannot be main, because the driver's waits are unbounded -- upstream
// marks them "todo not forever" -- and main runs before the scheduler. A hang
// there takes the console and USB with it and leaves the BOOTSEL button. Here
// it costs this one process, and the shell, the screen and the keyboard carry
// on, which is the difference between a fault you can look at and a dark board.
extern tlsf_pool_t ubiqos_mem_pool;
extern tlsf_pool_t ubiqos_bulk_pool;
void ubiqos_print_u32(uint32_t v);

// One module off the card, by name, because something is trying to run it.
//
// Nothing is read at mount. That was the other way round until 2 Sep 2026:
// every .MOD on the card was read at mount and kept for the session, run or
// not. What that bought was the revision check -- a newer build on the card
// superseding the one in flash -- and Ulf's recollection of OS-9, where the
// revision number was there so a later version could be pushed into an EPROM
// socket, is that nothing scanned a disk to patch ROM modules. It does not any
// more here either. Flash modules already worked this way: adopt_from_flash
// gives one a directory entry when something runs it and drops it afterwards.
//
// The file is read twice on purpose. The first read is the header alone, which
// says how long the module is and whether it wants real time -- and therefore
// which pool it belongs in. Reading the header first means the body is
// allocated once, at its own size, in the right place. The old scan used a
// fixed 32 kB staging buffer for every module regardless.
// The search path. Each entry is a directory with its volume first; the loader
// tries them in order and takes the first file that is a module. "/sd" is what
// the loader always did -- the root of the card -- so a machine nobody has
// told otherwise behaves as it did before the path existed.
static char search_path[UBIQOS_PATH_MAX] = "/sd";

// Every entry must name a volume, which is to say start with a slash, and
// none may be empty: "/sd::/tmp" is a typing mistake, not a request for the
// current directory. Whether the directories exist is not checked -- the card
// may come later, and a path is allowed to name one that is not there yet.
static bool path_is_valid(const char *p) {
    uint32_t n = 0;
    bool entry_start = true;
    for (; p[n]; n++) {
        if (n >= UBIQOS_PATH_MAX - 1) return false;
        if (entry_start && p[n] != '/') return false;
        entry_start = p[n] == ':';
    }
    return n == 0 || !entry_start;         // not ending in a colon
}

static int32_t path_request(const ubiqos_fs_path_t *r) {
    if (r->set) {
        if (!path_is_valid(r->set)) return -1;
        uint32_t i = 0;
        for (; r->set[i]; i++) search_path[i] = r->set[i];
        search_path[i] = 0;
    }
    if (r->out && r->cap) {
        uint32_t i = 0;
        for (; search_path[i] && i + 1 < r->cap; i++) r->out[i] = search_path[i];
        r->out[i] = 0;
    }
    return 0;
}

// Is this file a module? Four bytes decide, not the name.
static bool is_module_file(const ubiqos_fsops_t *ops, const char *file) {
    uint32_t sync = 0;
    return ops->read_at(file, 0, (uint8_t*)&sync, 4) == 4 && sync == UBIQOS_SYNC_CODE;
}

static bool load_module_from_card(const char *name) {
    // The name as given, and then the name with .mod after it.
    //
    // There is no extension requirement any more. A module file may be called
    // whatever the module is called, and .mod is a habit the card already has
    // rather than a rule -- so both are tried, the bare name first.
    //
    // What decides whether a file holds a module is the file, not its name:
    // four bytes are read and compared with the sync code before anything else
    // happens. That is the check the extension was standing in for, and it is
    // the real one -- a file called foo.mod containing a photograph was, until
    // now, read as far as a header before anybody noticed.
    //
    // A name too long to be a filename is refused rather than cut. Cutting is
    // what made "hibouair&" -- a mistyped command line, with the ampersand
    // meant for the shell -- load hibouair.mod and start the scanner, with the
    // log reading "Loaded hibouair& from /sd" as though it had worked.
    // A whole path -- "/tmp/hello" -- names one file, and the module takes the
    // last part of it for its name, without a .mod. That is how a program just
    // built somewhere off the search path is run: Blixt writes its output to
    // /tmp and starts it from there.
    char dir[UBIQOS_PATH_MAX];
    char file[UBIQOS_PATH_MAX + UBIQOS_NAME_LEN + 8];
    char base[UBIQOS_NAME_LEN];
    const ubiqos_fsops_t *ops = 0;
    bool found = false;
    if (name[0] == '/') {
        uint32_t len = 0, slash = 0;
        while (name[len]) {
            if (name[len] == '/') slash = len;
            if (++len >= UBIQOS_PATH_MAX) return false;
        }
        uint32_t b = 0;
        for (uint32_t i = slash + 1; i < len; i++) {
            if (b >= UBIQOS_NAME_LEN - 1) return false;
            base[b++] = name[i];
        }
        if (b > 4 && base[b - 4] == '.' && base[b - 3] == 'm' && base[b - 2] == 'o' && base[b - 1] == 'd')
            b -= 4;
        base[b] = 0;
        if (!b) return false;
        for (uint32_t i = 0; i < slash; i++) dir[i] = name[i];
        dir[slash ? slash : 1] = 0;
        if (!slash) dir[0] = '/';
        const char *rest = "/";
        ops = ubiqos_vfs_split(name, &rest);
        if (!ops || !ops->stat || !ops->read_at) return false;
        uint32_t f = 0;
        for (const char *r = rest; *r && f < sizeof file - 5; r++) file[f++] = *r;
        file[f] = 0;
        if (is_module_file(ops, file)) found = true;
        else {
            file[f] = '.'; file[f+1] = 'm'; file[f+2] = 'o'; file[f+3] = 'd'; file[f+4] = 0;
            found = is_module_file(ops, file);
        }
        if (!found) return false;
        name = base;
    }

    uint32_t n = 0;
    while (name[n]) {
        if (n >= UBIQOS_NAME_LEN - 1 || name[n] == '/') return false;
        n++;
    }
    if (!n) return false;

    // Then each directory on the path in turn. An entry is copied out so that
    // it can be split: "/sd/bin" is volume sd, and "/bin" within it.
    const char *p = found ? "" : search_path;
    while (*p && !found) {
        uint32_t d = 0;
        while (*p && *p != ':') dir[d++] = *p++;
        dir[d] = 0;
        if (*p == ':') p++;

        const char *rest = "/";
        ops = ubiqos_vfs_split(dir, &rest);
        // A volume that cannot be read as files -- /dev -- has nothing to load.
        if (!ops || !ops->stat || !ops->read_at) continue;

        uint32_t f = 0;
        for (const char *r = rest; *r; r++) file[f++] = *r;
        if (file[f - 1] != '/') file[f++] = '/';
        for (uint32_t i = 0; i < n; i++) file[f++] = name[i];
        file[f] = 0;
        if (is_module_file(ops, file)) { found = true; break; }
        file[f] = '.'; file[f+1] = 'm'; file[f+2] = 'o'; file[f+3] = 'd'; file[f+4] = 0;
        if (is_module_file(ops, file)) { found = true; break; }
    }
    if (!found) return false;

    uint32_t size = 0;
    if (ops->stat(file, &size) < 0 || !size) return false;

    ubiqos_module_header_t hdr;
    if (ops->read_at(file, 0, (uint8_t*)&hdr, sizeof hdr) != (int32_t)sizeof hdr)
        return false;
    if (hdr.module_size > size) return false;      // a header that outruns its file

    tlsf_pool_t pool = ubiqos_pool_for(&hdr);
    uint8_t *image = ubiqos_tlsf_malloc(pool, hdr.module_size);
    if (!image) { ubiqos_print("SD: no room for module\n"); return false; }

    bool ok = ops->read_at(file, 0, image, hdr.module_size) == (int32_t)hdr.module_size
              && ubiqos_moddir_add_image(image, hdr.module_size, name);
    if (!ok) {
        ubiqos_tlsf_free(pool, image);
        return false;
    }
    ubiqos_print("Loaded ");
    ubiqos_print(name);
    ubiqos_print(" from ");
    ubiqos_print(dir);
    ubiqos_print("\n");
    return true;
}

// Which bus, asked for by name. The two are not interchangeable and cannot be
// tried in turn: the card latches into SPI as soon as it is addressed that way
// and stays there until the power is cut, so a failed SDIO attempt after a
// successful SPI mount is not a card that refused -- it is a card that can no
// longer hear the question. Falling back automatically therefore spends the one
// chance at SDIO on the first `ls` anyone types.
//
// SDIO used to black the screen out on every attempt, and that is fixed: it was
// spoop() in the vendored driver reprogramming DMA channel 3, which the video
// chain owns. With it gone, the DMA read address was sampled three times across
// a `mount sdio` and was walking the framebuffer each time. The bystanders the
// old comment here accused are innocent -- the driver's own channels are 8-11
// and its PIO block is PIO1, while video runs on DMA 1-3 and HSTX and the USB
// host on PIO0, so none of them overlap.
//
// What is still true is that those four channels are hardcoded and never
// claimed, so the DMA allocator will hand 8-11 out to whoever asks next and
// nothing will complain until both are running.
//
// So SDIO stays behind a word the user types, but for the reason above this
// paragraph rather than this one: a wrong guess costs the card's one chance.
static bool card_bring_up(bool try_sdio) {
    // Not while the host has it. Without this the whole arrangement is
    // decoration: `usbdisk` then `mount` puts the card under two filesystems
    // that each cache its directory and free-cluster map, and the volume is
    // ruined by whichever writes second.
    //
    // This is not hypothetical. The first end-to-end test went usbdisk, copy a
    // file on the Mac, eject, mount -- and the mount succeeded even though the
    // eject had never reached the board. macOS unmounted the volume and stopped
    // asking, without sending START_STOP_UNIT, so tud_msc_start_stop_cb never
    // ran and the card was still the host's as far as this was concerned.
    //
    // Which makes `usbdisk off` the ordinary way back rather than the exception:
    // an eject is a courtesy the host may or may not extend, and this cannot be
    // built on it.

    if (card_mounted) ubiqos_fat_settle(true);     // a mount begins by forgetting

    // What the detect pin says, reported and not acted on. See the note on
    // ubiqos_sd_present: with a card in the slot it reads as empty, so gating
    // the mount on it stopped the machine mounting a card that was there.
    if (try_sdio) {
        if (!ubiqos_sd_try_sdio() || !ubiqos_fat_mount()) {
            ubiqos_print("SD: no SDIO -- no card, or SPI was asked for first\n");
            return false;
        }
        ubiqos_print("SD: four-bit SDIO\n");
    } else {
        if (!ubiqos_sd_init() || !ubiqos_fat_mount()) {
            ubiqos_print("SD: no card, or not FAT32\n");
            return false;
        }
        ubiqos_print("SD: SPI\n");
    }
    // It becomes /sd. The name is the volume's, not the filesystem's: a
    // LittleFS partition or a USB stick would come in the same way under its
    // own name, and nothing above here would know the difference.
    if (!ubiqos_vfs_add("sd", ubiqos_fat_ops_ptr())) {
        ubiqos_print("SD: no room in the volume table\n");
        return false;
    }
    card_mounted = true;
    return true;
}

// The boot script, run once, by a shell like any other. It is a shell rather
// than something new because the shell already knows how to run a line, and
// its stdin is already a descriptor: point path 0 at a file instead of a
// console and the same loop reads a script. "script" tells it to keep quiet --
// no banner, no prompt, and above all no terminal-width probe, which would eat
// the first 150 ms of the file waiting for a cursor report.
//
// It is started, not waited for. The system is up either way, and a script that
// blocks holds up nothing but itself.
#define STARTUP_PATH "/sd/startup"

// Where a process started by the system says what it has to say: the screen if
// there is one, the USB console if not, and the serial terminal on a board with
// neither -- the NUCLEO-H563ZI, whose only console is the ST-LINK's.
static const char *console_name(void) {
    if (ubiqos_io_has_device("con")) return "con";
    if (ubiqos_io_has_device("usb")) return "usb";
    return "term";
}

// With no script on a card, the board's own: a data module called "startup" in
// its module image -- see boards/*-startup.c. A card's script wins, so that
// what a board does at boot can still be changed without building anything.
#define STARTUP_MODULE "startup"

static void run_startup_module(void) {
    const char *stored = ubiqos_moddir_match(STARTUP_MODULE);
    const ubiqos_module_header_t *d = stored ? ubiqos_moddir_link(stored) : 0;
    if (!d) return;                                      // none, nothing to say
    const bool data = (d->type_lang >> 8) == UBIQOS_TYPE_DATA;
    ubiqos_moddir_unlink(d);
    if (!data) return;

    const char *sh = ubiqos_moddir_match("sh");
    const ubiqos_module_header_t *m = sh ? ubiqos_moddir_link(sh) : 0;
    int32_t pid = m ? ubiqos_process_create(m, "module " STARTUP_MODULE) : -1;
    if (pid < 0) { ubiqos_print("startup: no shell to run it\n"); return; }

    const char *console = console_name();
    ubiqos_io_open_as(console, pid, UBIQOS_STDOUT);
    ubiqos_io_open_as(console, pid, UBIQOS_STDERR);

    ubiqos_print("Running the " STARTUP_MODULE " module\n");
}

static void run_startup_script(void) {
    uint32_t size = 0;
    if (!card_mounted || ubiqos_fat_stat("startup", &size) < 0) {
        run_startup_module();
        return;
    }

    const char *sh = ubiqos_moddir_match("sh");
    const ubiqos_module_header_t *m = sh ? ubiqos_moddir_link(sh) : 0;
    int32_t pid = m ? ubiqos_process_create(m, "script") : -1;
    if (pid < 0) { ubiqos_print("startup: no shell to run it\n"); return; }

    // A new process has no paths, so the file lands on 0 -- but take the
    // number the call gives rather than trusting that, and put it on stdin.
    int32_t in = ubiqos_io_open_file(STARTUP_PATH, pid);
    if (in < 0) { ubiqos_print("startup: could not open " STARTUP_PATH "\n"); return; }
    if (in != UBIQOS_STDIN) ubiqos_io_dup(in, UBIQOS_STDIN, pid);

    const char *console = console_name();
    ubiqos_io_open_as(console, pid, UBIQOS_STDOUT);
    ubiqos_io_open_as(console, pid, UBIQOS_STDERR);

    ubiqos_print("Running " STARTUP_PATH "\n");
}

// The key file, if there is one: the store opened at boot with nobody there,
// and then what `key unlock` would do next -- `wifi auto` and sshd -- by
// running `key opened`, so that it is the same code saying the same things on
// the console. Before the startup script, so that the script finds the store
// open and the network on its way.
#if UBIQOS_KEYS_OPEN_BY_DEFAULT
// A board that asks for it -- see its header -- has a store sealed under a
// passphrase that is written here, and so is known to everyone: it is made at
// the first boot and opened at every one after. A store that somebody has
// sealed under a passphrase of their own does not open with this one, and
// stays shut until they type it.
#define UBIQOS_KEYS_DEFAULT_PASS "ubiqos: open by default"

static bool open_by_default(void) {
    const uint32_t was = ubiqos_keys_state();
    if (was == UBIQOS_KEYS_OPEN) return true;
    const char *p = UBIQOS_KEYS_DEFAULT_PASS;
    uint32_t n = 0;
    while (p[n]) n++;
    if (ubiqos_keys_unlock((const uint8_t *)p, n) < 0) {
        ubiqos_print("Keys: sealed under a passphrase of its own; 'key unlock' opens it\n");
        return false;
    }
    ubiqos_print(was == UBIQOS_KEYS_EMPTY
        ? "Keys: a new store, open by default -- this board keeps no secret from its debugger\n"
        : "Keys: open by default -- this board keeps no secret from its debugger\n");
    return true;
}
#endif

static void run_key_opened(void);

static void unlock_from_card(void) {
#if UBIQOS_KEYS_OPEN_BY_DEFAULT
    if (open_by_default()) { run_key_opened(); return; }
#endif
    if (ubiqos_keys_state() != UBIQOS_KEYS_LOCKED || !ubiqos_keys_unattended()) return;
    uint8_t token[32];
    if (key_file_read(token) != 0) {
        ubiqos_print("Keys: no " UBIQOS_KEY_FILE "; 'key unlock' opens the store\n");
        return;
    }
    const int32_t rc = ubiqos_keys_unlock_file(token);
    for (uint32_t i = 0; i < sizeof token; i++) token[i] = 0;
    if (rc != 0) {
        ubiqos_print("Keys: " UBIQOS_KEY_FILE " does not open this store\n");
        return;
    }
    ubiqos_print("Keys: unlocked by " UBIQOS_KEY_FILE "\n");
    run_key_opened();
}

// What `key unlock` does after opening the store -- `wifi auto`, sshd -- run
// as `key opened`, so that it is the same code saying the same things.
static void run_key_opened(void) {
    const char *k = ubiqos_moddir_match("key");
    const ubiqos_module_header_t *m = k ? ubiqos_moddir_link(k) : 0;
    const int32_t pid = m ? ubiqos_process_create(m, "opened") : -1;
    if (pid < 0) { ubiqos_print("Keys: could not run 'key opened'\n"); return; }
    const char *console = console_name();
    ubiqos_io_open_as(console, pid, UBIQOS_STDOUT);
    ubiqos_io_open_as(console, pid, UBIQOS_STDERR);
}

// The programs in flash that asked to start with the system -- see
// UBIQOS_ATTR_AUTOSTART. After the script, so that a card can still set things
// up first; with no card these are the only thing that makes the machine do
// anything, which is the point. An application region whose program waited for
// somebody to type its name left the boot text on the screen after a reset.
//
// Output to the console, as the script has, and no input: nothing started here
// should be reading keys from under the shell.
static void run_autostart(void) {
    char name[UBIQOS_NAME_LEN];
    for (uint32_t i = 0; ; i++) {
        const ubiqos_module_header_t *h = ubiqos_flash_nth(i, name);
        if (!h) return;
        if ((h->type_lang >> 8) != UBIQOS_TYPE_PROGRAM) continue;
        if (!((h->attr_rev >> 8) & UBIQOS_ATTR_AUTOSTART)) continue;

        const char *match = ubiqos_moddir_match(name);
        const ubiqos_module_header_t *m = match ? ubiqos_moddir_link(match) : 0;
        const int32_t pid = m ? ubiqos_process_create(m, name) : -1;
        if (pid < 0) {
            ubiqos_print("autostart: could not start ");
            ubiqos_print(name);
            ubiqos_print("\n");
            continue;
        }

        const char *console = console_name();
        ubiqos_io_open_as(console, pid, UBIQOS_STDOUT);
        ubiqos_io_open_as(console, pid, UBIQOS_STDERR);

        ubiqos_print("Started ");
        ubiqos_print(name);
        ubiqos_print("\n");
    }
}

static void fs_thread(void) {
    // The card is brought up here, in a process, and this is the only place it
    // can be. Not in main: that runs before the scheduler, so a driver that
    // stalls takes the console and USB with it and the BOOTSEL button is the
    // way back. Here a stall costs one process.
    //
    // Over SPI, and not over SDIO, however tempting the speed is.
    //
    // This did auto-mount SDIO for one build, and it worked until something
    // wrote. Reading over four bits is proven -- 100000 bytes verified byte for
    // byte -- but nothing had ever written over it, because until this function
    // existed the default bus was SPI and every write ever tested went that
    // way. The first `echo > /sd/startup` on SDIO wedged the data state machine
    // and the driver printed "gave up waiting" onto the screen for as long as
    // the board was powered: the retry above it never stops, and the filesystem
    // server at priority 22 starves the shell at 16, so there is no way to type
    // anything at a board that is still running.
    //
    // So the automatic bus is the one that is proven in both directions. `mount
    // sdio` still exists for reading, and it is worth having -- but it must not
    // be what a machine picks for itself before anyone has asked for it.
    // SPI, because it is the bus that can be written to. SDIO reads faster and
    // is reachable with `mount sdio` after a power cycle, but a machine must
    // not choose for itself a bus on which the first write wedges the card.
    // SDIO first, SPI second. The order is the only one that works: a card
    // latches into SPI the moment it is addressed that way and stays there
    // until the power is cut, so SPI first would spend the one chance at four
    // bits. A failed SDIO attempt never speaks SPI and leaves the card able to
    // answer either way, so falling back costs nothing.
    // Only if there is a driver to do it with. A board whose module list has
    // no sdlib has no SD support built at all, and trying anyway printed two
    // lines about a card -- which is a wrong answer to a question nobody asked.
    extern bool ubiqos_sd_have_driver(void);
    if (!ubiqos_sd_have_driver()) {
        ubiqos_print("SD: no driver in this build; the card is not read\n");
    } else if (!card_bring_up(true)) {
        card_bring_up(false);
    }

    // Before the script, and before anything else can be told a hostname:
    // mDNS announces once, and a name corrected afterwards is worse than a
    // name that arrives a moment later.
    ubiqos_config_read();

    unlock_from_card();
    run_startup_script();
    run_autostart();

    for (;;) {
        ubiqos_msg_t m;
        // With something left to tell the card about a file that grows, the
        // first quiet moment is when to tell it.
        int32_t from = ubiqos_receive_tmo(&m, ubiqos_fat_settle(false) ? 250 : UBIQOS_TIMEOUT_FOREVER);
        if (from == UBIQOS_RECV_TIMEOUT) {
            ubiqos_fat_settle(true);
            drop_card_if_dead();
            continue;
        }
        if (from < 0) continue;              // -2 would mean an unanswered one
        ubiqos_reply(handle(from, &m));
    }
}

void ubiqos_fs_start_server(void) {
    // Below the USB task and the console, above a shell. It holds the card's
    // only buffers, so there is exactly one of it and no locking to get wrong.
    server_pid = ubiqos_kernel_thread(fs_thread, 4096, UBIQOS_PRIO_FS);
    if (server_pid < 0) {
        ubiqos_print("FS: could not start its service process\n");
        // Nothing will ever read the card, so nothing should wait for it.
        ubiqos_config_give_up();
    }
}
