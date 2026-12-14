set -euo pipefail
export HOME=${1:?run this script through make}
built=${2:?pass built binary path}
[[ $HOME == /* && -d $HOME && -x $built ]] || exit 1
tool="$HOME/.local/bin/ezclip"
manpage="$HOME/.local/share/man/man1/ezclip.1"
store="$HOME/.local/share/ezclip"
[[ -x $tool && ! -L $tool && -f $manpage ]] || exit 1
"$tool" --help >/dev/null
[[ $("$tool" --version) == ezclip\ * ]] || exit 1
[[ $("$tool" ttl 60000) == 60000 && $("$tool" ttl) == 60000 ]] || exit 1

# Re-installing an identical executable succeeds without REPLACE=1.
make -s install PREFIX= HOME="$HOME" OUT="$built"

# Replacing a different regular file requires REPLACE=1.
printf 'older binary' > "$tool"
chmod 755 "$tool"
if make -s install PREFIX= HOME="$HOME" OUT="$built" 2>/dev/null; then exit 1; fi
make -s install PREFIX= REPLACE=1 HOME="$HOME" OUT="$built"
cmp -s "$built" "$tool"

# Symlink destinations for binary or manpage must be refused even with REPLACE=1.
mv "$tool" "$HOME/real-bin"
ln -s "$HOME/real-bin" "$tool"
if make -s install PREFIX= REPLACE=1 HOME="$HOME" OUT="$built" 2>/dev/null; then exit 1; fi
rm "$tool"
mv "$HOME/real-bin" "$tool"

mv "$manpage" "$HOME/real-man"
ln -s "$HOME/real-man" "$manpage"
if make -s install PREFIX= REPLACE=1 HOME="$HOME" OUT="$built" 2>/dev/null; then exit 1; fi
rm "$manpage"
mv "$HOME/real-man" "$manpage"

# A different binary must not be able to remove the installed one.
cp "$tool" "$HOME/other"
if "$HOME/other" uninstall --yes 2>/dev/null; then exit 1; fi
[[ -e $store/ttl && -x $tool && -f $manpage ]] || exit 1
"$tool" purge --yes
[[ ! -e $store && -x $tool && -f $manpage && $("$tool" ttl) == 2592000000 ]] || exit 1
"$tool" ttl 60000 >/dev/null
"$tool" uninstall --yes
[[ ! -e $tool && ! -e $manpage && ! -e $store ]] || exit 1
print 'PASS  install, upgrade, symlink refusal, manpage, settings and uninstall'
