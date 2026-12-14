# Source releases

The Homebrew formula builds ezclip from a checksummed source archive rather than shipping a prebuilt binary. Homebrew builds target `-mcpu=apple-m1` so the formula works across Apple Silicon machines, while local `make` builds default to `-mcpu=native`.

## Creating a release archive

From a clean checkout, run the full verification suite and generate the archive and formula under `dist/`:

```sh
make format-check
make lint
make test
make sanitize
make dist VERSION=0.1.0 REPOSITORY=owner/ezclip
(cd dist && shasum -a 256 -c ezclip-0.1.0.tar.gz.sha256)
```

Upload `dist/ezclip-0.1.0.tar.gz` and its `.sha256` file to the matching GitHub release tag (`v0.1.0`), then copy `dist/ezclip.rb` to `Formula/ezclip.rb` in the tap repository. Avoid rebuilding the tarball after generating the formula, since tar metadata can change the archive checksum.

Once published, verify the tap end-to-end:

```sh
brew install owner/tap/ezclip
brew test owner/tap/ezclip
```

## CI verification

On hosted macOS runners, [check-brew.sh](check-brew.sh) exercises `make dist`, local tap installation, version upgrade with settings preserved, `brew test`, code signature verification, `purge --yes`, and `brew uninstall` inside a temporary `HOME`. Adding prebuilt bottles later follows the [Homebrew tap documentation](https://docs.brew.sh/How-to-Create-and-Maintain-a-Tap); distributing standalone macOS binaries outside Homebrew would require signing and notarization.
