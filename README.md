# ezclip

**AI took ⌘C. You still have ⌘V.** *For now.*

Two coding agents, one Mac clipboard. Save both handoffs. Choose which one to paste.

```sh
# Agent A prepares a handoff
ezclip set api 'Retries fixed. Test HTTP 429 next.'

# Agent B finishes in the background
ezclip set --no-copy ui 'Tabs fixed. Check Safari.'
```

**Open a fresh session and press ⌘V.** You get “Retries fixed. Test HTTP 429 next.”

Copied something else? `ezclip cp api` brings the handoff back. When you return to the UI, ask the next agent to run `ezclip get ui`.

One history per key. [~70 KB](docs/design.md#benchmarks), native C17, no background process. Only `ezclip capture KEY` reads the clipboard.

## Install

On an Apple Silicon Mac with Xcode Command Line Tools, install from the [Homebrew tap](https://github.com/yuu8812/homebrew-tap).

```sh
brew install yuu8812/tap/ezclip
```

Homebrew verifies the [release archive](https://github.com/yuu8812/ezclip/releases/latest) and builds from source. To update, run `brew update && brew upgrade yuu8812/tap/ezclip`.

<details>
<summary>Install from a Git checkout</summary>

```sh
git clone https://github.com/yuu8812/ezclip.git &&
  cd ezclip && make install
```

Add `~/.local/bin` to your `PATH` if needed. Use `REPLACE=1` to upgrade or `PREFIX=...` to change the install location.

</details>

If you have both installations, `which -a ezclip` shows which command takes precedence.

## Agent setup

Add this to your project's `AGENTS.md` or `CLAUDE.md`.

```markdown
## Handoffs

When asked for a handoff, use ezclip if available. Pick a unique key per task.
Include progress, checks run and the next step. Omit secrets.
Send it once via stdin to `ezclip set KEY` for immediate paste.
For background work, use `ezclip set --no-copy KEY`.
Report the key and whether you copied it. Leave delivery to the user.
To pick up a handoff, run `ezclip get KEY` with the requested key.
```

For a multiline handoff, use a quoted delimiter to keep the shell from expanding the text.

```sh
ezclip set --no-copy api-retries <<'END'
The API client now retries HTTP 429 responses.
Unit tests pass. Staging verification is pending.
END
```

Read it with `ezclip get api-retries` or copy it with `ezclip cp api-retries`. Both use the latest version by default.

If an error says `saved to history`, the version already exists. If you intended to copy it, retry with `ezclip cp KEY`. Repeating `set` adds another version.

## Commands

| Command | Effect | System clipboard |
| --- | --- | --- |
| `set KEY [TEXT]` | Append text from `TEXT` or stdin | Replace |
| `set --no-copy KEY [TEXT]` | Append text from `TEXT` or stdin for later use | Unchanged |
| `capture KEY` | Save the current clipboard plain text once | Read once |
| `get KEY [INDEX]` | Write exact bytes to stdout | Unchanged |
| `cp KEY [INDEX]` | Copy a saved version without adding one | Replace |
| `history KEY [LIMIT]` | Show index, local time, and preview (newest first) | Unchanged |
| `ls` | List keys, version counts, and last save times | Unchanged |
| `rm KEY` | Delete all versions, including archives left after a failed deletion | Unchanged |
| `ttl [MS]` | Print or set the global lifetime in milliseconds | Unchanged |
| `purge --yes` | Delete all stored clips and settings | Unchanged |
| `uninstall --yes` | Purge data and remove `~/.local/bin/ezclip` and its manpage | Unchanged |
| `--version`, `-V` | Print version and exit | Unchanged |

- `INDEX` is zero-based from the latest surviving version (`0` is latest, `1` is previous).
- Payloads must be nonempty UTF-8 without NUL bytes. Trailing newlines are preserved verbatim.
- Keys are printable, single-line, case-sensitive UTF-8. Use `--` before keys starting with `-`.
- See the [CLI contract](docs/design.md#command-contract) or `man ezclip` for details.

## Storage and removal

**Keep secrets out.** Anyone with access to the same user account can read the plaintext files in `~/.local/share/ezclip/` (`0700` / `0600`), including clips saved with `--no-copy`.

Ordinary copies are never recorded automatically. Explicit `capture` refuses items marked as concealed, transient, auto-generated, 1Password, or file URLs, though unmarked secrets can still be captured.

Each key keeps unexpired versions from its last 30 saves. Entries expire after 30 days (`2592000000` ms) by default, swept lazily on the next store access. Shortening `ttl` deletes expired entries across all keys immediately.

If archive cleanup failed during `rm KEY`, fix the cause and retry the same command before reusing the key. This works even if a failed deletion in v0.1.0 left the key out of `ezclip ls`.

To remove the Homebrew installation, run `brew uninstall yuu8812/tap/ezclip`. Your clips and settings stay on disk. To delete them too, run `ezclip purge --yes` **before** uninstalling. All installations under the same user share that data.

For a default `~/.local` source install, `ezclip uninstall --yes` removes the command, manual and data. Remove custom `PREFIX` installs manually. Deleting stored data leaves the current Mac clipboard unchanged.

## Development

```sh
make              # build ./ezclip
make test         # CLI, C regression, isolated macOS pasteboard, and install tests
make sanitize     # run tests under ASan and UBSan
make lint         # strict C warnings, Clang Static Analyzer, mandoc, script checks
make format-check # verify clang-format 21.1.8 formatting
make bench        # end-to-end get/set latency on an isolated pasteboard
```

See [the design](docs/design.md), [development rules](AGENTS.md) and [release workflow](packaging/README.md).
