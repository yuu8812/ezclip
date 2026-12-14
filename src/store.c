/*
 * Persistent, lock-serialized clip store under ~/.local/share/ezclip/.
 *
 * Layout:
 *   <sha256>            latest version of a key ("<version> <key>\n<payload>")
 *   history/<sha256>.N  previous immutable version with sequence number N
 *   writer.lock         advisory O_EXLOCK file + ASCII xattr expiry hint
 *   ttl                 optional global lifetime in milliseconds
 *   .pending            staging file for atomic rename
 */
#include "store.h"

#include <CommonCrypto/CommonDigest.h>
#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

enum {
    KEEP_VERSIONS = 30,
    PREVIEW_SCALARS = 72,
    /* Minimum valid header is "1 x\n" (4 bytes) plus at least 1 payload byte. */
    MIN_HEADER_BYTES = 4,
    MIN_CLIP_BYTES = 5,
    NAME_SIZE = 2 * CC_SHA256_DIGEST_LENGTH + 1,
    HISTORY_SIZE = NAME_SIZE + 32,
};

struct entry {
    int fd;
    char *line;
    char *key;
    long long version;
    struct timespec saved;
    size_t len;
    size_t header;
    size_t loaded;
};

static const char EXPIRY_HINT_XATTR[] = "org.ezclip.oldest-ms";
static int lock_fd = -1;
static int staging = 0;

/* -------------------------------------------------------------------------- */
/* Key hashing and entry I/O                                                  */
/* -------------------------------------------------------------------------- */

/*
 * Raw keys may contain slashes, differ only in case, or have distinct Unicode
 * normalization forms. Hash them for safe filenames and verify the raw key on
 * read.
 */
static void key_name(const char *key, char name[NAME_SIZE]) {
    size_t len = strlen(key);
    if (len > UINT32_MAX) {
        errx(1, "oversized key");
    }

    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    static const char hex[] = "0123456789abcdef";

    CC_SHA256(key, (CC_LONG)len, digest);
    for (size_t i = 0; i < sizeof digest; i++) {
        name[2 * i] = hex[digest[i] >> 4];
        name[2 * i + 1] = hex[digest[i] & 15];
    }
    name[NAME_SIZE - 1] = '\0';
}

static void history_name(char path[HISTORY_SIZE], const char *name, long long version) {
    snprintf(path, HISTORY_SIZE, "history/%s.%lld", name, version);
}

/* Most headers and their entire 72-character previews fit in one read. */
static size_t read_bytes(int fd, char *buf, size_t count) {
    ssize_t n;
    do {
        n = read(fd, buf, count);
    } while (n < 0 && errno == EINTR);

    if (n < 0) {
        err(1, "read clip");
    }
    if (!n) {
        errx(1, "truncated clip");
    }
    return (size_t)n;
}

static void write_all(int fd, const char *buf, size_t len, const char *what) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            err(1, "%s", what);
        }
        off += (size_t)n;
    }
}

static struct entry open_entry(const char *path, const char *expected) {
    struct entry e = {.fd = -1};
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0 && errno == ENOENT) {
        return e;
    }
    if (fd < 0) {
        err(1, "open clip");
    }

    struct stat st;
    if (fstat(fd, &st)) {
        err(1, "stat clip");
    }
    if (!S_ISREG(st.st_mode)) {
        errx(1, "expected a regular clip file");
    }
    if (st.st_size < MIN_CLIP_BYTES) {
        errx(1, "invalid clip file");
    }

    size_t cap = 512;
    char *line = malloc(cap);
    if (!line) {
        err(1, "allocate header");
    }

    for (;;) {
        if (e.loaded == cap) {
            if (cap >= INT_MAX) {
                errx(1, "oversized clip header");
            }
            cap *= 2;
            char *grown = realloc(line, cap);
            if (!grown) {
                err(1, "grow header");
            }
            line = grown;
        }
        size_t n = read_bytes(fd, line + e.loaded, cap - e.loaded);
        char *end = memchr(line + e.loaded, '\n', n);
        e.loaded += n;
        if (end) {
            *end = '\0';
            e.header = (size_t)(end - line) + 1;
            break;
        }
    }

    if (e.header < MIN_HEADER_BYTES || (size_t)st.st_size <= e.header ||
        (size_t)st.st_size - e.header > INT_MAX) {
        errx(1, "invalid clip file");
    }
    if (memchr(line, '\0', e.header - 1) != NULL) {
        errx(1, "invalid clip header");
    }
    if (line[0] < '1' || line[0] > '9') {
        errx(1, "invalid clip header");
    }

    errno = 0;
    char *separator = NULL;
    e.version = strtoll(line, &separator, 10);
    if (errno || e.version < 1 || *separator != ' ' || !separator[1]) {
        errx(1, "invalid clip header");
    }

    e.fd = fd;
    e.line = line;
    e.key = separator + 1;
    if (expected && strcmp(e.key, expected)) {
        errx(1, "stored key mismatch");
    }
    e.saved = st.st_mtimespec;
    e.len = (size_t)st.st_size - e.header;
    e.loaded -= e.header;
    return e;
}

static void close_entry(struct entry *e) {
    if (e->fd >= 0) {
        close(e->fd);
        e->fd = -1;
    }
    free(e->line);
    e->line = NULL;
}

static void read_payload(const struct entry *e, char *out, size_t count) {
    size_t used = e->loaded < count ? e->loaded : count;
    memcpy(out, e->line + e->header, used);
    while (used < count) {
        used += read_bytes(e->fd, out + used, count - used);
    }
}

static int sync_dir_path(const char *path, int allow_missing) {
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (fd < 0) {
        if (allow_missing && errno == ENOENT) {
            return 0;
        }
        return -1;
    }
    int rc = fsync(fd);
    int saved = errno;
    close(fd);
    errno = saved;
    return rc;
}

static void sync_dir(const char *path) {
    if (sync_dir_path(path, 0)) {
        err(1, "sync %s", path);
    }
}

static void discard_file(const char *path) {
    if (unlink(path) && errno != ENOENT) {
        err(1, "delete %s", path);
    }
}

static int is_clip_filename(const char *s, int history) {
    if (strspn(s, "0123456789abcdef") != NAME_SIZE - 1) {
        return 0;
    }
    if (!history) {
        return s[NAME_SIZE - 1] == '\0';
    }
    return s[NAME_SIZE - 1] == '.' && s[NAME_SIZE] != '\0' &&
           s[NAME_SIZE + strspn(s + NAME_SIZE, "0123456789")] == '\0';
}

/* Saturating conversion to avoid signed overflow on extreme timestamps. */
static long long to_milliseconds(struct timespec t) {
    if (t.tv_sec > LLONG_MAX / 1000 - 1) {
        return LLONG_MAX;
    }
    if (t.tv_sec < LLONG_MIN / 1000 + 1) {
        return LLONG_MIN;
    }
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* -------------------------------------------------------------------------- */
/* Locking, expiry hint xattr, and atomic staging                             */
/* -------------------------------------------------------------------------- */

/* Store the expiry lower-bound hint as ASCII decimal for portability and inspection. */
static int read_expiry_hint(long long *out_ms) {
    char buf[32];
    ssize_t n = fgetxattr(lock_fd, EXPIRY_HINT_XATTR, buf, sizeof buf - 1, 0, 0);
    if (n <= 0 || n >= (ssize_t)sizeof buf) {
        return 0;
    }
    buf[n] = '\0';
    if (buf[0] < '1' || buf[0] > '9' || strspn(buf, "0123456789") != (size_t)n) {
        return 0;
    }
    errno = 0;
    long long value = strtoll(buf, NULL, 10);
    if (errno || value <= 0) {
        return 0;
    }
    *out_ms = value;
    return 1;
}

static void write_expiry_hint(long long ms) {
    if (ms <= 0) {
        return;
    }
    char buf[32];
    int n = snprintf(buf, sizeof buf, "%lld", ms);
    if (n <= 0 || n >= (int)sizeof buf) {
        return;
    }
    if (fsetxattr(lock_fd, EXPIRY_HINT_XATTR, buf, (size_t)n, 0, 0) && errno != ENOTSUP) {
        err(1, "schedule expiry");
    }
}

/* Keep the lower bound accurate even if filesystem mtime lags CLOCK_REALTIME. */
static void lower_expiry_hint(long long saved_ms) {
    long long current = 0;
    if (saved_ms > 0 && read_expiry_hint(&current) && saved_ms < current) {
        write_expiry_hint(saved_ms);
    }
}

/* Only remove a staging file while this process still owns the store lock. */
static void cleanup_stage(void) {
    if (staging && lock_fd >= 0 && unlink(".pending") && errno != ENOENT) {
        warn("could not remove unfinished write");
    }
}

static int start_stage(void) {
    int fd = open(".pending", O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) {
        err(1, "stage write");
    }
    staging = 1;
    return fd;
}

static void commit_stage(const char *name) {
    if (rename(".pending", name)) {
        err(1, "publish %s", name);
    }
    staging = 0;
}

void store_unlock(void) {
    if (lock_fd < 0) {
        return;
    }
    if (close(lock_fd)) {
        err(1, "unlock store");
    }
    lock_fd = -1;
}

/* All commands take the same lock: a read may be the first access after expiry. */
int store_open(int create) {
    int dir_fd = open(".local/share/ezclip", O_RDONLY | O_DIRECTORY | O_NOFOLLOW_ANY);
    if (dir_fd < 0) {
        if (errno == ELOOP) {
            errx(1, "symlinks are unsupported in ~/.local/share/ezclip");
        }
        if (errno != ENOENT) {
            err(1, "store");
        }
        if (!create) {
            return 0;
        }
        static const char *const parts[] = {".local", "share", "ezclip"};
        for (size_t i = 0; i < sizeof parts / sizeof parts[0]; i++) {
            if (mkdir(parts[i], 0700) && errno != EEXIST) {
                err(1, "%s", parts[i]);
            }
            int next = open(parts[i], O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
            if (next < 0 || fchdir(next)) {
                err(1, "%s", parts[i]);
            }
            if (dir_fd >= 0) {
                close(dir_fd);
            }
            dir_fd = next;
        }
    } else if (fchdir(dir_fd)) {
        err(1, "store");
    }

    struct stat st;
    if (fstat(dir_fd, &st)) {
        err(1, "store");
    }
    close(dir_fd);

    if (st.st_uid != geteuid() || (st.st_mode & 0077)) {
        errx(1, "expected a private ~/.local/share/ezclip directory (mode 700)");
    }

    do {
        lock_fd = open("writer.lock", O_RDWR | O_CREAT | O_EXLOCK | O_NOFOLLOW, 0600);
    } while (lock_fd < 0 && errno == EINTR);
    if (lock_fd < 0) {
        err(1, "writer.lock");
    }

    struct stat current;
    if (fstat(lock_fd, &st) || !S_ISREG(st.st_mode) || st.st_size != 0 || st.st_nlink != 1 ||
        st.st_uid != geteuid() || (st.st_mode & 0077) || lstat("writer.lock", &current) ||
        st.st_dev != current.st_dev || st.st_ino != current.st_ino) {
        errx(1, "store lock changed or invalid, retry");
    }

    if (unlink(".pending") && errno != ENOENT) {
        int saved_errno = errno;
        /* A directory at the reserved name blocks writes, but not reads. */
        if (lstat(".pending", &st) || !S_ISDIR(st.st_mode)) {
            errno = saved_errno;
            err(1, "remove unfinished write");
        }
    }
    if (atexit(cleanup_stage)) {
        errx(1, "cannot register cleanup");
    }

    if (!lstat("history", &st)) {
        if (!S_ISDIR(st.st_mode)) {
            errx(1, "invalid history directory");
        }
    } else if (errno != ENOENT) {
        err(1, "history");
    }

    return 1;
}

/* -------------------------------------------------------------------------- */
/* Retention, expiration, and TTL                                             */
/* -------------------------------------------------------------------------- */

/*
 * An expired head can have younger ancestors after the clock moves back.
 * The archive sweep has already removed expired slots. Keep the newest survivor.
 */
static int promote_survivor(const char *name) {
    struct entry head = open_entry(name, NULL);
    for (long long i = 1; i < KEEP_VERSIONS && i < head.version; i++) {
        char path[HISTORY_SIZE];
        history_name(path, name, head.version - i);
        struct entry e = open_entry(path, head.key);
        if (e.fd < 0) {
            continue;
        }
        if (e.version != head.version - i) {
            errx(1, "invalid archive");
        }
        if (rename(path, name)) {
            err(1, "promote clip");
        }
        close_entry(&e);
        close_entry(&head);
        return 1;
    }
    close_entry(&head);
    return 0;
}

static void push_name(
    char ***list, size_t *count, size_t *cap, const char *s, const char *err_ctx) {
    if (*count == *cap) {
        size_t next = *cap ? *cap * 2 : 16;
        if (next > SIZE_MAX / sizeof **list) {
            errx(1, "%s", err_ctx);
        }
        char **grown = realloc(*list, next * sizeof **list);
        if (!grown) {
            err(1, "%s", err_ctx);
        }
        *list = grown;
        *cap = next;
    }
    (*list)[*count] = strdup(s);
    if (!(*list)[*count]) {
        err(1, "%s", err_ctx);
    }
    (*count)++;
}

/* Gather names before unlinking so mutations cannot disturb readdir's cursor. */
static size_t sweep(int history, const char *name, long long cutoff, long long *oldest_ms) {
    DIR *dir = opendir(history ? "history" : ".");
    if (!dir && history && errno == ENOENT) {
        return 0;
    }
    if (!dir) {
        err(1, "open clips");
    }
    int fd = dirfd(dir);
    if (fd < 0) {
        err(1, "clip directory");
    }

    char **paths = NULL;
    size_t count = 0;
    size_t cap = 0;

    for (;;) {
        errno = 0;
        struct dirent *de = readdir(dir);
        if (!de) {
            if (errno) {
                err(1, "scan clips");
            }
            break;
        }
        const char *s = de->d_name;
        if (!is_clip_filename(s, history) || (name && strncmp(name, s, NAME_SIZE - 1))) {
            continue;
        }
        if (oldest_ms) {
            struct stat st;
            if (fstatat(fd, s, &st, AT_SYMLINK_NOFOLLOW)) {
                err(1, "stat clip");
            }
            if (!S_ISREG(st.st_mode)) {
                errx(1, "invalid clip");
            }
            long long saved = to_milliseconds(st.st_mtimespec);
            if (saved > cutoff) {
                if (saved < *oldest_ms) {
                    *oldest_ms = saved;
                }
                continue;
            }
        }
        push_name(&paths, &count, &cap, s, "allocate cleanup");
    }

    for (size_t i = 0; i < count; i++) {
        if (!(oldest_ms && !history && promote_survivor(paths[i])) && unlinkat(fd, paths[i], 0)) {
            err(1, "delete clip");
        }
        free(paths[i]);
    }
    free(paths);
    closedir(dir);
    return count;
}

static long long read_ttl(void) {
    int fd = open("ttl", O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0 && errno == ENOENT) {
        return STORE_DEFAULT_TTL_MS;
    }
    if (fd < 0) {
        err(1, "open ttl");
    }

    char buf[32];
    struct stat st;
    if (fstat(fd, &st)) {
        err(1, "stat ttl");
    }
    if (!S_ISREG(st.st_mode) || st.st_size < 2 || st.st_size >= (off_t)sizeof buf) {
        errx(1, "invalid ttl");
    }

    size_t used = 0;
    while (used < sizeof buf - 1) {
        ssize_t n = read(fd, buf + used, sizeof buf - 1 - used);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            err(1, "read ttl");
        }
        if (n == 0) {
            break;
        }
        used += (size_t)n;
    }
    close(fd);
    buf[used] = '\0';

    if (used != (size_t)st.st_size || buf[used - 1] != '\n' || buf[0] < '1' || buf[0] > '9') {
        errx(1, "invalid ttl");
    }
    errno = 0;
    long long ttl = strtoll(buf, NULL, 10);
    if (errno || ttl <= 0 || strspn(buf, "0123456789") + 1 != used) {
        errx(1, "invalid ttl");
    }
    return ttl;
}

static void write_ttl(long long ttl) {
    char buf[32];
    int n = snprintf(buf, sizeof buf, "%lld\n", ttl);
    if (n <= 0 || n >= (int)sizeof buf) {
        errx(1, "invalid ttl");
    }
    int fd = start_stage();
    write_all(fd, buf, (size_t)n, "save ttl");
    if (fsync(fd) || close(fd)) {
        err(1, "save ttl");
    }
    commit_stage("ttl");
    sync_dir(".");
}

long long store_expire(long long new_ttl) {
    long long ttl = read_ttl();
    /*
     * Commit a shorter lifetime before deleting anything under the new rule.
     * For an extension, expire old entries first so they cannot reappear.
     */
    int shortening = new_ttl && new_ttl < ttl;
    if (shortening) {
        write_ttl(new_ttl);
    }

    struct timespec now;
    if (clock_gettime(CLOCK_REALTIME, &now)) {
        err(1, "expiry time");
    }
    long long now_ms = to_milliseconds(now);
    long long active_ttl = shortening ? new_ttl : ttl;
    long long cutoff = (now_ms < LLONG_MIN + active_ttl) ? LLONG_MIN : (now_ms - active_ttl);

    /*
     * Cache only a lower bound. Missing or invalid hints require a scan,
     * never extending the lifetime of existing entries.
     */
    long long oldest_ms = 0;
    int has_hint = read_expiry_hint(&oldest_ms);
    if (new_ttl || !has_hint || oldest_ms <= cutoff || oldest_ms > now_ms) {
        oldest_ms = now_ms;
        sweep(1, NULL, cutoff, &oldest_ms);
        sweep(0, NULL, cutoff, &oldest_ms);
        write_expiry_hint(oldest_ms);
    }

    if (new_ttl > ttl) {
        write_ttl(new_ttl);
    }
    return new_ttl ? new_ttl : ttl;
}

/* -------------------------------------------------------------------------- */
/* Archiving, lookup, and formatting                                          */
/* -------------------------------------------------------------------------- */

/*
 * When restoring a partial backup the head may be missing. Reconnect the
 * highest surviving sequence before allocating the next one.
 */
static struct entry recover_head(const char *name, const char *key) {
    struct entry head = open_entry(name, key);
    if (head.fd >= 0) {
        return head;
    }

    DIR *dir = opendir("history");
    if (!dir && errno == ENOENT) {
        return head;
    }
    if (!dir) {
        err(1, "open history");
    }

    long long newest = 0;
    for (;;) {
        errno = 0;
        struct dirent *de = readdir(dir);
        if (!de) {
            if (errno) {
                err(1, "scan history");
            }
            break;
        }
        if (strncmp(name, de->d_name, NAME_SIZE - 1) || !is_clip_filename(de->d_name, 1)) {
            continue;
        }
        errno = 0;
        long long v = strtoll(de->d_name + NAME_SIZE, NULL, 10);
        if (errno || v <= 0) {
            errx(1, "invalid archive number");
        }
        if (v > newest) {
            newest = v;
        }
    }
    closedir(dir);

    if (newest) {
        char path[HISTORY_SIZE];
        history_name(path, name, newest);
        head = open_entry(path, key);
        if (head.version != newest) {
            errx(1, "invalid archive");
        }
        if (rename(path, name)) {
            err(1, "restore head");
        }
    }
    return head;
}

static void archive_head(const char *name, const struct entry *e) {
    char path[HISTORY_SIZE];
    history_name(path, name, e->version);

    if (mkdir("history", 0700) && errno != EEXIST) {
        err(1, "history");
    }
    struct stat dir;
    if (lstat("history", &dir) || !S_ISDIR(dir.st_mode)) {
        errx(1, "invalid history directory");
    }
    if (link(name, path)) {
        if (errno != EEXIST) {
            err(1, "cannot preserve previous version");
        }
        /* A writer may have died after linking the old head, before rename. */
        struct stat prior_st;
        struct stat current_st;
        if (lstat(path, &prior_st) || fstat(e->fd, &current_st) ||
            prior_st.st_dev != current_st.st_dev || prior_st.st_ino != current_st.st_ino) {
            errx(1, "cannot preserve previous version");
        }
    }
    sync_dir("history");
}

/*
 * Prune archives strictly outside the KEEP_VERSIONS window. Fast path unlinks
 * contiguous slots in reverse; if the first expected slot is already missing
 * (for example, after an out-of-order expiry created a hole), scan history/
 * to reap any older orphaned slots for this key.
 */
static void prune_archives(const char *name, long long cutoff_ver, const char *retry) {
    if (cutoff_ver <= 0) {
        return;
    }

    char path[HISTORY_SIZE];
    history_name(path, name, cutoff_ver);
    if (unlink(path) == 0) {
        for (long long v = cutoff_ver - 1; v > 0; v--) {
            history_name(path, name, v);
            if (unlink(path) == 0) {
                continue;
            }
            if (errno != ENOENT) {
                err(1, "saved to history, pruning failed, %s", retry);
            }
            break;
        }
        return;
    }
    if (errno != ENOENT) {
        err(1, "saved to history, pruning failed, %s", retry);
    }

    DIR *dir = opendir("history");
    if (!dir) {
        if (errno == ENOENT) {
            return;
        }
        err(1, "saved to history, pruning failed, %s", retry);
    }
    int fd = dirfd(dir);
    if (fd < 0) {
        err(1, "saved to history, pruning failed, %s", retry);
    }

    char **stale = NULL;
    size_t count = 0;
    size_t cap = 0;
    for (;;) {
        errno = 0;
        struct dirent *de = readdir(dir);
        if (!de) {
            if (errno) {
                err(1, "saved to history, pruning failed, %s", retry);
            }
            break;
        }
        const char *s = de->d_name;
        if (strncmp(name, s, NAME_SIZE - 1) || !is_clip_filename(s, 1)) {
            continue;
        }
        errno = 0;
        long long v = strtoll(s + NAME_SIZE, NULL, 10);
        if (errno || v <= 0 || v > cutoff_ver) {
            continue;
        }
        push_name(&stale, &count, &cap, s, "saved to history, pruning failed");
    }

    for (size_t i = 0; i < count; i++) {
        if (unlinkat(fd, stale[i], 0) && errno != ENOENT) {
            err(1, "saved to history, pruning failed, %s", retry);
        }
        free(stale[i]);
    }
    free(stale);
    closedir(dir);
}

/*
 * Indices refer to surviving versions in the last KEEP_VERSIONS saves. A
 * backwards wall clock can expire a middle slot; never expose holes.
 */
static long long collect_versions(
    const char *name, long long head, long long *slots, long long limit) {
    if (!head || limit <= 0) {
        return 0;
    }
    long long count = 1;
    if (slots) {
        slots[0] = head;
    }
    for (long long i = 1; i < head && i < KEEP_VERSIONS && count < limit; i++) {
        char path[HISTORY_SIZE];
        history_name(path, name, head - i);
        struct stat st;
        if (lstat(path, &st)) {
            if (errno == ENOENT) {
                continue;
            }
            err(1, "check history");
        }
        if (!S_ISREG(st.st_mode)) {
            errx(1, "invalid history file");
        }
        if (slots) {
            slots[count] = head - i;
        }
        count++;
    }
    return count;
}

static struct entry open_archived(const char *name, const char *key, long long version) {
    char path[HISTORY_SIZE];
    history_name(path, name, version);
    struct entry e = open_entry(path, key);
    if (e.version != version) {
        errx(1, "invalid version %lld", version);
    }
    return e;
}

static void format_date(struct timespec t, char buf[32]) {
    struct tm local;
    if (!localtime_r(&t.tv_sec, &local) || !strftime(buf, 32, "%Y-%m-%d %H:%M:%S", &local)) {
        errx(1, "invalid clip date");
    }
}

static void print_preview(const struct entry *e) {
    /* Four bytes per UTF-8 scalar or escaped control character, plus quotes and LF. */
    unsigned char bytes[PREVIEW_SCALARS * 4];
    size_t n = e->len < sizeof bytes ? e->len : sizeof bytes;
    read_payload(e, (char *)bytes, n);

    char out[sizeof bytes + 3];
    size_t used = 0;
    size_t pos = 0;

    out[used++] = '\'';
    for (int i = 0; i < PREVIEW_SCALARS && pos < n; i++) {
        unsigned char c = bytes[pos++];
        if (c == '\n' || c == '\r' || c == '\t') {
            out[used++] = '\\';
            out[used++] = c == '\n' ? 'n' : c == '\r' ? 'r' : 't';
        } else if (c < 32 || c == 127 ||
                   (c == 0xc2 && pos < n && bytes[pos] >= 0x80 && bytes[pos] <= 0x9f)) {
            if (c == 0xc2) {
                c = bytes[pos++];
            }
            static const char hex[] = "0123456789abcdef";
            out[used++] = '\\';
            out[used++] = 'x';
            out[used++] = hex[c >> 4];
            out[used++] = hex[c & 15];
        } else {
            if (c >= 0x80 && (c < 0xc2 || c > 0xf4)) {
                errx(1, "invalid UTF-8 clip");
            }
            if (c == '\\' || c == '\'') {
                out[used++] = '\\';
            }
            out[used++] = (char)c;
            if (c >= 0xc2) {
                int extra = c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
                while (extra--) {
                    if (pos == n || (bytes[pos] & 0xc0) != 0x80) {
                        errx(1, "invalid UTF-8 clip");
                    }
                    out[used++] = (char)bytes[pos++];
                }
            }
        }
    }
    out[used++] = '\'';
    out[used++] = '\n';

    if (fwrite(out, 1, used, stdout) != used) {
        err(1, "stdout");
    }
}

static int compare_newest_first(const void *left, const void *right) {
    const struct entry *a = left;
    const struct entry *b = right;
    if (a->saved.tv_sec != b->saved.tv_sec) {
        return a->saved.tv_sec > b->saved.tv_sec ? -1 : 1;
    }
    if (a->saved.tv_nsec != b->saved.tv_nsec) {
        return a->saved.tv_nsec > b->saved.tv_nsec ? -1 : 1;
    }
    return strcmp(a->key, b->key);
}

/* -------------------------------------------------------------------------- */
/* Public store operations                                                    */
/* -------------------------------------------------------------------------- */

void store_put(const char *key, const char *text, size_t len, int publish) {
    char name[NAME_SIZE];
    key_name(key, name);

    struct entry old = recover_head(name, key);
    if (old.version == LLONG_MAX) {
        errx(1, "version limit reached");
    }

    int fd = start_stage();
    FILE *f = fdopen(fd, "w");
    if (!f || fprintf(f, "%lld %s\n", old.version + 1, key) < 0 || fwrite(text, 1, len, f) != len ||
        fflush(f) || fsync(fd)) {
        err(1, "write clip");
    }
    struct stat staged_st;
    long long saved_ms = 0;
    if (!fstat(fd, &staged_st)) {
        saved_ms = to_milliseconds(staged_st.st_mtimespec);
    }
    if (fclose(f)) {
        err(1, "write clip");
    }

    if (old.fd >= 0) {
        archive_head(name, &old);
    }
    close_entry(&old);
    commit_stage(name);
    lower_expiry_hint(saved_ms);

    /* The new head is visible even if directory sync or later pruning fails. */
    const char *retry =
        publish ? "clipboard unchanged, retry with ezclip cp" : "do not repeat the save";
    if (sync_dir_path(".", 0)) {
        err(1, "saved to history, durability uncertain, %s", retry);
    }

    prune_archives(name, old.version + 1 - KEEP_VERSIONS, retry);
}

char *store_get(const char *key, long long index, size_t *len) {
    if (index < 0 || index >= KEEP_VERSIONS) {
        errx(1, "no entry for '%s' at index %lld", key, index);
    }

    char name[NAME_SIZE];
    key_name(key, name);

    struct entry e = open_entry(name, key);
    long long slots[KEEP_VERSIONS];
    if (index >= collect_versions(name, e.version, slots, index + 1)) {
        errx(1, "no entry for '%s' at index %lld", key, index);
    }
    if (index) {
        close_entry(&e);
        e = open_archived(name, key, slots[index]);
    }

    char *text = malloc(e.len);
    if (!text) {
        err(1, "allocate clip");
    }
    read_payload(&e, text, e.len);
    *len = e.len;
    close_entry(&e);
    return text;
}

void store_history(const char *key, long long limit) {
    char name[NAME_SIZE];
    key_name(key, name);

    struct entry items[KEEP_VERSIONS];
    long long slots[KEEP_VERSIONS];
    items[0] = open_entry(name, key);
    long long count = collect_versions(name, items[0].version, slots, limit);
    for (long long i = 1; i < count; i++) {
        items[i] = open_archived(name, key, slots[i]);
    }
    store_unlock();

    for (long long i = 0; i < count; i++) {
        char when[32];
        format_date(items[i].saved, when);
        printf("%lld\t%s\t", i, when);
        print_preview(&items[i]);
        close_entry(&items[i]);
    }
}

void store_list(void) {
    DIR *dir = opendir(".");
    if (!dir) {
        err(1, "list clips");
    }

    struct entry *items = NULL;
    size_t count = 0;
    size_t cap = 0;

    for (;;) {
        errno = 0;
        struct dirent *de = readdir(dir);
        if (!de) {
            if (errno) {
                err(1, "list clips");
            }
            break;
        }
        if (!is_clip_filename(de->d_name, 0)) {
            continue;
        }
        struct entry e = open_entry(de->d_name, NULL);
        if (e.fd < 0) {
            continue;
        }
        close(e.fd);
        e.fd = -1;
        if (count == cap) {
            size_t next = cap ? cap * 2 : 16;
            if (next > SIZE_MAX / sizeof *items) {
                errx(1, "too many keys");
            }
            struct entry *grown = realloc(items, next * sizeof *items);
            if (!grown) {
                err(1, "allocate list");
            }
            items = grown;
            cap = next;
        }
        e.version = collect_versions(de->d_name, e.version, NULL, KEEP_VERSIONS);
        items[count++] = e;
    }
    closedir(dir);
    store_unlock();

    if (count) {
        qsort(items, count, sizeof *items, compare_newest_first);
    }
    for (size_t i = 0; i < count; i++) {
        char when[32];
        format_date(items[i].saved, when);
        printf("%s\t%lld\t%s\n", items[i].key, items[i].version, when);
        close_entry(&items[i]);
    }
    free(items);
}

void store_remove(const char *key) {
    char name[NAME_SIZE];
    key_name(key, name);
    struct stat st;
    int has_head = lstat(name, &st) == 0;
    if (!has_head && errno != ENOENT) {
        err(1, "remove key '%s'", key);
    }
    if (has_head && !S_ISREG(st.st_mode)) {
        errx(1, "expected a regular clip file");
    }

    /* Keep the head visible until archive cleanup succeeds. Older versions
     * could leave only archives behind, so allow an explicit retry on those. */
    size_t archives = sweep(1, name, 0, NULL);
    if (!has_head && !archives) {
        errx(1, "no clips saved for '%s'", key);
    }
    if (sync_dir_path("history", 1)) {
        err(1, "sync history");
    }
    if (has_head && unlink(name)) {
        err(1, "remove key '%s'", key);
    }
    sync_dir(".");
}

void store_purge(const char *home) {
    sweep(1, NULL, 0, NULL);
    if (rmdir("history") && errno != ENOENT && errno != ENOTEMPTY) {
        err(1, "remove history");
    }
    sweep(0, NULL, 0, NULL);
    discard_file(".pending");
    discard_file("ttl");
    discard_file("writer.lock");
    if (chdir("..") || (rmdir("ezclip") && errno != ENOTEMPTY)) {
        err(1, "remove store");
    }
    store_unlock();
    if (chdir(home)) {
        err(1, "HOME");
    }
}
