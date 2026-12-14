#!/bin/sh
# Run only on a disposable hosted runner. All ezclip invocations use test homes.
set -eu
[ "${GITHUB_ACTIONS:-}" = true ] && [ "${RUNNER_ENVIRONMENT:-}" = github-hosted ] || exit 2
export HOMEBREW_NO_AUTO_UPDATE=1 HOMEBREW_NO_INSTALL_CLEANUP=1 HOMEBREW_NO_ANALYTICS=1
tap="$(brew --repository)/Library/Taps/ezclip-ci/homebrew-local"
formula=ezclip-ci/local/ezclip
bin="$(brew --prefix)/bin/ezclip"
[ ! -e "$tap" ] && [ ! -e "$bin" ] && [ ! -L "$bin" ] || exit 1
home=$(mktemp -d)
trap 'rm -rf "$home"' EXIT
mkdir -p "$tap/Formula"
git -C "$tap" init -q -b main
for version in 0.0.1 0.0.2; do
    make dist VERSION="$version"
    archive="ezclip-$version.tar.gz"
    (cd dist && shasum -a 256 -c "$archive.sha256")
    tar -xOf "dist/$archive" "ezclip-$version/Makefile" | grep -Fx "VERSION ?= $version"
    awk -v url="  url \"file://$PWD/dist/$archive\"" '
        /^  url / { print url; next }
        { print }
    ' dist/ezclip.rb > "$tap/Formula/ezclip.rb"
    git -C "$tap" add Formula/ezclip.rb
    git -C "$tap" -c user.name=CI -c user.email=ci@example.invalid commit -qm "Test $version"
    if [ "$version" = 0.0.1 ]; then
        brew install "$formula"
        HOME="$home" "$bin" ttl 60000
    else
        brew upgrade "$formula"
        [ "$(HOME="$home" "$bin" ttl)" = 60000 ]
    fi
    brew test "$formula"
    codesign --verify --strict "$bin"
done
if HOME="$home" "$bin" uninstall --yes; then exit 1; fi
[ "$(HOME="$home" "$bin" ttl)" = 60000 ]
HOME="$home" "$bin" purge --yes
[ ! -e "$home/.local/share/ezclip" ]
brew uninstall "$formula"
[ ! -e "$bin" ] && [ ! -L "$bin" ]
