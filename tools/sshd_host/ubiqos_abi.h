// A UbiqOS that is a process on a Mac, as far as sshd can tell. See README.md.
//
// It is put where sshd looks for common/ubiqos_abi.h. Only what sshd uses is
// here, and where the board is awkward this is awkward in the same way: FAT
// will not rename onto a file that exists, leaves old bytes in a gap, and
// cannot shorten a file; sockets take and give a little at a time and never
// wait; a pipe holds 127 bytes.

#ifndef UBIQOS_HOST_ABI_H
#define UBIQOS_HOST_ABI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define UBIQOS_MEM_SIZE(n) extern int host_mem_size_unused
#define UBIQOS_STDIN  0
#define UBIQOS_STDOUT 1
#define UBIQOS_STDERR 2
#define UBIQOS_ATTR_DIRECTORY 0x10
#define UBIQOS_DIRNAME_MAX 65u
#define UBIQOS_FS_REFUSED (-2)
#define UBIQOS_NET_LWIP 1u
#define UBIQOS_PS_ZOMBIE 9
#define UBIQOS_PS_SLOTS 8u
#define UBIQOS_NAME_LEN 32
#define SYS_MEMINFO 0u
#define UBIQOS_MEM_SOCKETS 0u

#define UBIQOS_KEYS_OPEN 2
#define UBIQOS_KEY_OP_STATE  1u
#define UBIQOS_KEY_OP_DERIVE 2u
#define UBIQOS_KEY_OP_MATCH  3u
typedef struct {
    char     name[32];
    uint32_t op, index, len, fingerprint;
    uint8_t  value[128];
} ubiqos_keyreq_t;

typedef struct { uint32_t pid, state, priority, mem_size; char name[UBIQOS_NAME_LEN]; } ubiqos_psinfo_t;
typedef struct { char b[256]; uint32_t n; } ubiqos_line_t;

int32_t  ubiqos_syscall(uint32_t id, uint32_t a, uint32_t b, uint32_t c);
uint32_t ubiqos_ticks_now(void);
int32_t  ubiqos_sleep(uint32_t ms);
int32_t  ubiqos_random_trng(void *buf, uint32_t len);
void    *ubiqos_alloc_bulk(uint32_t size);
int32_t  ubiqos_free(void *p);
int32_t  ubiqos_key_op(uint32_t op, ubiqos_keyreq_t *r);

int32_t  ubiqos_write_str(int32_t path, const char *s);
void     ubiqos_line_reset(ubiqos_line_t *l);
void     ubiqos_line_str(ubiqos_line_t *l, const char *s);
void     ubiqos_line_u32(ubiqos_line_t *l, uint32_t v);
int32_t  ubiqos_line_flush(int32_t path, ubiqos_line_t *l);
bool     ubiqos_help(int argc, char **argv, const char *usage);

int32_t  ubiqos_sock_listen_on(uint32_t stack, uint16_t port);
int32_t  ubiqos_sock_announce(int32_t sock, const char *service);
int32_t  ubiqos_sock_accept(int32_t server);
int32_t  ubiqos_sock_recv(int32_t sock, uint8_t *buf, uint32_t len);
int32_t  ubiqos_sock_send(int32_t sock, const uint8_t *buf, uint32_t len);
int32_t  ubiqos_sock_close(int32_t sock);
int32_t  ubiqos_sock_state(int32_t sock);

int32_t  ubiqos_pipepair(int32_t fds[2]);
int32_t  ubiqos_dup(int32_t path, int32_t new_path);
int32_t  ubiqos_close(int32_t path);
int32_t  ubiqos_read(int32_t path, void *buf, uint32_t len);
int32_t  ubiqos_readable(int32_t path);
int32_t  ubiqos_writable(int32_t path);
int32_t  ubiqos_write_some(int32_t path, const void *buf, uint32_t len);
int32_t  ubiqos_exec(const char *name, const char *args);
int32_t  ubiqos_psinfo(uint32_t slot, ubiqos_psinfo_t *out);
int32_t  ubiqos_interrupt(int32_t path);
int32_t  ubiqos_hangup(int32_t path);

int32_t  ubiqos_fs_stat(const char *name, uint32_t *size);
#define UBIQOS_FS_ITSELF 0xffffffffu
typedef struct { const char *path; uint32_t index; char *name; uint32_t size, mtime, local; } ubiqos_fs_info_t;
int32_t  ubiqos_fs_info(ubiqos_fs_info_t *i);
int32_t  ubiqos_fs_touch(const char *path, uint32_t utc);
void     ubiqos_civil(uint32_t t, uint32_t out[6]);
int32_t  ubiqos_fs_read(const char *name, uint32_t offset, void *buf, uint32_t len);
int32_t  ubiqos_fs_write(const char *name, uint32_t offset, const void *buf, uint32_t len);
int32_t  ubiqos_fs_remove(const char *name);
int32_t  ubiqos_fs_rename(const char *from, const char *to);
int32_t  ubiqos_fs_dir_at(const char *path, uint32_t index, char *name_out, uint32_t *size_out);
int32_t  ubiqos_mkdir(const char *path);
int32_t  ubiqos_rmdir(const char *path);

#endif
