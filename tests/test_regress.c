/* Exercise process boundaries with the test clipboard and a disposable HOME. */
#include <CommonCrypto/CommonDigest.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

enum { MAX_ARGS = 8 };

struct buf {
    char *data;
    size_t len;
    size_t cap;
};

struct proc_result {
    int code;
    struct buf out;
    struct buf err;
};

static char g_tool[PATH_MAX];
static char g_store[PATH_MAX];
static char g_immutable_path[PATH_MAX];

static void require(int cond, const char *msg) {
    if (!cond) {
        errx(1, "FAIL: %s", msg);
    }
}

static void clear_immutable_on_exit(void) {
    if (g_immutable_path[0]) {
        (void)chflags(g_immutable_path, 0);
        g_immutable_path[0] = '\0';
    }
}

static void set_immutable(const char *path, int on) {
    if (on) {
        int n = snprintf(g_immutable_path, sizeof g_immutable_path, "%s", path);
        require(n > 0 && n < (int)sizeof g_immutable_path, "immutable path");
        if (chflags(path, UF_IMMUTABLE)) {
            g_immutable_path[0] = '\0';
            err(1, "chflags UF_IMMUTABLE %s", path);
        }
    } else {
        if (chflags(path, 0)) {
            err(1, "clear chflags %s", path);
        }
        g_immutable_path[0] = '\0';
    }
}

static void buf_append(struct buf *b, const char *src, size_t n) {
    if (b->len + n + 1 > b->cap) {
        size_t next = b->cap ? b->cap * 2 : 256;
        while (next < b->len + n + 1) {
            next *= 2;
        }
        char *grown = realloc(b->data, next);
        if (!grown) {
            err(1, "realloc");
        }
        b->data = grown;
        b->cap = next;
    }
    memcpy(b->data + b->len, src, n);
    b->len += n;
    b->data[b->len] = '\0';
}

static void buf_free(struct buf *b) {
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

static void result_free(struct proc_result *r) {
    buf_free(&r->out);
    buf_free(&r->err);
}

static void sha256_hex(const char *key, char out[65]) {
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    static const char hex[] = "0123456789abcdef";

    CC_SHA256(key, (CC_LONG)strlen(key), digest);
    for (size_t i = 0; i < sizeof digest; ++i) {
        out[2 * i] = hex[digest[i] >> 4];
        out[2 * i + 1] = hex[digest[i] & 15];
    }
    out[64] = '\0';
}

static void head_path(const char *key, char out[PATH_MAX]) {
    char hex[65];
    sha256_hex(key, hex);
    int n = snprintf(out, PATH_MAX, "%s/%s", g_store, hex);
    require(n > 0 && n < PATH_MAX, "head path");
}

static void history_path(const char *key, long long ver, char out[PATH_MAX]) {
    char hex[65];
    sha256_hex(key, hex);
    int n = snprintf(out, PATH_MAX, "%s/history/%s.%lld", g_store, hex, ver);
    require(n > 0 && n < PATH_MAX, "history path");
}

static void store_subpath(const char *rel, char out[PATH_MAX]) {
    int n = snprintf(out, PATH_MAX, "%s/%s", g_store, rel);
    require(n > 0 && n < PATH_MAX, "store subpath");
}

static int path_exists(const char *path) {
    struct stat st;
    return lstat(path, &st) == 0;
}

static void write_file_bytes(const char *path, const char *data, size_t len) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        err(1, "open %s", path);
    }
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, data + off, len - off);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            err(1, "write %s", path);
        }
        off += (size_t)n;
    }
    if (close(fd)) {
        err(1, "close %s", path);
    }
}

static struct buf read_file_bytes(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        err(1, "open %s", path);
    }
    struct buf b = {0};
    buf_append(&b, "", 0);
    char tmp[4096];
    for (;;) {
        ssize_t n = read(fd, tmp, sizeof tmp);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            err(1, "read %s", path);
        }
        if (n == 0) {
            break;
        }
        buf_append(&b, tmp, (size_t)n);
    }
    close(fd);
    return b;
}

static void set_nonblock(int fd) {
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        err(1, "fcntl O_NONBLOCK");
    }
}

static size_t count_lines(const struct buf *b) {
    size_t lines = 0;
    for (size_t i = 0; i < b->len; ++i) {
        if (b->data[i] == '\n') {
            ++lines;
        }
    }
    return lines;
}

/* Convert const CLI args to a mutable argv[] for execv in one place. */
static void build_argv(char *dst[MAX_ARGS], const char *const *args) {
    dst[0] = g_tool;
    size_t i = 0;
    while (args[i]) {
        require(i + 2 < MAX_ARGS, "too many CLI args");
        dst[i + 1] = (char *)(uintptr_t)args[i];
        ++i;
    }
    dst[i + 1] = NULL;
}

/*
 * Run g_tool with argv[1..] taken from args (NULL-terminated).
 * If input != NULL, pipe input_len bytes to stdin.
 * If closed_fd is 1 or 2, close that descriptor in the child (or pass
 * EZCLIP_TEST_CLOSE when running under sanitizers).
 */
static struct proc_result run_cli(const char *const *args, const char *input, size_t input_len,
    int closed_fd, int expected_code) {
    char *argv[MAX_ARGS];
    build_argv(argv, args);

    int in_pipe[2] = {-1, -1};
    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};

    if (input && pipe(in_pipe)) {
        err(1, "pipe stdin");
    }
    if (pipe(out_pipe) || pipe(err_pipe)) {
        err(1, "pipe stdio");
    }

    const char *san = getenv("SANITIZE");
    int use_env_close = (closed_fd > 0 && san && san[0] != '\0');

    pid_t pid = fork();
    if (pid < 0) {
        err(1, "fork");
    }
    if (pid == 0) {
        if (input) {
            if (dup2(in_pipe[0], STDIN_FILENO) < 0) {
                _exit(126);
            }
            close(in_pipe[0]);
            close(in_pipe[1]);
        }
        if (dup2(out_pipe[1], STDOUT_FILENO) < 0 || dup2(err_pipe[1], STDERR_FILENO) < 0) {
            _exit(126);
        }
        close(out_pipe[0]);
        close(out_pipe[1]);
        close(err_pipe[0]);
        close(err_pipe[1]);

        if (closed_fd > 0) {
            if (use_env_close) {
                char val[2] = {(char)('0' + closed_fd), '\0'};
                setenv("EZCLIP_TEST_CLOSE", val, 1);
            } else {
                close(closed_fd);
            }
        }
        execv(g_tool, argv);
        _exit(127);
    }

    if (input) {
        close(in_pipe[0]);
        set_nonblock(in_pipe[1]);
    }
    close(out_pipe[1]);
    close(err_pipe[1]);
    set_nonblock(out_pipe[0]);
    set_nonblock(err_pipe[0]);

    struct proc_result res = {0};
    buf_append(&res.out, "", 0);
    buf_append(&res.err, "", 0);

    size_t written = 0;
    int in_open = input != NULL;
    int out_open = 1;
    int err_open = 1;

    while (in_open || out_open || err_open) {
        struct pollfd fds[3];
        nfds_t nfds = 0;
        int idx_in = -1;
        int idx_out = -1;
        int idx_err = -1;

        if (in_open) {
            idx_in = (int)nfds;
            fds[nfds].fd = in_pipe[1];
            fds[nfds].events = POLLOUT;
            fds[nfds].revents = 0;
            ++nfds;
        }
        if (out_open) {
            idx_out = (int)nfds;
            fds[nfds].fd = out_pipe[0];
            fds[nfds].events = POLLIN;
            fds[nfds].revents = 0;
            ++nfds;
        }
        if (err_open) {
            idx_err = (int)nfds;
            fds[nfds].fd = err_pipe[0];
            fds[nfds].events = POLLIN;
            fds[nfds].revents = 0;
            ++nfds;
        }

        int rc = poll(fds, nfds, 10000);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            err(1, "poll");
        }
        require(rc > 0, "child I/O timed out");

        if (idx_in >= 0 && fds[idx_in].revents) {
            if (written < input_len) {
                ssize_t n = write(in_pipe[1], input + written, input_len - written);
                if (n > 0) {
                    written += (size_t)n;
                } else if (n < 0 && errno != EAGAIN && errno != EINTR) {
                    close(in_pipe[1]);
                    in_open = 0;
                }
            }
            if (in_open && written == input_len) {
                close(in_pipe[1]);
                in_open = 0;
            }
        }
        if (idx_out >= 0 && fds[idx_out].revents) {
            char tmp[4096];
            ssize_t n = read(out_pipe[0], tmp, sizeof tmp);
            if (n > 0) {
                buf_append(&res.out, tmp, (size_t)n);
            } else if (n == 0 || (errno != EAGAIN && errno != EINTR)) {
                close(out_pipe[0]);
                out_open = 0;
            }
        }
        if (idx_err >= 0 && fds[idx_err].revents) {
            char tmp[4096];
            ssize_t n = read(err_pipe[0], tmp, sizeof tmp);
            if (n > 0) {
                buf_append(&res.err, tmp, (size_t)n);
            } else if (n == 0 || (errno != EAGAIN && errno != EINTR)) {
                close(err_pipe[0]);
                err_open = 0;
            }
        }
    }

    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            err(1, "waitpid");
        }
    }
    require(WIFEXITED(status), "child terminated abnormally");
    res.code = WEXITSTATUS(status);
    if (res.code != expected_code) {
        errx(1, "FAIL: %s exited %d (expected %d): %s", args[0], res.code, expected_code,
            res.err.data);
    }
    return res;
}

static struct proc_result run1(const char *a1, int code) {
    const char *args[] = {a1, NULL};
    return run_cli(args, NULL, 0, 0, code);
}

static struct proc_result run2(const char *a1, const char *a2, int code) {
    const char *args[] = {a1, a2, NULL};
    return run_cli(args, NULL, 0, 0, code);
}

static struct proc_result run3(const char *a1, const char *a2, const char *a3, int code) {
    const char *args[] = {a1, a2, a3, NULL};
    return run_cli(args, NULL, 0, 0, code);
}

static void check_blocked_output_case(const char *const *args) {
    char *argv[MAX_ARGS];
    build_argv(argv, args);

    int p[2];
    if (pipe(p)) {
        err(1, "pipe");
    }

    pid_t pid = fork();
    if (pid < 0) {
        err(1, "fork");
    }
    if (pid == 0) {
        if (dup2(p[1], STDOUT_FILENO) < 0) {
            _exit(126);
        }
        close(p[0]);
        close(p[1]);
        execv(g_tool, argv);
        _exit(127);
    }
    close(p[1]);

    /* Read 1 byte so the child fills the pipe buffer and stalls on stdout. */
    char byte = 0;
    ssize_t first = read(p[0], &byte, 1);
    require(first == 1, "read first byte from blocked producer");

    int status = 0;
    require(waitpid(pid, &status, WNOHANG) == 0, "producer should still be blocked on stdout");

    /* Unrelated read and write must proceed without waiting on the stalled pipe. */
    struct proc_result r = run2("get", "small", 0);
    require(r.out.len == 5 && memcmp(r.out.data, "small", 5) == 0, "get small during backpressure");
    result_free(&r);

    r = run3("set", "small", "small", 0);
    result_free(&r);

    /* Drain the pipe so the producer can finish cleanly. */
    char drain[8192];
    for (;;) {
        ssize_t n = read(p[0], drain, sizeof drain);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            break;
        }
    }
    close(p[0]);

    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            err(1, "waitpid producer");
        }
    }
    require(WIFEXITED(status) && WEXITSTATUS(status) == 0, "producer exit status");
}

static void test_streams_lock_validation_and_backpressure(void) {
    struct proc_result r = run3("set", "small", "small", 0);
    result_free(&r);

    char lock[PATH_MAX];
    store_subpath("writer.lock", lock);

    static const char *const closed_cases[][3] = {
        {"get", "small", NULL},
        {"ls", NULL, NULL},
        {"ttl", NULL, NULL},
        {"history", "small", NULL},
        {"--version", NULL, NULL},
    };
    for (size_t i = 0; i < sizeof closed_cases / sizeof closed_cases[0]; ++i) {
        r = run_cli(closed_cases[i], NULL, 0, STDOUT_FILENO, 1);
        require(strstr(r.err.data, "stdout is closed") != NULL, "expected stdout is closed");
        result_free(&r);
    }

    static const char *const missing_args[] = {"get", "missing", NULL};
    r = run_cli(missing_args, NULL, 0, STDERR_FILENO, 1);
    result_free(&r);

    struct buf content = read_file_bytes(lock);
    require(content.len == 0, "writer.lock must remain empty");
    buf_free(&content);

    /* A corrupted nonempty lock file must be rejected rather than trusted. */
    write_file_bytes(lock, "corrupt", 7);
    r = run2("get", "small", 1);
    require(strstr(r.err.data, "store lock changed or invalid") != NULL, "reject nonempty lock");
    result_free(&r);
    write_file_bytes(lock, "", 0);

    static const char *const preview_args[] = {"set", "preview", NULL};
    const char c1_bytes[] = {'a', (char)0xc2, (char)0x9b, 'b'};
    r = run_cli(preview_args, c1_bytes, sizeof c1_bytes, 0, 0);
    result_free(&r);

    r = run2("history", "preview", 0);
    require(strstr(r.out.data, "a\\x9bb") != NULL, "C1 control preview escaping");
    result_free(&r);

    size_t big_len = 1u << 21;
    char *big = malloc(big_len);
    if (!big) {
        err(1, "malloc big");
    }
    memset(big, 'x', big_len);
    static const char *const big_args[] = {"set", "big", NULL};
    r = run_cli(big_args, big, big_len, 0, 0);
    result_free(&r);
    free(big);

    char long_key[6016];
    for (int i = 0; i < 40; ++i) {
        int prefix = snprintf(long_key, sizeof long_key, "%d", i);
        memset(long_key + prefix, 'a', 6000);
        long_key[prefix + 6000] = '\0';
        r = run3("set", long_key, "x", 0);
        result_free(&r);
    }

    static const char *const get_big[] = {"get", "big", NULL};
    static const char *const list_all[] = {"ls", NULL};
    check_blocked_output_case(get_big);
    check_blocked_output_case(list_all);

    puts("PASS  closed streams, lock validation and backpressure");
}

static void test_failure_boundaries(void) {
    struct proc_result r = run3("set", "rotate", "original", 0);
    result_free(&r);

    char f[PATH_MAX];
    char pending[PATH_MAX];
    char clip[PATH_MAX];
    head_path("rotate", f);
    store_subpath(".pending", pending);
    store_subpath("test.clip", clip);

    set_immutable(f, 1);
    r = run3("set", "rotate", "failed", 1);
    result_free(&r);
    require(!path_exists(pending), ".pending must be cleaned after pre-commit failure");
    set_immutable(f, 0);

    for (int i = 2; i <= 30; ++i) {
        char num[16];
        snprintf(num, sizeof num, "%d", i);
        r = run3("set", "rotate", num, 0);
        result_free(&r);
    }

    char first[PATH_MAX];
    char second[PATH_MAX];
    history_path("rotate", 1, first);
    history_path("rotate", 2, second);
    set_immutable(first, 1);
    r = run3("set", "rotate", "31", 1);
    require(
        strstr(r.err.data, "saved to history") != NULL && strstr(r.err.data, "ezclip cp") != NULL,
        "post-commit pruning failure diagnostic");
    result_free(&r);

    r = run2("get", "rotate", 0);
    require(
        r.out.len == 2 && memcmp(r.out.data, "31", 2) == 0, "new head visible after prune fail");
    result_free(&r);

    struct buf clip_bytes = read_file_bytes(clip);
    require(clip_bytes.len == 2 && memcmp(clip_bytes.data, "30", 2) == 0,
        "clipboard untouched after prune fail");
    buf_free(&clip_bytes);

    set_immutable(first, 0);

    r = run2("cp", "rotate", 0);
    result_free(&r);
    clip_bytes = read_file_bytes(clip);
    require(clip_bytes.len == 2 && memcmp(clip_bytes.data, "31", 2) == 0, "cp publishes head");
    buf_free(&clip_bytes);

    /* Remove slot 2 to create a hole before slot 1; next save must still reap slot 1. */
    if (unlink(second)) {
        err(1, "unlink slot 2");
    }
    r = run3("set", "rotate", "32", 0);
    result_free(&r);
    require(!path_exists(first), "orphaned archive behind hole must be pruned");

    char third[PATH_MAX];
    history_path("rotate", 3, third);
    set_immutable(third, 1);
    const char *args[] = {"set", "--no-copy", "rotate", "33", NULL};
    r = run_cli(args, NULL, 0, 0, 1);
    set_immutable(third, 0);
    require(strstr(r.err.data, "saved to history") && !strstr(r.err.data, "ezclip cp") &&
                !strstr(r.err.data, "capture"),
        "background pruning failure must not suggest copying or capturing");
    result_free(&r);

    const char interrupted[] = "34 rotate\ninterrupted write";
    write_file_bytes(pending, interrupted, sizeof interrupted - 1);
    r = run2("rm", "rotate", 0);
    result_free(&r);
    require(!path_exists(pending), "interrupted .pending removed on rm");

    puts("PASS  pre-commit failure, post-commit failure, hole pruning, interrupted removal");
}

static void test_clock_skew_and_recovery(void) {
    static const char *const msgs[] = {"a", "b", "c"};
    for (size_t i = 0; i < sizeof msgs / sizeof msgs[0]; ++i) {
        struct proc_result r = run3("set", "clock", msgs[i], 0);
        result_free(&r);
    }

    char f[PATH_MAX];
    char mid[PATH_MAX];
    head_path("clock", f);
    history_path("clock", 2, mid);

    struct timeval ancient[2] = {{1, 0}, {1, 0}};
    if (utimes(mid, ancient)) {
        err(1, "utimes mid");
    }

    struct proc_result r = run2("ttl", "600000", 0);
    result_free(&r);

    r = run3("get", "clock", "1", 0);
    require(r.out.len == 1 && r.out.data[0] == 'a', "dense index skips expired middle");
    result_free(&r);

    r = run2("history", "clock", 0);
    require(count_lines(&r.out) == 2, "history count after middle expiry");
    result_free(&r);

    r = run1("ls", 0);
    require(strstr(r.out.data, "clock\t2\t") != NULL, "ls count after middle expiry");
    result_free(&r);

    if (utimes(f, ancient)) {
        err(1, "utimes head");
    }
    r = run2("ttl", "600000", 0);
    result_free(&r);

    r = run2("get", "clock", 0);
    require(r.out.len == 1 && r.out.data[0] == 'a', "expired head promotes survivor");
    result_free(&r);

    r = run3("set", "clock", "d", 0);
    result_free(&r);
    r = run3("set", "clock", "e", 0);
    result_free(&r);

    r = run3("get", "clock", "2", 0);
    require(r.out.len == 1 && r.out.data[0] == 'a', "history intact after promotion");
    result_free(&r);

    /* Simulate partial restore with archives but no current head file. */
    if (unlink(f)) {
        err(1, "unlink head");
    }
    r = run3("set", "clock", "f", 0);
    result_free(&r);
    r = run3("set", "clock", "g", 0);
    result_free(&r);

    r = run3("get", "clock", "2", 0);
    require(r.out.len == 1 && r.out.data[0] == 'd', "recovered head sequence");
    result_free(&r);

    r = run2("ttl", "50", 0);
    result_free(&r);
    r = run3("set", "ttl", "gone", 0);
    result_free(&r);
    usleep(120000);

    char lock[PATH_MAX];
    char ttl_head[PATH_MAX];
    store_subpath("writer.lock", lock);
    head_path("ttl", ttl_head);
    if (unlink(lock)) {
        err(1, "unlink lock");
    }

    r = run2("get", "ttl", 1);
    result_free(&r);
    require(!path_exists(ttl_head), "missing lock triggers expiry scan");

    puts("PASS  reordered timestamps, dense indices, missing head and missing lock");
}

static void test_stale_lock_and_purge(void) {
    struct proc_result r = run2("ttl", "2592000000", 0);
    result_free(&r);
    r = run3("set", "secret", "value", 0);
    result_free(&r);

    char lock[PATH_MAX];
    char queued_head[PATH_MAX];
    char secret_head[PATH_MAX];
    store_subpath("writer.lock", lock);
    head_path("queued", queued_head);
    head_path("secret", secret_head);

    /* Simulate purge replacing the lock inode while a writer is queued on the old one. */
    int held = open(lock, O_RDWR);
    if (held < 0) {
        err(1, "open lock");
    }
    if (flock(held, LOCK_EX)) {
        err(1, "flock LOCK_EX");
    }

    int err_pipe[2];
    if (pipe(err_pipe)) {
        err(1, "pipe waiter");
    }
    pid_t waiter = fork();
    if (waiter < 0) {
        err(1, "fork waiter");
    }
    if (waiter == 0) {
        close(held);
        dup2(err_pipe[1], STDERR_FILENO);
        close(err_pipe[0]);
        close(err_pipe[1]);
        static const char *const args[] = {"set", "queued", "later", NULL};
        char *argv[MAX_ARGS];
        build_argv(argv, args);
        execv(g_tool, argv);
        _exit(127);
    }
    close(err_pipe[1]);

    usleep(200000);
    int status = 0;
    require(waitpid(waiter, &status, WNOHANG) == 0, "waiter should be blocked on lock");

    if (unlink(lock)) {
        err(1, "unlink held lock");
    }
    int replacement = open(lock, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (replacement < 0) {
        err(1, "create replacement lock");
    }
    close(replacement);

    if (flock(held, LOCK_UN)) {
        err(1, "flock LOCK_UN");
    }
    close(held);

    char drain[512];
    while (read(err_pipe[0], drain, sizeof drain) > 0) {
    }
    close(err_pipe[0]);

    while (waitpid(waiter, &status, 0) < 0) {
        if (errno != EINTR) {
            err(1, "waitpid waiter");
        }
    }
    require(WIFEXITED(status) && WEXITSTATUS(status) == 1, "stale writer must fail");
    require(!path_exists(queued_head), "stale writer must not write clip");

    r = run2("purge", "--yes", 0);
    result_free(&r);
    require(!path_exists(lock) && !path_exists(secret_head), "purge removes data and lock");

    r = run1("ttl", 0);
    require(
        r.out.len == 11 && memcmp(r.out.data, "2592000000\n", 11) == 0, "default ttl after purge");
    result_free(&r);

    puts("PASS  stale writer after lock replacement and data-only removal");
}

int main(int argc, char **argv) {
    if (argc != 3 || argv[2][0] != '/') {
        errx(2, "usage: %s TOOL ABSOLUTE_HOME", argv[0]);
    }
    signal(SIGPIPE, SIG_IGN);
    if (atexit(clear_immutable_on_exit)) {
        errx(1, "atexit");
    }

    if (!realpath(argv[1], g_tool)) {
        err(1, "realpath %s", argv[1]);
    }
    if (setenv("HOME", argv[2], 1)) {
        err(1, "setenv HOME");
    }
    int n = snprintf(g_store, sizeof g_store, "%s/.local/share/ezclip", argv[2]);
    require(n > 0 && n < (int)sizeof g_store, "store path");

    test_streams_lock_validation_and_backpressure();
    test_failure_boundaries();
    test_clock_skew_and_recovery();
    test_stale_lock_and_purge();
    return 0;
}
