# Design

ezclip maps each key to a bounded, versioned history on disk. By default, `set` updates the key's history first and then publishes the bytes to the shared macOS pasteboard. Background writers can save with `set --no-copy` while another handoff stays ready to paste.

## Command contract

- `set` and `capture` always append a new version, even when the payload matches the previous version. `get` and `cp` never mutate version history.
- `set [--no-copy] [--] KEY [TEXT]` reads TEXT or stdin. With `--no-copy`, it never reads or writes the pasteboard. The new version becomes index 0 even if the clipboard still contains an older version. Use `set -- --no-copy TEXT` for the literal key `--no-copy`.
- Version indices are zero-based offsets from the newest surviving version at the time the command runs.
- `get` writes the stored bytes to stdout verbatim with no added delimiter.
- `rm KEY` removes all versions of the key, including archives left without a head. If neither exists it exits with status 1.
- `ls` prints tab-separated `key`, `count`, and local timestamp (`YYYY-MM-DD HH:MM:SS`), newest first. `history` prints tab-separated `index`, local timestamp, and a single-quoted preview of up to 72 Unicode scalars with control characters escaped.
- Exit status `0` indicates success, `1` indicates an operational failure, and `2` indicates invalid arguments or invalid input text. Missing keys or versions fail for `get` and `cp`, while `ls` and `history` succeed with empty output. Running `ezclip` with no arguments prints usage; `--version` (`-V`) prints the build version.
- Keys must be printable, single-line UTF-8 with at least one non-whitespace character, compared byte-for-byte (case and Unicode normalization are preserved). Pass `--` before a key that starts with `-`.
- Payloads must be nonempty UTF-8 without NUL bytes. No encoding detection or normalization is performed. The pasteboard adapter reads and writes the `public.utf8-plain-text` flavor.

## Execution order and failure boundaries

```text
set     read input -> validate -> lock -> stage -> archive -> rename -> sync -> prune -> copy unless --no-copy
get     lock -> resolve version -> read bytes -> unlock -> write stdout
history lock -> open requested versions -> unlock -> write previews to stdout
ls      lock -> collect keys and counts -> unlock -> sort -> write stdout
rm      lock -> remove matching archives -> sync history -> unlink head if present -> sync store
```

A single exclusive advisory lock (`O_EXLOCK`) serializes mutations and pasteboard publication. Only plain `set` and `cp` publish to the clipboard. Input is read and validated before acquiring the lock. Read-only commands finish reading or opening descriptors under the lock and release it before writing to stdout, preventing a stalled downstream pipe from blocking other commands.

| Failure point | Resulting state |
| --- | --- |
| Before `rename` | Previous head remains intact; pasteboard is untouched. |
| After `rename`, during `fsync` or pruning | New version is visible on disk; error reports that the clip was saved and leaves the pasteboard untouched. |
| During pasteboard publication | Saved version remains on disk; retry with `ezclip cp` without creating another version. |

`rm` is not atomic across versions. If archive cleanup fails, some older versions may be gone, but an existing head remains visible for retry. If the final store directory sync fails, the files have already been removed. Directory and file syncs use `fsync`, which does not guarantee survival of a power loss.

`set` commits the store update before touching the pasteboard. On `capture`, ezclip inspects pasteboard flavor markers before reading any payload data, rejects concealed/transient/1Password/file-URL items, and fails if the pasteboard changes while reading.

## Storage layout

The store lives in `~/.local/share/ezclip/` on a local filesystem supporting hard links and atomic `rename`. Directories are created with mode `0700` and files with mode `0600`. Symlinks along the store path under `$HOME` are rejected, and after acquiring `writer.lock` the process verifies its owner, permissions, link count, and inode identity so a waiter racing with `purge` fails safely instead of writing into a deleted store.

```text
<sha256>            latest version of a key
history/<sha256>.N  archived version with sequence number N
writer.lock         exclusive lock file carrying an expiry hint xattr
ttl                 optional global lifetime in milliseconds
.pending            temporary staging file for atomic replacement
```

Each clip file starts with `<version> <key>\n` followed by the exact UTF-8 payload. Hashing keys with SHA-256 avoids path traversal, slash handling, and case-insensitive or normalization-insensitive filesystem collisions while the stored header verifies the exact key on read. (Hashing is for filename safety, not confidentiality.)

Before replacing a key's current file, the previous head is hard-linked into `history/<sha256>.N`. If a crash occurs after linking but before renaming `.pending`, a subsequent write accepts an existing archive link pointing to the same inode and cleans up any abandoned `.pending` file on the next locked open.

## Retention and expiration

Each key retains unexpired versions within the last 30 sequence numbers. Expiration is evaluated lazily on store access against each version file's modification time (`CLOCK_REALTIME`):

1. Sweep expired archive files first, collecting directory entries before unlinking.
2. If a key's head has expired (for example, after a backward clock jump leaves younger archives), promote the highest surviving archive within the 30-version window over the head; otherwise unlink it.
3. Expose surviving slots as dense zero-based indices. Reading index `0` opens only the head file; older indices inspect at most 29 archive slots.
4. If archives exist without a head (such as after a partial restore), the next save scans `history/` for that key to continue from the highest sequence number.

To avoid scanning on every command, `writer.lock` stores an extended attribute (`org.ezclip.oldest-ms`) holding a lower bound on the oldest surviving modification time. If the attribute is missing, expired, or unsupported by the filesystem, a full sweep runs. Shortening the TTL commits the new `ttl` file before sweeping under the stricter cutoff; extending it sweeps under the previous TTL first so already-expired entries cannot come back.

## Benchmarks

The ~70 KB figure is the size of the ezclip 0.1.0 executable. On an Apple M4 running macOS 27.0, the Homebrew build (`-Oz -flto -mcpu=apple-m1`) measured 71,064 bytes and the local build (`-Oz -flto -mcpu=native`) measured 71,128 bytes. Size varies by toolchain and build flags.

`make bench` measures end-to-end latency from zsh by launching a fresh process per invocation (10 warmup runs followed by 100 timed runs, reporting median and p95 alongside binary size, CPU, and macOS version):

- `get`: reads a 4 KiB clip from a key at the 30-version cap.
- `set`: reads 4 KiB from a file, rotates a key at the 30-version cap, and publishes to an isolated named pasteboard.

Using a named pasteboard keeps measurements isolated from the user's clipboard and from other apps reacting to general clipboard changes.

Sample output from the local build

```text
Apple M4  macOS 27.0  71128 bytes
clang  -Oz -flto -mcpu=native
4 KiB / 100 runs / fresh process / warm cache
get   median   1.94 ms   p95   2.30 ms
set   median   6.03 ms   p95   6.71 ms
```

## Source layout

| Path | Responsibility |
| --- | --- |
| [src/main.c](../src/main.c) | CLI dispatch, argument and UTF-8 validation, pasteboard publication |
| [src/store.c](../src/store.c) | Locking, atomic versioned storage, retention, previews |
| [src/pasteboard.c](../src/pasteboard.c) | macOS Pasteboard adapter and capture exclusions |
| [man/ezclip.1](../man/ezclip.1) | `mdoc(7)` manual page |
| [tests/mock_pasteboard.c](../tests/mock_pasteboard.c) | Test double for the pasteboard interface |
| [tests/check.zsh](../tests/check.zsh) | CLI behavior, permissions, concurrency, retention, failure injection |
| [tests/test_regress.c](../tests/test_regress.c) | Pipe backpressure, commit failures, lock replacement, clock skew |
| [tests/test_native.c](../tests/test_native.c) | macOS pasteboard round trips and marker rejection |
| [tests/install.zsh](../tests/install.zsh) | Install, purge, and uninstall boundaries |
| [tests/bench.zsh](../tests/bench.zsh) | End-to-end latency measurement |
| [vendor/utf8_range](../vendor/utf8_range/README.md) | Pinned UTF-8 validator and license |
