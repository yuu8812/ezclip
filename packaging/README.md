# Shipping ezclip

Push a new stable tag on a commit that is already on `main`. For example, to ship 0.1.1 from the current remote tip, run

```sh
git fetch origin main --tags
git tag -a v0.1.1 origin/main -m "ezclip 0.1.1"
git push origin refs/tags/v0.1.1
```

Use a new `vMAJOR.MINOR.PATCH` number with no leading zeros. The tag determines the version in both the release archive and the Homebrew formula. The default version in the development checkout is independent.

## Release workflow

1. [Release](https://github.com/yuu8812/ezclip/actions/workflows/release.yml) runs the same macOS checks as a pull request, including two local Homebrew installations and an upgrade with settings preserved.
2. On Ubuntu, the workflow checks the tag against `main`, normalizes tar metadata and builds a source archive, SHA-256 file and formula. It refuses a downgrade or a conflicting formula at the same version.
3. It publishes the archive and checksum to GitHub Releases. Both files must download publicly and match the build byte for byte before the workflow pushes `Formula/ezclip.rb` to [the tap](https://github.com/yuu8812/homebrew-tap).
4. A fresh Apple Silicon runner installs from the public tap, checks the version, manual and code signature, runs `brew test` and uninstalls the formula.

The tap builds from source with `-mcpu=apple-m1`. Local builds default to `-mcpu=native`. Test commands use isolated stores. The upgrade script only runs on disposable GitHub-hosted runners.

## Permissions and recovery

Only the publish job requests write access to release assets. Its `homebrew` environment allows `v*` tags only. The environment secret `HOMEBREW_TAP_DEPLOY_KEY` holds the SSH private key paired with a write deploy key on `yuu8812/homebrew-tap`. Keep the key exclusive to this tap.

For a transient failure, rerun the failed jobs on the original tag. An existing release is checked without replacing its assets. A matching formula needs no new commit. If only the install check failed, rerun that job. For a broken published build, fix it on main and ship a higher version. Do not move published tags or replace their archives.

## Local packaging check

```sh
make dist VERSION=0.1.0 REPOSITORY=yuu8812/ezclip
(cd dist && shasum -a 256 -c ezclip-0.1.0.tar.gz.sha256)
ruby -c dist/ezclip.rb
```

Use the workflow's archive for publication. A local tar implementation can produce different bytes.
