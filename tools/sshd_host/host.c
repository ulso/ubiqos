// The other half of ubiqos_abi.h here: UbiqOS's calls, made of a Mac's.
//
//   SSHD_ROOT   the directory that is the board's root: sd, tmp and var in it
//   SSHD_PASS   the password ssh.password would be
//   SSHD_POOL   how many bytes the kernel's pool has; a great many if unset
//   SSHD_SLOW   milliseconds every call on a file takes, as a card's would

#include "ubiqos_abi.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

// --- the machine ---

int32_t ubiqos_syscall(uint32_t id, uint32_t a, uint32_t b, uint32_t c) { (void)id; (void)a; (void)b; (void)c; return 0; }

// Starting near the wrap, so that every comparison of times crosses it.
uint32_t ubiqos_ticks_now(void) {
    struct timespec t;
    static uint64_t first;
    clock_gettime(CLOCK_MONOTONIC, &t);
    const uint64_t ms = (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
    if (!first) first = ms;
    return (uint32_t)(ms - first + 0xffffffffu - 5000u);
}
int32_t ubiqos_sleep(uint32_t ms) { usleep(ms * 1000u); return 0; }
int32_t ubiqos_random_trng(void *buf, uint32_t len) { arc4random_buf(buf, len); return (int32_t)len; }

static size_t used;
void *ubiqos_alloc_bulk(uint32_t size) {
    const char *pool = getenv("SSHD_POOL");
    if (pool && used + size > strtoul(pool, NULL, 0)) return NULL;
    size_t *p = malloc(sizeof(size_t) * 2 + size);
    p[0] = size;
    used += size;
    memset(p + 2, 0xa5, size);                   // the kernel gives no zeroes either
    return p + 2;
}
int32_t ubiqos_free(void *q) {
    size_t *p = (size_t *)q - 2;
    used -= p[0];
    free(p);
    return 0;
}

int32_t ubiqos_key_op(uint32_t op, ubiqos_keyreq_t *r) {
    switch (op) {
    case UBIQOS_KEY_OP_STATE:  return UBIQOS_KEYS_OPEN;
    case UBIQOS_KEY_OP_DERIVE: memset(r->value, 0x42, 32); r->len = 32; return 0;
    case UBIQOS_KEY_OP_MATCH: {
        const char *pw = getenv("SSHD_PASS");
        return pw && strlen(pw) == r->len && memcmp(pw, r->value, r->len) == 0 ? 0 : -1;
    }
    default: return -1;
    }
}

// --- talking ---

int32_t ubiqos_write_str(int32_t path, const char *s) { return (int32_t)write(path, s, strlen(s)); }
void ubiqos_line_reset(ubiqos_line_t *l) { l->n = 0; }
void ubiqos_line_str(ubiqos_line_t *l, const char *s) { while (*s && l->n < sizeof l->b) l->b[l->n++] = *s++; }
void ubiqos_line_u32(ubiqos_line_t *l, uint32_t v) { char t[12]; snprintf(t, sizeof t, "%u", v); ubiqos_line_str(l, t); }
int32_t ubiqos_line_flush(int32_t path, ubiqos_line_t *l) { const int32_t r = (int32_t)write(path, l->b, l->n); l->n = 0; return r; }
bool ubiqos_help(int argc, char **argv, const char *usage) {
    if (argc < 2 || strcmp(argv[1], "-h")) return false;
    puts(usage);
    return true;
}

// --- the network: lwIP's manners ---

static void unwaiting(int fd) {
    fcntl(fd, F_SETFL, O_NONBLOCK);
    fcntl(fd, F_SETFD, FD_CLOEXEC);
}

int32_t ubiqos_sock_announce(int32_t sock, const char *service) { (void)sock; (void)service; return -1; }

int32_t ubiqos_sock_listen_on(uint32_t stack, uint16_t port) {
    (void)stack;
    const int fd = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    if (bind(fd, (struct sockaddr *)&a, sizeof a) || listen(fd, 8)) { perror("listen"); exit(1); }
    unwaiting(fd);
    signal(SIGPIPE, SIG_IGN);
    return fd;
}
int32_t ubiqos_sock_accept(int32_t server) {
    const int fd = accept(server, NULL, NULL), one = 1;
    if (fd < 0) return -1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    unwaiting(fd);
    return fd;
}
// Never more than the board's window, and usually an odd piece of it.
int32_t ubiqos_sock_recv(int32_t sock, uint8_t *buf, uint32_t len) {
    uint32_t most = arc4random_uniform(4) ? 2920 : 1 + arc4random_uniform(1460);
    const ssize_t r = recv(sock, buf, len < most ? len : most, 0);
    if (r > 0) return (int32_t)r;
    return r < 0 && (errno == EAGAIN || errno == EINTR) ? 0 : -1;
}
int32_t ubiqos_sock_send(int32_t sock, const uint8_t *buf, uint32_t len) {
    if (!arc4random_uniform(8)) return 0;
    uint32_t most = arc4random_uniform(4) ? 5840 : 1 + arc4random_uniform(1460);
    const ssize_t r = send(sock, buf, len < most ? len : most, 0);
    if (r > 0) return (int32_t)r;
    return r < 0 && (errno == EAGAIN || errno == EINTR || errno == ENOBUFS) ? 0 : -1;
}
int32_t ubiqos_sock_close(int32_t sock) { return close(sock); }
int32_t ubiqos_sock_state(int32_t sock) { (void)sock; return 0; }

// --- pipes and the shell, which is this machine's own ---

#define KIDS 8
static pid_t kid[KIDS];
static int   kid_fd[KIDS];
static int   last_pair = -1;

int32_t ubiqos_pipepair(int32_t fds[2]) {
    int s[2], small = 2048;
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, s)) return -1;
    setsockopt(s[0], SOL_SOCKET, SO_SNDBUF, &small, sizeof small);
    unwaiting(s[0]);
    fcntl(s[1], F_SETFD, FD_CLOEXEC);
    fds[0] = last_pair = s[0];
    fds[1] = s[1];
    return 0;
}
int32_t ubiqos_dup(int32_t path, int32_t to) {
    if (to >= 0) return dup2(path, to);
    const int fd = fcntl(path, F_DUPFD_CLOEXEC, 3);
    return fd;
}
int32_t ubiqos_close(int32_t path) { return close(path); }
int32_t ubiqos_read(int32_t path, void *buf, uint32_t len) { return (int32_t)read(path, buf, len < 127 ? len : 127); }
int32_t ubiqos_readable(int32_t path) {
    struct pollfd p = { .fd = path, .events = POLLIN };
    return poll(&p, 1, 0) == 1 && (p.revents & POLLIN) ? 1 : 0;
}
int32_t ubiqos_writable(int32_t path) {
    struct pollfd p = { .fd = path, .events = POLLOUT };
    return poll(&p, 1, 0) == 1 && (p.revents & POLLOUT) ? 1 : 0;
}
int32_t ubiqos_write_some(int32_t path, const void *buf, uint32_t len) {
    const ssize_t r = write(path, buf, len < 127 ? len : 127);
    return r < 0 ? 0 : (int32_t)r;
}
int32_t ubiqos_exec(const char *name, const char *args) {
    (void)name; (void)args;
    for (int i = 0; i < KIDS; i++) {
        if (kid[i]) continue;
        const pid_t p = fork();
        if (p == 0) {
            setpgid(0, 0);
            chdir(getenv("SSHD_ROOT"));
            execl("/bin/sh", "sh", NULL);
            _exit(127);
        }
        kid[i] = p;
        kid_fd[i] = last_pair;
        return p;
    }
    return -1;
}
int32_t ubiqos_psinfo(uint32_t slot, ubiqos_psinfo_t *out) {
    if (slot >= KIDS || !kid[slot]) return -1;
    if (waitpid(kid[slot], NULL, WNOHANG) == kid[slot]) { kid[slot] = 0; return -1; }
    memset(out, 0, sizeof *out);
    out->pid = (uint32_t)kid[slot];
    return 0;
}
int32_t ubiqos_interrupt(int32_t path) { (void)path; return 0; }
int32_t ubiqos_hangup(int32_t path) {
    for (int i = 0; i < KIDS; i++)
        if (kid[i] && kid_fd[i] == path) { kill(-kid[i], SIGKILL); waitpid(kid[i], NULL, 0); kid[i] = 0; }
    return 0;
}

// --- files: FAT's manners under /sd, the memory disk's under /tmp ---

static const char *real(const char *name, char *out) {
    static int slow = -1;
    if (slow < 0) slow = getenv("SSHD_SLOW") ? atoi(getenv("SSHD_SLOW")) : 0;
    if (slow) usleep((unsigned)slow * 1000u);
    if (strlen(name) >= 126 || name[0] != '/') { fprintf(stderr, "host: a path the file server would have cut: %s\n", name); abort(); }
    snprintf(out, 1024, "%s%s", getenv("SSHD_ROOT"), name);
    return out;
}
static bool secret(const char *n) {
    return !strcasecmp(n, "/sd/config.txt") || !strcasecmp(n, "/sd/wificfg.txt") || !strcasecmp(n, "/sd/unlock.key");
}
static bool on_fat(const char *n) { return !strncmp(n, "/sd/", 4); }
static bool writable_volume(const char *n) { return on_fat(n) || !strncmp(n, "/tmp/", 5); }

int32_t ubiqos_fs_stat(const char *name, uint32_t *size) {
    char p[1024];
    struct stat st;
    if (stat(real(name, p), &st)) return -1;
    if (size) *size = S_ISDIR(st.st_mode) ? 0 : (uint32_t)st.st_size;
    return S_ISDIR(st.st_mode) ? UBIQOS_ATTR_DIRECTORY : 0x20;
}
int32_t ubiqos_fs_read(const char *name, uint32_t offset, void *buf, uint32_t len) {
    char p[1024];
    if (secret(name)) return UBIQOS_FS_REFUSED;
    uint32_t size;
    const int32_t a = ubiqos_fs_stat(name, &size);
    if (a < 0 || (a & UBIQOS_ATTR_DIRECTORY)) return -1;
    const int fd = open(real(name, p), O_RDONLY);
    if (fd < 0) return -1;
    const ssize_t r = pread(fd, buf, len, offset);
    close(fd);
    return (int32_t)r;
}
int32_t ubiqos_fs_write(const char *name, uint32_t offset, const void *buf, uint32_t len) {
    char p[1024];
    if (!writable_volume(name)) return -1;
    const int fd = open(real(name, p), O_WRONLY | O_CREAT, 0644);
    if (fd < 0) return -1;
    const off_t end = lseek(fd, 0, SEEK_END);
    for (off_t i = end; on_fat(name) && len && i < (off_t)offset; i++) pwrite(fd, "\xdb", 1, i);   // what was there
    const ssize_t r = len ? pwrite(fd, buf, len, offset) : 0;
    close(fd);
    return (int32_t)r;
}
int32_t ubiqos_fs_remove(const char *name) {
    char p[1024];
    uint32_t size;
    const int32_t a = ubiqos_fs_stat(name, &size);
    if (a < 0 || (a & UBIQOS_ATTR_DIRECTORY) || !writable_volume(name)) return -1;
    return unlink(real(name, p)) ? -1 : 0;
}
int32_t ubiqos_fs_rename(const char *from, const char *to) {
    char a[1024], b[1024];
    uint32_t size;
    if (!writable_volume(from) || on_fat(from) != on_fat(to)) return -1;
    if (secret(from)) return UBIQOS_FS_REFUSED;
    if (on_fat(to) && ubiqos_fs_stat(to, &size) >= 0) return -1;
    return rename(real(from, a), real(to, b)) ? -1 : 0;
}
int32_t ubiqos_fs_dir_at(const char *path, uint32_t index, char *name_out, uint32_t *size_out) {
    char p[1024], full[256];
    DIR *d = opendir(real(path, p));
    if (!d) return -1;
    const struct dirent *e;
    int32_t attr = -1;
    // A subdirectory on FAT has these, padded as every short name is.
    if (on_fat(path) && index < 2) {
        closedir(d);
        strcpy(name_out, index ? "..         " : ".          ");
        *size_out = 0;
        return UBIQOS_ATTR_DIRECTORY;
    }
    if (on_fat(path)) index -= 2;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.' || strlen(e->d_name) >= UBIQOS_DIRNAME_MAX) continue;
        if (index--) continue;
        strcpy(name_out, e->d_name);
        snprintf(full, sizeof full, "%s/%s", strcmp(path, "/") ? path : "", e->d_name);
        attr = ubiqos_fs_stat(full, size_out);
        break;
    }
    closedir(d);
    return attr;
}
// Times are kept in twos, and those of an odd volume not at all.
int32_t ubiqos_fs_info(ubiqos_fs_info_t *i) {
    char p[1024], name[UBIQOS_DIRNAME_MAX], full[256];
    struct stat st;
    i->size = i->mtime = i->local = 0;
    const bool itself = i->index == UBIQOS_FS_ITSELF;
    const int32_t attr = itself ? ubiqos_fs_stat(i->path, &i->size) : ubiqos_fs_dir_at(i->path, i->index, name, &i->size);
    if (attr < 0) return -1;
    if (!itself) strcpy(i->name, name);
    snprintf(full, sizeof full, itself ? "%s" : "%s/%s", strcmp(i->path, "/") || itself ? i->path : "", name);
    if ((on_fat(full) || !strncmp(full, "/tmp/", 5)) && !stat(real(full, p), &st)) {
        i->mtime = (uint32_t)st.st_mtime & ~1u;
        i->local = i->mtime + 3600;
    }
    return attr;
}
int32_t ubiqos_fs_touch(const char *path, uint32_t utc) {
    char p[1024];
    struct timeval t[2] = { { .tv_sec = utc ? utc : time(NULL) }, { .tv_sec = utc ? utc : time(NULL) } };
    return writable_volume(path) && !utimes(real(path, p), t) ? 0 : -1;
}
void ubiqos_civil(uint32_t t, uint32_t out[6]) {
    const time_t w = t; struct tm m;
    gmtime_r(&w, &m);
    out[0] = (uint32_t)m.tm_year + 1900; out[1] = (uint32_t)m.tm_mon + 1; out[2] = (uint32_t)m.tm_mday;
    out[3] = (uint32_t)m.tm_hour; out[4] = (uint32_t)m.tm_min; out[5] = (uint32_t)m.tm_sec;
}
int32_t ubiqos_mkdir(const char *path) { char p[1024]; return on_fat(path) && !mkdir(real(path, p), 0755) ? 0 : -1; }
int32_t ubiqos_rmdir(const char *path) { char p[1024]; return on_fat(path) && !rmdir(real(path, p)) ? 0 : -1; }
