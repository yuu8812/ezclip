#!/bin/sh
# Produce a source archive and a matching formula for a separate tap.
set -eu
version=${VERSION:?Set VERSION to a release number such as 0.1.0}
repo=${REPOSITORY:-${GITHUB_REPOSITORY:-}}
case "$version" in
    *[!0-9.]*)
        echo "VERSION must be a semantic version such as 0.1.0" >&2
        exit 2
        ;;
esac
printf '%s\n' "$version" | grep -Eq '^(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)$' || {
    echo "VERSION must match MAJOR.MINOR.PATCH" >&2
    exit 2
}
case "$repo" in
    *[!a-zA-Z0-9._/-]*)
        echo "Set REPOSITORY to the GitHub owner/repository" >&2
        exit 2
        ;;
esac
printf '%s\n' "$repo" | grep -Eq '^[a-zA-Z0-9][a-zA-Z0-9-]*/[a-zA-Z0-9][a-zA-Z0-9_.-]*$' || {
    echo "Set REPOSITORY to the GitHub owner/repository" >&2
    exit 2
}

mkdir -p dist
stage=$(mktemp -d dist/.stage.XXXXXX)
trap 'rm -rf "$stage"' EXIT
name="ezclip-$version"
archive="$name.tar.gz"
mkdir -p "$stage/$name/src" "$stage/$name/man" "$stage/$name/packaging" \
    "$stage/$name/vendor/utf8_range" "$stage/$name/docs" "$stage/$name/tests"
cp .clang-format LICENSE README.md AGENTS.md "$stage/$name/"
sed "s/^VERSION ?= .*/VERSION ?= $version/" Makefile > "$stage/$name/Makefile"
cp src/main.c src/store.c src/store.h src/pasteboard.c src/pasteboard.h "$stage/$name/src/"
cp man/ezclip.1 "$stage/$name/man/"
cp docs/design.md "$stage/$name/docs/"
cp tests/test_native.c tests/test_regress.c tests/mock_pasteboard.c \
   tests/bench.zsh tests/check.zsh tests/install.zsh "$stage/$name/tests/"
cp packaging/dist.sh packaging/check-brew.sh packaging/README.md packaging/ezclip.rb.in \
   "$stage/$name/packaging/"
cp vendor/utf8_range/LICENSE vendor/utf8_range/README.md vendor/utf8_range/utf8_range.c \
   vendor/utf8_range/utf8_range.h vendor/utf8_range/utf8_range_neon.inc \
   vendor/utf8_range/utf8_range_sse.inc "$stage/$name/vendor/utf8_range/"
COPYFILE_DISABLE=1 tar -czf "dist/$archive" -C "$stage" "$name"
(cd dist && shasum -a 256 "$archive" > "$archive.sha256")
hash=$(cut -d ' ' -f 1 "dist/$archive.sha256")
sed -e "s|@REPOSITORY@|$repo|g" -e "s|@VERSION@|$version|g" \
    -e "s|@ARCHIVE@|$archive|g" -e "s|@SHA256@|$hash|g" \
    packaging/ezclip.rb.in > dist/ezclip.rb
printf '%s\n' "dist/$archive" "dist/$archive.sha256" "dist/ezclip.rb"
