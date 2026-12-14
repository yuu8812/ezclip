/* ezclip: persistent, named UTF-8 clips for the macOS general pasteboard. */
#include "pasteboard.h"
#include "store.h"
#include "vendor/utf8_range/utf8_range.h"

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <locale.h>
#include <mach-o/dyld.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wchar.h>
#include <wctype.h>

#ifndef EZCLIP_VERSION
#define EZCLIP_VERSION "0.1.1"
#endif

static const char USAGE[] =
    "ezclip set [--] KEY [TEXT]       Save and copy for Command-V (default: stdin)\n"
    "ezclip set --no-copy [--] KEY [TEXT]\n"
    "                                 Save without reading or changing the clipboard\n"
    "ezclip capture [--] KEY          Save the current Mac clipboard text once, unchanged\n"
    "ezclip get [--] KEY [INDEX]      Write exact text to stdout, leaving clipboard alone\n"
    "ezclip cp [--] KEY [INDEX]       Copy again without adding a version\n"
    "ezclip history [--] KEY [LIMIT]  Show up to LIMIT previews, newest first (default: all)\n"
    "ezclip ls                        List keys, counts and last update times\n"
    "ezclip rm [--] KEY               Delete this key and its entire history\n"
    "                                 Also removes archives left by a failed deletion\n"
    "ezclip ttl [MS]                  Show/set global lifetime in ms (default 2592000000)\n"
    "                                 Shortening it immediately deletes expired versions.\n"
    "ezclip purge --yes               Delete stored data and settings only\n"
    "ezclip uninstall --yes           Purge and remove the ~/.local/bin command\n"
    "ezclip -h | --help               Print this help and exit\n"
    "ezclip -V | --version            Print version and exit\n"
    "Each key keeps up to 30 versions. Expiration runs on the next store access.\n"
    "INDEX starts at 0 (latest). Use -- before keys starting with '-'.\n"
    "Example: printf '%s' 'Next steps' | ezclip set session1-pass\n";

enum action {
    ACT_SET,
    ACT_CAPTURE,
    ACT_GET,
    ACT_COPY,
    ACT_HISTORY,
    ACT_LIST,
    ACT_REMOVE,
    ACT_TTL,
    ACT_PURGE,
    ACT_UNINSTALL,
};

struct command {
    const char *name;
    enum action op;
    int min_args;
    int max_args;
    int needs_stdout;
    int takes_key;
};

static const struct command COMMANDS[] = {
    {"set", ACT_SET, 3, 4, 0, 1},
    {"capture", ACT_CAPTURE, 3, 3, 0, 1},
    {"get", ACT_GET, 3, 4, 1, 1},
    {"cp", ACT_COPY, 3, 4, 0, 1},
    {"history", ACT_HISTORY, 3, 4, 1, 1},
    {"ls", ACT_LIST, 2, 2, 1, 0},
    {"rm", ACT_REMOVE, 3, 3, 0, 1},
    {"ttl", ACT_TTL, 2, 3, 1, 0},
    {"purge", ACT_PURGE, 3, 3, 0, 0},
    {"uninstall", ACT_UNINSTALL, 3, 3, 0, 0},
};

/*
 * A launcher may close standard streams. Never let an internal file become
 * a stdio destination, even temporarily during diagnostics or cleanup.
 */
static int reserve_streams(void) {
    int no_output = 0;
    for (int i = 0; i <= STDERR_FILENO; i++) {
        if (fcntl(i, F_GETFD) >= 0) {
            continue;
        }
        if (errno != EBADF || open("/dev/null", O_RDWR) != i) {
            _exit(1);
        }
        if (i == STDOUT_FILENO) {
            no_output = 1;
        }
    }
    return no_output;
}

static int finish_output(void) {
    if (fflush(stdout) || ferror(stdout) || fclose(stdout)) {
        err(1, "stdout");
    }
    return 0;
}

static const struct command *find_command(const char *name) {
    for (size_t i = 0; i < sizeof COMMANDS / sizeof COMMANDS[0]; i++) {
        if (!strcmp(COMMANDS[i].name, name)) {
            return &COMMANDS[i];
        }
    }
    errx(2, "unknown command. See ezclip --help");
}

static void validate_key(const char *key) {
    if (!utf8_range_IsValid(key, strlen(key))) {
        errx(2, "expected a printable, single-line UTF-8 key");
    }
    mbstate_t state = {0};
    int nonblank = 0;
    while (*key) {
        wchar_t wc;
        size_t n = mbrtowc(&wc, key, (size_t)MB_CUR_MAX, &state);
        if (n == (size_t)-1 || n == (size_t)-2 || !iswprint(wc)) {
            errx(2, "expected a printable, single-line UTF-8 key");
        }
        if (!iswspace(wc)) {
            nonblank = 1;
        }
        key += n;
    }
    if (!nonblank) {
        errx(2, "empty key");
    }
}

static long long parse_number_arg(enum action op, const char *raw) {
    errno = 0;
    long long value = strtoll(raw, NULL, 10);
    if (errno || !*raw || raw[strspn(raw, "0123456789")] ||
        ((op == ACT_HISTORY || op == ACT_TTL) && !value)) {
        errx(2, "%s",
            op == ACT_TTL       ? "expected positive milliseconds"
            : op == ACT_HISTORY ? "expected a positive limit"
                                : "expected a nonnegative index");
    }
    return value;
}

/* Read all of stdin up to INT_MAX bytes, rejecting NUL bytes on the fly. */
static char *read_stdin(size_t *out_len) {
    if (isatty(STDIN_FILENO)) {
        errx(2, "provide TEXT after the key or pipe text to this command");
    }

    size_t cap = 4096;
    size_t len = 0;
    char *buf = malloc(cap);
    if (!buf) {
        err(1, "allocate stdin");
    }

    for (;;) {
        if (len == cap) {
            if (cap == (size_t)INT_MAX) {
                char extra;
                ssize_t probe;
                do {
                    probe = read(STDIN_FILENO, &extra, 1);
                } while (probe < 0 && errno == EINTR);
                if (probe < 0) {
                    err(1, "stdin");
                }
                if (probe > 0) {
                    errx(2, "empty or oversized text");
                }
                break;
            }
            size_t next = cap <= (size_t)INT_MAX / 2 ? cap * 2 : (size_t)INT_MAX;
            char *grown = realloc(buf, next);
            if (!grown) {
                err(1, "grow stdin");
            }
            buf = grown;
            cap = next;
        }

        ssize_t n = read(STDIN_FILENO, buf + len, cap - len);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            err(1, "stdin");
        }
        if (n == 0) {
            break;
        }
        if (memchr(buf + len, '\0', (size_t)n)) {
            errx(2, "expected nonempty text without NUL bytes");
        }
        len += (size_t)n;
    }

    if (!len) {
        errx(2, "expected nonempty text without NUL bytes");
    }
    *out_len = len;
    return buf;
}

static void validate_text(const char *text, size_t len) {
    if (!len || len > (size_t)INT_MAX) {
        errx(2, "empty or oversized text");
    }
    if (!utf8_range_IsValid(text, len)) {
        errx(2, "expected UTF-8 text");
    }
}

static void remove_user_manpage(void) {
    int man1 = open(".local/share/man/man1", O_RDONLY | O_DIRECTORY | O_NOFOLLOW_ANY);
    if (man1 < 0) {
        return;
    }
    struct stat st;
    if (!fstatat(man1, "ezclip.1", &st, AT_SYMLINK_NOFOLLOW) && S_ISREG(st.st_mode)) {
        if (unlinkat(man1, "ezclip.1", 0) && errno != ENOENT) {
            warn("remove installed manpage");
        }
    }
    close(man1);
}

static void remove_installation(const char *home, int uninstall) {
    int bin = -1;
    struct stat original;

    if (uninstall) {
        char executable[PATH_MAX];
        char installed[PATH_MAX];
        char target[PATH_MAX];
        uint32_t size = sizeof executable;

        bin = open(".local/bin", O_RDONLY | O_DIRECTORY | O_NOFOLLOW_ANY);
        if (bin < 0 || fstatat(bin, "ezclip", &original, AT_SYMLINK_NOFOLLOW) ||
            _NSGetExecutablePath(executable, &size) || !realpath(executable, target) ||
            !realpath(".local/bin/ezclip", installed) || strcmp(target, installed)) {
            errx(1, "expected ~/.local/bin/ezclip. For Homebrew use brew uninstall ezclip. "
                    "To delete data only use ezclip purge --yes");
        }
    }

    if (store_open(0)) {
        store_purge(home);
    }

    /* A developer's build or a package manager's binary belongs to its owner. */
    if (uninstall) {
        struct stat current;
        if (fstatat(bin, "ezclip", &current, AT_SYMLINK_NOFOLLOW) ||
            original.st_dev != current.st_dev || original.st_ino != current.st_ino) {
            errx(1, "installed command changed during uninstall");
        }
        if (unlinkat(bin, "ezclip", 0)) {
            err(1, "remove installed command");
        }
        close(bin);
        remove_user_manpage();
    }
}

static void publish_pasteboard(enum action op, const char *text, size_t len) {
    int status = pasteboard_copy(text, len);
    if (status) {
        errx(1, "%spasteboard failed (%d). Retry with ezclip cp",
            op == ACT_SET ? "saved to history, " : "", status);
    }
}

int main(int argc, char **argv) {
    int no_output = reserve_streams();

    if (argc == 1 || (argc == 2 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h")))) {
        if (no_output) {
            errx(1, "stdout is closed");
        }
        fputs(USAGE, stdout);
        return finish_output();
    }
    if (argc == 2 && (!strcmp(argv[1], "--version") || !strcmp(argv[1], "-V"))) {
        if (no_output) {
            errx(1, "stdout is closed");
        }
        printf("ezclip %s\n", EZCLIP_VERSION);
        return finish_output();
    }

    const struct command *cmd = find_command(argv[1]);
    int copy_on_set = cmd->op == ACT_SET;
    if (copy_on_set && argc >= 3 && !strcmp(argv[2], "--no-copy")) {
        copy_on_set = 0;
        argv++;
        argc--;
    }
    if (argc == 3 && (!strcmp(argv[2], "--help") || !strcmp(argv[2], "-h"))) {
        if (no_output) {
            errx(1, "stdout is closed");
        }
        fputs(USAGE, stdout);
        return finish_output();
    }
    if (cmd->takes_key && argc >= 3) {
        if (!strcmp(argv[2], "--")) {
            argv++;
            argc--;
        } else if (argv[2][0] == '-') {
            errx(2, "unknown option '%s' (use -- before keys starting with '-')", argv[2]);
        }
    }
    if (argc < cmd->min_args || argc > cmd->max_args) {
        errx(2, "wrong argument count. See ezclip --help");
    }
    if (no_output && cmd->needs_stdout) {
        errx(1, "stdout is closed");
    }

    if (!setlocale(LC_CTYPE, "UTF-8")) {
        errx(1, "UTF-8 locale unavailable");
    }
    const char *home = getenv("HOME");
    if (!home || home[0] != '/') {
        errx(1, "expected an absolute HOME directory");
    }
    if (chdir(home)) {
        err(1, "HOME");
    }
    umask(0077);

    if (cmd->op == ACT_UNINSTALL || cmd->op == ACT_PURGE) {
        if (strcmp(argv[2], "--yes")) {
            errx(2, "deletion requires --yes");
        }
        remove_installation(home, cmd->op == ACT_UNINSTALL);
        return 0;
    }

    const char *key = NULL;
    if (cmd->takes_key) {
        key = argv[2];
        validate_key(key);
    }

    long long number_arg = cmd->op == ACT_HISTORY ? LLONG_MAX : 0;
    if ((cmd->op != ACT_SET && argc == 4) || (cmd->op == ACT_TTL && argc == 3)) {
        number_arg = parse_number_arg(cmd->op, argv[argc - 1]);
    }

    size_t len = 0;
    char *text = NULL;
    int owns_text = 0;
    if (cmd->op == ACT_CAPTURE) {
        text = pasteboard_capture(&len);
        owns_text = 1;
        validate_text(text, len);
    } else if (cmd->op == ACT_SET) {
        if (argc == 3) {
            text = read_stdin(&len);
            owns_text = 1;
        } else {
            text = argv[3];
            len = strlen(text);
        }
        validate_text(text, len);
    }

    int create_store =
        cmd->op == ACT_SET || cmd->op == ACT_CAPTURE || (cmd->op == ACT_TTL && number_arg);
    if (!store_open(create_store)) {
        if (cmd->op == ACT_TTL) {
            printf("%lld\n", STORE_DEFAULT_TTL_MS);
        } else if (cmd->op != ACT_LIST && cmd->op != ACT_HISTORY) {
            errx(1, "no clips saved");
        }
        return finish_output();
    }

    long long ttl = store_expire(cmd->op == ACT_TTL ? number_arg : 0);
    switch (cmd->op) {
    case ACT_TTL:
        store_unlock();
        printf("%lld\n", ttl);
        break;
    case ACT_LIST:
        store_list();
        break;
    case ACT_HISTORY:
        store_history(key, number_arg);
        break;
    case ACT_REMOVE:
        store_remove(key);
        store_unlock();
        break;
    case ACT_SET:
    case ACT_CAPTURE:
        store_put(key, text, len, copy_on_set);
        if (copy_on_set) {
            publish_pasteboard(cmd->op, text, len);
        }
        store_unlock();
        break;
    case ACT_GET:
        text = store_get(key, number_arg, &len);
        owns_text = 1;
        store_unlock();
        if (fwrite(text, 1, len, stdout) != len) {
            err(1, "stdout");
        }
        break;
    case ACT_COPY:
        text = store_get(key, number_arg, &len);
        owns_text = 1;
        publish_pasteboard(cmd->op, text, len);
        store_unlock();
        break;
    case ACT_PURGE:
    case ACT_UNINSTALL:
        abort();
    }

    if (owns_text) {
        free(text);
    }
    return finish_output();
}
