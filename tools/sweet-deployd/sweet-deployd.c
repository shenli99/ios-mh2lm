/*
 * sweet-deployd: minimal zero-dependency ARM64 iOS 16 / POSIX debug & deploy daemon
 * for LG G8X ThinQ (mh2lm) bring-up (G4/G5/G6).
 *
 * Native built-in operations (works on stock iOS 16.7.16 rootfs with NO /bin/sh):
 *   PING, LS, STAT, DF, PS, MKDIR, RM, RMDIR, MV, CHMOD, KILL, KILLALL,
 *   GET, PUT (atomic tmp+fsync+rename), SWEETLOG (/dev/rufsroot0 4 MiB ring),
 *   SYSCTL, RUN (fork+pipe+execve streaming stdout/stderr + ENV + timeout),
 *   REBOOT, POWEROFF, FASTBOOT.
 *
 * Protocol (TCP port 7722, authenticated via pre-shared token):
 *   Client sends:  AUTH <token>\n
 *   Server replies: OK auth\n  (or ERR ...\n and closes)
 *   Then one command per connection (or multiple until QUIT/EOF).
 *
 * SPDX-License-Identifier: MIT
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/sysctl.h>
/* Darwin XNU private headers not in iPhoneOS SDK (verified against dxb/xnu/bsd/sys/{disk,reboot}.h) */
#ifndef DKIOCGETBLOCKSIZE
#define DKIOCGETBLOCKSIZE  _IOR('d', 24, uint32_t)
#endif
#ifndef DKIOCGETBLOCKCOUNT
#define DKIOCGETBLOCKCOUNT _IOR('d', 25, uint64_t)
#endif
#ifndef RB_AUTOBOOT
#define RB_AUTOBOOT 0
#endif
#ifndef RB_HALT
#define RB_HALT 0x08
#endif
extern int reboot(int howto);
#else
#include <sys/statvfs.h>
#endif

#define DEFAULT_PORT 7722
#define DEFAULT_TOKEN_PATH "/private/var/db/sweet-deployd.token"
#define FALLBACK_TOKEN "mh2lm-sweet-dev-2026"
#define SWEETLOG_TOTAL_BYTES (1025u * 4096u) /* 1 header blk + 4 MiB ring */
#define MAX_LINE 8192
#define MAX_ARGS 128
#define MAX_ENVS 64

static char g_token[256] = FALLBACK_TOKEN;
static int g_test_mode = 0;

static void console_log(const char *fmt, ...) {
    char buf[240];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if ((size_t)n >= sizeof(buf)) n = (int)sizeof(buf) - 1;
    int fd = open("/dev/console", O_WRONLY | O_NONBLOCK);
    if (fd >= 0) {
        (void)write(fd, buf, (size_t)n);
        close(fd);
    }
    fprintf(stderr, "%s", buf);
    fflush(stderr);
}

static void load_token(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return;
    char tmp[256];
    if (fgets(tmp, sizeof(tmp), f)) {
        size_t len = strlen(tmp);
        while (len > 0 && (tmp[len - 1] == '\n' || tmp[len - 1] == '\r' || tmp[len - 1] == ' '))
            tmp[--len] = '\0';
        if (len >= 6) {
            snprintf(g_token, sizeof(g_token), "%s", tmp);
        }
    }
    fclose(f);
}

static int write_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    while (len > 0) {
        ssize_t w = write(fd, p, len);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (w == 0) return -1;
        p += (size_t)w;
        len -= (size_t)w;
    }
    return 0;
}

static int read_exact(int fd, void *buf, size_t len) {
    uint8_t *p = (uint8_t *)buf;
    while (len > 0) {
        ssize_t r = read(fd, p, len);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) return -1;
        p += (size_t)r;
        len -= (size_t)r;
    }
    return 0;
}

static int read_line(int fd, char *buf, size_t cap) {
    size_t pos = 0;
    while (pos + 1 < cap) {
        char c;
        ssize_t r = read(fd, &c, 1);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) {
            if (pos == 0) return 0;
            break;
        }
        if (c == '\n') break;
        if (c != '\r') buf[pos++] = c;
    }
    buf[pos] = '\0';
    return 1;
}

static int send_fmt(int fd, const char *fmt, ...) {
    char buf[4096];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0) return -1;
    if ((size_t)n >= sizeof(buf)) n = (int)sizeof(buf) - 1;
    return write_all(fd, buf, (size_t)n);
}

static int send_blob_ok(int fd, const void *data, size_t len) {
    if (send_fmt(fd, "OK %zu\n", len) < 0) return -1;
    return len > 0 ? write_all(fd, data, len) : 0;
}

static int mkdir_p(const char *path, mode_t mode) {
    char tmp[PATH_MAX];
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof(tmp)) return -1;
    memcpy(tmp, path, len + 1);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, mode) < 0 && errno != EEXIST) return -1;
            *p = '/';
        }
    }
    if (mkdir(tmp, mode) < 0 && errno != EEXIST) return -1;
    return 0;
}

static int mkdir_parent(const char *path) {
    char tmp[PATH_MAX];
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof(tmp)) return -1;
    memcpy(tmp, path, len + 1);
    char *slash = strrchr(tmp, '/');
    if (!slash || slash == tmp) return 0;
    *slash = '\0';
    return mkdir_p(tmp, 0755);
}

static char file_type_char(mode_t m) {
    if (S_ISDIR(m)) return 'd';
    if (S_ISLNK(m)) return 'l';
    if (S_ISREG(m)) return '-';
    if (S_ISCHR(m)) return 'c';
    if (S_ISBLK(m)) return 'b';
    if (S_ISFIFO(m)) return 'p';
    if (S_ISSOCK(m)) return 's';
    return '?';
}

static void handle_ping(int fd) {
    struct utsname u;
    memset(&u, 0, sizeof(u));
    (void)uname(&u);
    char out[512];
    int n = snprintf(out, sizeof(out), "pong pid=%d uid=%u sys=%s rel=%s arch=%s\n",
                     (int)getpid(), (unsigned)getuid(), u.sysname, u.release, u.machine);
    send_blob_ok(fd, out, n > 0 ? (size_t)n : 0);
}

static void handle_ls(int fd, const char *path) {
    if (!path || !*path) path = "/";
    DIR *d = opendir(path);
    if (!d) {
        send_fmt(fd, "ERR opendir %s: %s\n", path, strerror(errno));
        return;
    }
    size_t cap = 8192, len = 0;
    char *out = malloc(cap);
    if (!out) { closedir(d); send_fmt(fd, "ERR oom\n"); return; }

    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        char full[PATH_MAX];
        snprintf(full, sizeof(full), "%s/%s", strcmp(path, "/") == 0 ? "" : path, de->d_name);
        struct stat st;
        char line[PATH_MAX + 128];
        int n;
        if (lstat(full, &st) == 0) {
            char linkbuf[PATH_MAX];
            linkbuf[0] = '\0';
            if (S_ISLNK(st.st_mode)) {
                ssize_t rl = readlink(full, linkbuf, sizeof(linkbuf) - 1);
                if (rl > 0) linkbuf[rl] = '\0';
            }
            if (linkbuf[0]) {
                n = snprintf(line, sizeof(line), "%c%04o %5u %5u %12lld %lld %s -> %s\n",
                             file_type_char(st.st_mode), (unsigned)(st.st_mode & 07777),
                             (unsigned)st.st_uid, (unsigned)st.st_gid,
                             (long long)st.st_size, (long long)st.st_mtime,
                             de->d_name, linkbuf);
            } else {
                n = snprintf(line, sizeof(line), "%c%04o %5u %5u %12lld %lld %s\n",
                             file_type_char(st.st_mode), (unsigned)(st.st_mode & 07777),
                             (unsigned)st.st_uid, (unsigned)st.st_gid,
                             (long long)st.st_size, (long long)st.st_mtime,
                             de->d_name);
            }
        } else {
            n = snprintf(line, sizeof(line), "?0000     0     0            0 0 %s\n", de->d_name);
        }
        if (n <= 0) continue;
        if ((size_t)n >= sizeof(line)) n = (int)sizeof(line) - 1;
        if (len + (size_t)n + 1 > cap) {
            cap = (len + (size_t)n + 1) * 2;
            char *tmp = realloc(out, cap);
            if (!tmp) { free(out); closedir(d); send_fmt(fd, "ERR oom\n"); return; }
            out = tmp;
        }
        memcpy(out + len, line, (size_t)n);
        len += (size_t)n;
    }
    closedir(d);
    send_blob_ok(fd, out, len);
    free(out);
}

static void handle_stat(int fd, const char *path) {
    struct stat st;
    if (lstat(path, &st) < 0) {
        send_fmt(fd, "ERR stat %s: %s\n", path, strerror(errno));
        return;
    }
    char out[512];
    int n = snprintf(out, sizeof(out), "type=%c mode=%04o uid=%u gid=%u size=%lld mtime=%lld\n",
                     file_type_char(st.st_mode), (unsigned)(st.st_mode & 07777),
                     (unsigned)st.st_uid, (unsigned)st.st_gid,
                     (long long)st.st_size, (long long)st.st_mtime);
    send_blob_ok(fd, out, n > 0 ? (size_t)n : 0);
}

static void handle_df(int fd, const char *path) {
    if (!path || !*path) path = "/";
    char out[512];
    int n = 0;
#if defined(__APPLE__)
    struct statfs sf;
    if (statfs(path, &sf) < 0) {
        send_fmt(fd, "ERR statfs %s: %s\n", path, strerror(errno));
        return;
    }
    uint64_t total_mb = ((uint64_t)sf.f_blocks * sf.f_bsize) >> 20;
    uint64_t free_mb = ((uint64_t)sf.f_bavail * sf.f_bsize) >> 20;
    n = snprintf(out, sizeof(out), "mount=%s fstype=%s total_mb=%" PRIu64 " free_mb=%" PRIu64 " flags=0x%x\n",
                 sf.f_mntonname, sf.f_fstypename, total_mb, free_mb, sf.f_flags);
#else
    struct statvfs sf;
    if (statvfs(path, &sf) < 0) {
        send_fmt(fd, "ERR statvfs %s: %s\n", path, strerror(errno));
        return;
    }
    uint64_t total_mb = ((uint64_t)sf.f_blocks * sf.f_frsize) >> 20;
    uint64_t free_mb = ((uint64_t)sf.f_bavail * sf.f_frsize) >> 20;
    n = snprintf(out, sizeof(out), "mount=%s total_mb=%" PRIu64 " free_mb=%" PRIu64 "\n",
                 path, total_mb, free_mb);
#endif
    send_blob_ok(fd, out, n > 0 ? (size_t)n : 0);
}

static void handle_ps(int fd) {
    size_t cap = 8192, len = 0;
    char *out = malloc(cap);
    if (!out) { send_fmt(fd, "ERR oom\n"); return; }

#if defined(__APPLE__)
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 };
    size_t bytes = 0;
    if (sysctl(mib, 4, NULL, &bytes, NULL, 0) < 0) {
        free(out);
        send_fmt(fd, "ERR sysctl KERN_PROC_ALL: %s\n", strerror(errno));
        return;
    }
    bytes += bytes / 4 + 4096;
    struct kinfo_proc *procs = malloc(bytes);
    if (!procs) { free(out); send_fmt(fd, "ERR oom\n"); return; }
    if (sysctl(mib, 4, procs, &bytes, NULL, 0) < 0) {
        free(procs); free(out);
        send_fmt(fd, "ERR sysctl KERN_PROC_ALL: %s\n", strerror(errno));
        return;
    }
    size_t count = bytes / sizeof(struct kinfo_proc);
    for (size_t i = 0; i < count; i++) {
        char line[256];
        int n = snprintf(line, sizeof(line), "%6d %6d %5u %s\n",
                         (int)procs[i].kp_proc.p_pid,
                         (int)procs[i].kp_eproc.e_ppid,
                         (unsigned)procs[i].kp_eproc.e_ucred.cr_uid,
                         procs[i].kp_proc.p_comm);
        if (n <= 0) continue;
        if (len + (size_t)n + 1 > cap) {
            cap = (len + (size_t)n + 1) * 2;
            char *tmp = realloc(out, cap);
            if (!tmp) { free(procs); free(out); send_fmt(fd, "ERR oom\n"); return; }
            out = tmp;
        }
        memcpy(out + len, line, (size_t)n);
        len += (size_t)n;
    }
    free(procs);
#else
    DIR *d = opendir("/proc");
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (de->d_name[0] < '0' || de->d_name[0] > '9') continue;
            char p[128], comm[128] = "?";
            snprintf(p, sizeof(p), "/proc/%s/comm", de->d_name);
            FILE *f = fopen(p, "r");
            if (f) {
                if (fgets(comm, sizeof(comm), f)) {
                    size_t cl = strlen(comm);
                    if (cl && comm[cl - 1] == '\n') comm[cl - 1] = '\0';
                }
                fclose(f);
            }
            char line[256];
            int n = snprintf(line, sizeof(line), "%6s %6d %5d %s\n", de->d_name, 0, 0, comm);
            if (n > 0) {
                if (len + (size_t)n + 1 > cap) {
                    cap = (len + (size_t)n + 1) * 2;
                    char *tmp = realloc(out, cap);
                    if (!tmp) { closedir(d); free(out); send_fmt(fd, "ERR oom\n"); return; }
                    out = tmp;
                }
                memcpy(out + len, line, (size_t)n);
                len += (size_t)n;
            }
        }
        closedir(d);
    }
#endif
    send_blob_ok(fd, out, len);
    free(out);
}

static void handle_killall(int fd, const char *name, int sig) {
    int killed = 0;
#if defined(__APPLE__)
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 };
    size_t bytes = 0;
    if (sysctl(mib, 4, NULL, &bytes, NULL, 0) < 0) {
        send_fmt(fd, "ERR sysctl: %s\n", strerror(errno));
        return;
    }
    bytes += bytes / 4 + 4096;
    struct kinfo_proc *procs = malloc(bytes);
    if (!procs) { send_fmt(fd, "ERR oom\n"); return; }
    if (sysctl(mib, 4, procs, &bytes, NULL, 0) == 0) {
        size_t count = bytes / sizeof(struct kinfo_proc);
        pid_t self = getpid();
        for (size_t i = 0; i < count; i++) {
            pid_t pid = procs[i].kp_proc.p_pid;
            if (pid <= 1 || pid == self) continue;
            if (strcmp(procs[i].kp_proc.p_comm, name) == 0) {
                if (kill(pid, sig) == 0) killed++;
            }
        }
    }
    free(procs);
#else
    (void)name; (void)sig;
#endif
    char out[128];
    int n = snprintf(out, sizeof(out), "killed=%d\n", killed);
    send_blob_ok(fd, out, n > 0 ? (size_t)n : 0);
}

static void handle_get(int fd, const char *path) {
    int f = open(path, O_RDONLY);
    if (f < 0) {
        send_fmt(fd, "ERR open %s: %s\n", path, strerror(errno));
        return;
    }
    struct stat st;
    if (fstat(f, &st) < 0) {
        close(f);
        send_fmt(fd, "ERR fstat %s: %s\n", path, strerror(errno));
        return;
    }
    if (send_fmt(fd, "OK %lld\n", (long long)st.st_size) < 0) {
        close(f);
        return;
    }
    uint8_t buf[65536];
    int64_t rem = (int64_t)st.st_size;
    while (rem > 0) {
        size_t want = rem > (int64_t)sizeof(buf) ? sizeof(buf) : (size_t)rem;
        ssize_t r = read(f, buf, want);
        if (r <= 0) break;
        if (write_all(fd, buf, (size_t)r) < 0) break;
        rem -= r;
    }
    close(f);
}

static void handle_put(int fd, const char *path, unsigned mode_oct, uint64_t size) {
    if (size > (256ull << 20)) {
        send_fmt(fd, "ERR file too large (>256 MiB)\n");
        return;
    }
    if (mkdir_parent(path) < 0) {
        send_fmt(fd, "ERR mkdir parent for %s: %s\n", path, strerror(errno));
        return;
    }
    char tmp_path[PATH_MAX];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%d", path, (int)getpid());
    int out_fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (out_fd < 0) {
        send_fmt(fd, "ERR create %s: %s\n", tmp_path, strerror(errno));
        return;
    }
    if (send_fmt(fd, "READY\n") < 0) {
        close(out_fd);
        unlink(tmp_path);
        return;
    }
    uint8_t buf[65536];
    uint64_t rem = size;
    int io_err = 0;
    while (rem > 0) {
        size_t want = rem > sizeof(buf) ? sizeof(buf) : (size_t)rem;
        if (read_exact(fd, buf, want) < 0) { io_err = EIO; break; }
        if (write_all(out_fd, buf, want) < 0) { io_err = errno; break; }
        rem -= want;
    }
    if (io_err == 0) {
        (void)fchmod(out_fd, (mode_t)(mode_oct & 07777));
        if (fsync(out_fd) < 0) io_err = errno;
    }
    close(out_fd);
    if (io_err != 0) {
        unlink(tmp_path);
        send_fmt(fd, "ERR write %s: %s\n", path, strerror(io_err));
        return;
    }
    if (rename(tmp_path, path) < 0) {
        int e = errno;
        unlink(tmp_path);
        send_fmt(fd, "ERR rename %s: %s\n", path, strerror(e));
        return;
    }
    char msg[256];
    int n = snprintf(msg, sizeof(msg), "written=%" PRIu64 " mode=%04o path=%s\n", size, mode_oct & 07777, path);
    send_blob_ok(fd, msg, n > 0 ? (size_t)n : 0);
}

static void handle_sweetlog(int fd) {
#if defined(__APPLE__)
    const char *dev = "/dev/rufsroot0";
    int dfd = open(dev, O_RDONLY);
    if (dfd < 0) {
        send_fmt(fd, "ERR open %s: %s\n", dev, strerror(errno));
        return;
    }
    uint32_t blk_sz = 0;
    uint64_t blk_cnt = 0;
    if (ioctl(dfd, DKIOCGETBLOCKSIZE, &blk_sz) < 0 ||
        ioctl(dfd, DKIOCGETBLOCKCOUNT, &blk_cnt) < 0 ||
        blk_sz == 0 || blk_cnt == 0) {
        int e = errno;
        close(dfd);
        send_fmt(fd, "ERR ioctl %s: %s\n", dev, strerror(e));
        return;
    }
    uint64_t total_bytes = blk_cnt * (uint64_t)blk_sz;
    if (total_bytes < SWEETLOG_TOTAL_BYTES) {
        close(dfd);
        send_fmt(fd, "ERR device too small: %" PRIu64 "\n", total_bytes);
        return;
    }
    uint64_t start_off = total_bytes - SWEETLOG_TOTAL_BYTES;
    uint8_t *ring = malloc(SWEETLOG_TOTAL_BYTES);
    if (!ring) {
        close(dfd);
        send_fmt(fd, "ERR oom\n");
        return;
    }
    /* Read in 64 KiB aligned chunks (physio on raw disk requires sector alignment). */
    uint32_t done = 0;
    while (done < SWEETLOG_TOTAL_BYTES) {
        uint32_t chunk = SWEETLOG_TOTAL_BYTES - done;
        if (chunk > 65536u) chunk = 65536u;
        ssize_t r = pread(dfd, ring + done, chunk, (off_t)(start_off + done));
        if (r != (ssize_t)chunk) {
            int e = (r < 0) ? errno : EIO;
            free(ring);
            close(dfd);
            send_fmt(fd, "ERR pread %s at +0x%" PRIx64 ": %s\n", dev, start_off + done, strerror(e));
            return;
        }
        done += chunk;
    }
    close(dfd);
    send_blob_ok(fd, ring, SWEETLOG_TOTAL_BYTES);
    free(ring);
#else
    /* Host Linux test fixture support via SWEETLOG_TEST_FILE env */
    const char *testf = getenv("SWEETLOG_TEST_FILE");
    if (testf && *testf) {
        handle_get(fd, testf);
        return;
    }
    send_fmt(fd, "ERR sweetlog only available on Darwin/mh2lm\n");
#endif
}

static void handle_sysctl(int fd, const char *name) {
#if defined(__APPLE__)
    char buf[4096];
    size_t len = sizeof(buf) - 1;
    if (sysctlbyname(name, buf, &len, NULL, 0) < 0) {
        send_fmt(fd, "ERR sysctl %s: %s\n", name, strerror(errno));
        return;
    }
    /* Heuristic: if printable ASCII string (possibly NUL-terminated), print string; else int/u64. */
    bool is_str = (len > 0);
    size_t slen = len;
    if (slen > 0 && buf[slen - 1] == '\0') slen--;
    for (size_t i = 0; i < slen; i++) {
        unsigned char c = (unsigned char)buf[i];
        if (c < 0x09 || (c > 0x0d && c < 0x20) || c >= 0x7f) { is_str = false; break; }
    }
    char out[4096];
    int n;
    if (is_str && slen > 0) {
        n = snprintf(out, sizeof(out), "%.*s\n", (int)slen, buf);
    } else if (len == 4) {
        int32_t v; memcpy(&v, buf, 4);
        n = snprintf(out, sizeof(out), "%" PRId32 " (0x%08" PRIx32 ")\n", v, (uint32_t)v);
    } else if (len == 8) {
        uint64_t v; memcpy(&v, buf, 8);
        n = snprintf(out, sizeof(out), "%" PRIu64 " (0x%" PRIx64 ")\n", v, v);
    } else {
        n = snprintf(out, sizeof(out), "<%zu bytes>\n", len);
    }
    send_blob_ok(fd, out, n > 0 ? (size_t)n : 0);
#else
    (void)name;
    send_fmt(fd, "ERR sysctl only available on Darwin\n");
#endif
}

static void handle_run(int fd, int timeout_sec, int argc) {
    if (argc <= 0 || argc >= MAX_ARGS) {
        send_fmt(fd, "ERR bad argc %d\n", argc);
        return;
    }
    if (timeout_sec <= 0) timeout_sec = 300;
    if (timeout_sec > 3600) timeout_sec = 3600;

    char *argv_buf[MAX_ARGS];
    char *env_add[MAX_ENVS];
    int n_args = 0, n_env = 0;
    char line[MAX_LINE];

    while (1) {
        int r = read_line(fd, line, sizeof(line));
        if (r <= 0) goto cleanup_err;
        if (strcmp(line, "GO") == 0) break;
        if (strncmp(line, "ARG ", 4) == 0 && n_args < argc) {
            argv_buf[n_args++] = strdup(line + 4);
        } else if (strncmp(line, "ENV ", 4) == 0 && n_env < MAX_ENVS) {
            env_add[n_env++] = strdup(line + 4);
        } else {
            goto cleanup_err;
        }
    }
    if (n_args != argc) goto cleanup_err;
    argv_buf[n_args] = NULL;

    int pfd[2];
    if (pipe(pfd) < 0) {
        send_fmt(fd, "ERR pipe: %s\n", strerror(errno));
        goto cleanup;
    }

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    pid_t pid = fork();
    if (pid < 0) {
        int e = errno;
        close(pfd[0]); close(pfd[1]);
        send_fmt(fd, "ERR fork: %s\n", strerror(e));
        goto cleanup;
    }
    if (pid == 0) {
        /* Child */
        close(pfd[0]);
        dup2(pfd[1], STDOUT_FILENO);
        dup2(pfd[1], STDERR_FILENO);
        if (pfd[1] > STDERR_FILENO) close(pfd[1]);
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) { dup2(devnull, STDIN_FILENO); if (devnull > STDERR_FILENO) close(devnull); }
        for (int i = 0; i < n_env; i++) {
            char *eq = strchr(env_add[i], '=');
            if (eq) {
                *eq = '\0';
                setenv(env_add[i], eq + 1, 1);
            }
        }
        execv(argv_buf[0], argv_buf);
        fprintf(stderr, "execv(%s) failed: %s\n", argv_buf[0], strerror(errno));
        _exit(127);
    }

    /* Parent: stream child stdout/stderr live in framed DATA chunks */
    close(pfd[1]);
    int flags = fcntl(pfd[0], F_GETFL, 0);
    if (flags >= 0) fcntl(pfd[0], F_SETFL, flags | O_NONBLOCK);

    (void)send_fmt(fd, "STREAM\n");
    int timed_out = 0;
    uint8_t chunk[8192];
    while (1) {
        clock_gettime(CLOCK_MONOTONIC, &t1);
        int64_t elapsed_ms = (t1.tv_sec - t0.tv_sec) * 1000LL + (t1.tv_nsec - t0.tv_nsec) / 1000000LL;
        int64_t rem_ms = (int64_t)timeout_sec * 1000LL - elapsed_ms;
        if (rem_ms <= 0) {
            timed_out = 1;
            kill(pid, SIGKILL);
            break;
        }
        struct pollfd pf;
        pf.fd = pfd[0];
        pf.events = POLLIN;
        int pr = poll(&pf, 1, rem_ms > 500 ? 500 : (int)rem_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr > 0) {
            ssize_t r = read(pfd[0], chunk, sizeof(chunk));
            if (r > 0) {
                if (send_fmt(fd, "DATA %zd\n", r) < 0 || write_all(fd, chunk, (size_t)r) < 0) {
                    kill(pid, SIGTERM);
                    break;
                }
            } else if (r == 0) {
                break;
            } else if (errno != EAGAIN && errno != EINTR) {
                break;
            }
        }
    }
    close(pfd[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    clock_gettime(CLOCK_MONOTONIC, &t1);
    int64_t elapsed_ms = (t1.tv_sec - t0.tv_sec) * 1000LL + (t1.tv_nsec - t0.tv_nsec) / 1000000LL;
    int code = timed_out ? -999 : (WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status));
    (void)send_fmt(fd, "EXIT %d %" PRId64 "\n", code, elapsed_ms);

cleanup:
    for (int i = 0; i < n_args; i++) free(argv_buf[i]);
    for (int i = 0; i < n_env; i++) free(env_add[i]);
    return;
cleanup_err:
    send_fmt(fd, "ERR malformed RUN arguments\n");
    goto cleanup;
}

static void handle_power(int fd, const char *mode) {
    if (g_test_mode) {
        char msg[128];
        int n = snprintf(msg, sizeof(msg), "test-mode: would %s\n", mode);
        send_blob_ok(fd, msg, n > 0 ? (size_t)n : 0);
        return;
    }
#if defined(__APPLE__)
    if (strcmp(mode, "fastboot") == 0) {
        const char *val = "fastboot";
        if (sysctlbyname("debug.sweet_reboot_mode", NULL, NULL, (void *)val, strlen(val) + 1) < 0) {
            send_fmt(fd, "ERR fastboot reboot requires kernel debug.sweet_reboot_mode hook (use REBOOT for UEFI menu)\n");
            return;
        }
        const char *msg = "rebooting to fastboot\n";
        send_blob_ok(fd, msg, strlen(msg));
        console_log("SWEET DEPLOYD: reboot -> fastboot\n");
        sync();
        usleep(150000);
        reboot(RB_AUTOBOOT);
        return;
    }
    const bool halt = (strcmp(mode, "poweroff") == 0);
    const char *msg = halt ? "powering off\n" : "rebooting\n";
    send_blob_ok(fd, msg, strlen(msg));
    console_log("SWEET DEPLOYD: %s\n", msg);
    sync();
    usleep(150000);
    reboot(halt ? RB_HALT : RB_AUTOBOOT);
#else
    send_fmt(fd, "ERR power control only available on Darwin\n");
#endif
}

static void handle_client(int fd) {
    struct timeval tv = { .tv_sec = 30, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    char line[MAX_LINE];
    if (read_line(fd, line, sizeof(line)) <= 0) return;
    if (strncmp(line, "AUTH ", 5) != 0 || strcmp(line + 5, g_token) != 0) {
        send_fmt(fd, "ERR unauthorized\n");
        return;
    }
    if (send_fmt(fd, "OK auth\n") < 0) return;

    /* Clear receive timeout for long-running RUN/PUT operations */
    tv.tv_sec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    while (read_line(fd, line, sizeof(line)) > 0) {
        if (line[0] == '\0') continue;
        if (strcmp(line, "QUIT") == 0) {
            send_fmt(fd, "OK bye\n");
            break;
        } else if (strcmp(line, "PING") == 0) {
            handle_ping(fd);
        } else if (strcmp(line, "PS") == 0) {
            handle_ps(fd);
        } else if (strcmp(line, "SWEETLOG") == 0) {
            handle_sweetlog(fd);
        } else if (strcmp(line, "REBOOT") == 0) {
            handle_power(fd, "reboot");
        } else if (strcmp(line, "POWEROFF") == 0) {
            handle_power(fd, "poweroff");
        } else if (strcmp(line, "FASTBOOT") == 0) {
            handle_power(fd, "fastboot");
        } else if (strcmp(line, "LS") == 0) {
            handle_ls(fd, "/");
        } else if (strncmp(line, "LS ", 3) == 0) {
            handle_ls(fd, line + 3);
        } else if (strcmp(line, "DF") == 0) {
            handle_df(fd, "/");
        } else if (strncmp(line, "DF ", 3) == 0) {
            handle_df(fd, line + 3);
        } else if (strncmp(line, "STAT ", 5) == 0) {
            handle_stat(fd, line + 5);
        } else if (strncmp(line, "GET ", 4) == 0) {
            handle_get(fd, line + 4);
        } else if (strncmp(line, "PUT ", 4) == 0) {
            char *p1 = line + 4;
            char *sp2 = strrchr(p1, ' ');
            if (!sp2) { send_fmt(fd, "ERR syntax: PUT <path> <octal_mode> <size>\n"); continue; }
            *sp2 = '\0';
            uint64_t sz = strtoull(sp2 + 1, NULL, 10);
            char *sp1 = strrchr(p1, ' ');
            if (!sp1) { send_fmt(fd, "ERR syntax: PUT <path> <octal_mode> <size>\n"); continue; }
            *sp1 = '\0';
            unsigned mode = (unsigned)strtoul(sp1 + 1, NULL, 8);
            handle_put(fd, p1, mode, sz);
        } else if (strncmp(line, "MKDIR ", 6) == 0) {
            if (mkdir_p(line + 6, 0755) == 0) send_blob_ok(fd, "ok\n", 3);
            else send_fmt(fd, "ERR mkdir: %s\n", strerror(errno));
        } else if (strncmp(line, "RM ", 3) == 0) {
            if (unlink(line + 3) == 0) send_blob_ok(fd, "ok\n", 3);
            else send_fmt(fd, "ERR unlink: %s\n", strerror(errno));
        } else if (strncmp(line, "RMDIR ", 6) == 0) {
            if (rmdir(line + 6) == 0) send_blob_ok(fd, "ok\n", 3);
            else send_fmt(fd, "ERR rmdir: %s\n", strerror(errno));
        } else if (strncmp(line, "CHMOD ", 6) == 0) {
            char *sp = strchr(line + 6, ' ');
            if (!sp) { send_fmt(fd, "ERR syntax: CHMOD <octal> <path>\n"); continue; }
            *sp = '\0';
            unsigned m = (unsigned)strtoul(line + 6, NULL, 8);
            if (chmod(sp + 1, (mode_t)(m & 07777)) == 0) send_blob_ok(fd, "ok\n", 3);
            else send_fmt(fd, "ERR chmod: %s\n", strerror(errno));
        } else if (strncmp(line, "MV ", 3) == 0) {
            char *tab = strchr(line + 3, '\t');
            if (!tab) tab = strchr(line + 3, ' ');
            if (!tab) { send_fmt(fd, "ERR syntax: MV <src> <dst>\n"); continue; }
            *tab = '\0';
            if (rename(line + 3, tab + 1) == 0) send_blob_ok(fd, "ok\n", 3);
            else send_fmt(fd, "ERR rename: %s\n", strerror(errno));
        } else if (strncmp(line, "KILL ", 5) == 0) {
            int pid = 0, sig = SIGTERM;
            if (sscanf(line + 5, "%d %d", &pid, &sig) < 1 || pid <= 1) {
                send_fmt(fd, "ERR bad pid\n");
            } else if (kill((pid_t)pid, sig) == 0) {
                send_blob_ok(fd, "ok\n", 3);
            } else {
                send_fmt(fd, "ERR kill: %s\n", strerror(errno));
            }
        } else if (strncmp(line, "KILLALL ", 8) == 0) {
            char name[128];
            int sig = SIGTERM;
            if (sscanf(line + 8, "%127s %d", name, &sig) < 1) {
                send_fmt(fd, "ERR syntax: KILLALL <name> [sig]\n");
            } else {
                handle_killall(fd, name, sig);
            }
        } else if (strncmp(line, "SYSCTL ", 7) == 0) {
            handle_sysctl(fd, line + 7);
        } else if (strncmp(line, "RUN ", 4) == 0) {
            int tsec = 300, argc = 0;
            if (sscanf(line + 4, "%d %d", &tsec, &argc) != 2) {
                send_fmt(fd, "ERR syntax: RUN <timeout_sec> <argc>\n");
            } else {
                handle_run(fd, tsec, argc);
            }
        } else {
            send_fmt(fd, "ERR unknown command\n");
        }
    }
}

int main(int argc, char **argv) {
    int port = DEFAULT_PORT;
    const char *bind_ip = "0.0.0.0";
    const char *token_path = DEFAULT_TOKEN_PATH;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) port = atoi(argv[++i]);
        else if (strcmp(argv[i], "--bind") == 0 && i + 1 < argc) bind_ip = argv[++i];
        else if (strcmp(argv[i], "--token-file") == 0 && i + 1 < argc) token_path = argv[++i];
        else if (strcmp(argv[i], "--test-mode") == 0) g_test_mode = 1;
    }

    signal(SIGPIPE, SIG_IGN);
    load_token(token_path);

    int sfd = socket(AF_INET, SOCK_STREAM, 0);
    if (sfd < 0) { perror("socket"); return 1; }
    int one = 1;
    setsockopt(sfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    int fl = fcntl(sfd, F_GETFD, 0);
    if (fl >= 0) fcntl(sfd, F_SETFD, fl | FD_CLOEXEC);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, bind_ip, &addr.sin_addr) != 1) addr.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(sfd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        console_log("SWEET DEPLOYD: bind %s:%d failed: %s\n", bind_ip, port, strerror(errno));
        close(sfd);
        return 1;
    }
    if (listen(sfd, 8) < 0) {
        console_log("SWEET DEPLOYD: listen failed: %s\n", strerror(errno));
        close(sfd);
        return 1;
    }
    console_log("SWEET DEPLOYD: listening on %s:%d pid=%d uid=%u\n", bind_ip, port, (int)getpid(), (unsigned)getuid());

    for (;;) {
        struct sockaddr_in peer;
        socklen_t plen = sizeof(peer);
        int cfd = accept(sfd, (struct sockaddr *)&peer, &plen);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            usleep(50000);
            continue;
        }
        int cfl = fcntl(cfd, F_GETFD, 0);
        if (cfl >= 0) fcntl(cfd, F_SETFD, cfl | FD_CLOEXEC);
        handle_client(cfd);
        close(cfd);
    }
    return 0;
}
