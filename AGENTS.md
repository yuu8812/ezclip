# Working on ezclip

Read the [CLI contract](docs/design.md#command-contract) before changing behavior.

- Keep the CLI one-shot with explicit `capture`, preserving raw UTF-8 bytes and trailing newlines.
- Commit to the store before modifying the clipboard; retrying with `cp` must never append a version.
- Never touch the user's clipboard or store in tests. Run tests through `make test`, which uses temporary `HOME` directories, a pasteboard test double, and an isolated named pasteboard.
- Format C changes with `make format` (clang-format 21.1.8 to match CI).
- Run `make format-check`, `make lint`, and `make test` before submitting changes, plus `make sanitize` for C changes.
- Include `make bench` output and build flags alongside any performance claims.
- Keep vendored code under `vendor/` unmodified, and record upstream revision and license on updates.
- Update `--help`, `man/ezclip.1`, `README.md`, `docs/design.md`, and tests together when CLI behavior changes.

## Handoffs

When preparing a handoff, use ezclip if available. Choose a descriptive key per task, send the complete message once via stdin to `ezclip set KEY`, and omit secrets. On success, report the key to the user so they can paste it or read it later with `ezclip get KEY`.
