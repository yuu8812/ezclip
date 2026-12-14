set -euo pipefail
export HOME=${1:?run this script through make}
shift
[[ $HOME == /* && -d $HOME ]] || exit 1
cd "$HOME"
tool="$HOME/ezclip"
store="$HOME/.local/share/ezclip"
clip="$store/test.clip"
keyfile() { printf %s "$1" | shasum -a 256 | cut -d ' ' -f1; }
fail() { print -u2 "FAIL $*"; exit 1; }
reject_code() {
    local expected=$1
    shift
    local rc=0
    "$tool" "$@" 2>error.log || rc=$?
    (( rc == expected )) || fail "expected exit $expected (got $rc): $*"
    if grep -Eq 'Sanitizer|runtime error' error.log; then fail "sanitizer error"; fi
}
reject1() { reject_code 1 "$@"; }
reject2() { reject_code 2 "$@"; }

"$tool" >/dev/null
[[ $("$tool" set --help) == *--no-copy* ]] || fail 'missing --no-copy help'
[[ $("$tool" --version) == ezclip\ * && $("$tool" -V) == ezclip\ * ]] || fail "version flag"
[[ -z $("$tool" ls) && ! -e $store ]] || fail "empty list"
HOME=relative reject1 ls
reject2 bogus --help
reject2 bogus
reject2 set --help text
reject2 history --limit 5
reject2 set --foo bar
reject2 set --no-copy
reject2 set --no-copy --
reject2 set --no-copy --no-copy k v
reject2 set --no-copy k v extra
reject2 set --no-copy k </dev/null
printf '\377' | reject2 set --no-copy k
reject2 get --no-copy k
reject2 get -h 0
reject1 get missing
reject1 rm missing
reject2 set "" a
reject2 set "   " a
reject2 set $'bad\nkey' b
reject2 set k </dev/null
printf 'a\0b' | reject2 set k
printf '\377' | reject2 set k
reject2 capture
reject2 capture k unexpected
reject2 history k 0
reject2 history k -1
reject2 history k 1.5
reject2 get k -1
reject2 get k 9223372036854775808
reject2 get k 1.5
[[ ! -e $store ]] || fail "invalid input must not initialize store"

key='session1-pass'
printf '%s\n\n' $'引き継ぎ 🎨\r\n$HOME \t `echo` \033[31m' > original
COPY_FAIL=1 "$tool" set --no-copy background <original
[[ ! -e $clip ]] || fail 'background save created clipboard'
"$tool" get background | cmp original -
"$tool" set -- --no-copy foreground
[[ $(cat "$clip") == foreground ]] || fail 'literal --no-copy key'
"$tool" set --no-copy -- --no-copy 'background update'
[[ $("$tool" get -- --no-copy) == 'background update' ]] || fail 'escaped background key'
[[ $("$tool" get -- --no-copy 1) == foreground ]] || fail 'mixed history'
[[ $(cat "$clip") == foreground ]] || fail 'background save changed clipboard'
"$tool" cp background
cmp original "$clip"
reject1 get background 1
"$tool" set literal --no-copy
[[ $(cat "$clip") == --no-copy ]] || fail 'literal --no-copy text'
print 'PASS  background saves, clipboard preservation, deferred copy and literal options'

"$tool" set "$key" <original
cmp original "$clip"
[[ $(stat -f %Lp "$store/$(keyfile "$key")") == 600 && $(stat -f %Lp "$store") == 700 ]] || fail permissions
"$tool" set "$key" 'second'
"$tool" get "$key" 1 | cmp original -
[[ $(cat "$clip") == second ]] || fail 'get changed clipboard'
"$tool" cp "$key" 1
cmp original "$clip"
reject1 cp "$key" 2
cmp original "$clip"
[[ $("$tool" get "$key") == second ]] || fail 'cp added history'
"$tool" history "$key" > history
[[ $(wc -l <history) -eq 2 ]] || fail history
grep -Fq '\x1b' history || fail 'control escaping'
grep -Fq '\r\n' history || fail 'multiline preview'
"$tool" set -- --help literal
[[ $("$tool" get -- --help) == literal ]] || fail 'literal option'
"$tool" set -- -h short-flag
[[ $("$tool" get -- -h) == short-flag ]] || fail 'literal short option'
"$tool" set "メモ📎'?" 'abc'
[[ $("$tool" get "メモ📎'?") == abc ]] || fail 'key binding'

COPY_FAIL=1 reject1 set retry recoverable
[[ $("$tool" get retry) == recoverable && $(cat "$clip") == abc ]] || fail 'failed publication'
COPY_FAIL=1 reject1 cp retry
[[ $(cat "$clip") == abc ]] || fail 'failed re-copy'
"$tool" cp retry
[[ $(cat "$clip") == recoverable ]] || fail retry
# Simulate a blocked write. Existing data and clipboard must survive.
mkdir "$store/.pending"
reject1 set retry unwanted
[[ $(cat "$clip") == recoverable && $("$tool" get retry) == recoverable ]] || fail 'failed insert'
rmdir "$store/.pending"

# Simulate a crash between archiving the previous file and publishing its replacement.
name=$(keyfile retry)
ln "$store/$name" "$store/history/$name.1"
printf incomplete > "$store/.pending"
[[ $("$tool" get retry) == recoverable ]] || fail 'partial file published'
[[ ! -e "$store/.pending" ]] || fail 'stale write survived read'
"$tool" set retry resumed
[[ $("$tool" get retry 1) == recoverable && $("$tool" get retry) == resumed ]] || fail 'interrupted write'
[[ ! -e "$store/.pending" ]] || fail 'unrecovered staging file'

# Corrupt headers and corrupt ttl files must be rejected.
corrupt_key='corrupt-test'
corrupt_file="$store/$(keyfile "$corrupt_key")"
printf ' 1 %s\nval' "$corrupt_key" > "$corrupt_file"
reject1 get "$corrupt_key"
printf '+1 %s\nval' "$corrupt_key" > "$corrupt_file"
reject1 get "$corrupt_key"
printf '1 %s\0extra\nval' "$corrupt_key" > "$corrupt_file"
reject1 get "$corrupt_key"
rm -f "$corrupt_file"

printf '000000000000000000000000000001\nextra' > "$store/ttl"
reject1 ttl
printf '60000' > "$store/ttl"
reject1 ttl
printf 'abc\n' > "$store/ttl"
reject1 ttl
rm -f "$store/ttl"

# Bad store permissions must be rejected.
chmod 755 "$store"
reject1 ls
chmod 700 "$store"

# Symlink store path must be rejected.
symhome="$HOME/symlink-home"
mkdir -p "$symhome/.local/share" "$symhome/real-store"
chmod 700 "$symhome/real-store"
ln -s "$symhome/real-store" "$symhome/.local/share/ezclip"
HOME="$symhome" reject1 set k v

for id in 'Key' 'key' '../outside' 'a/b' 'two words' $'e\u0301' 'é'; do
    "$tool" set "$id" "value $id"
done
for id in 'Key' 'key' '../outside' 'a/b' 'two words' $'e\u0301' 'é'; do
    [[ $("$tool" get "$id") == "value $id" ]] || fail 'key collision'
done
[[ ! -e "$store/../outside" ]] || fail 'key escaped store'
for i in {12..35}; do
    pad=$(printf '%*s' "$i" '')
    "$tool" set boundary "${pad}📎あ"
    [[ $("$tool" get boundary) == "${pad}📎あ" ]] || fail 'valid split UTF-8'
    printf '%s\xf4\x90\x80\x80' "$pad" | reject2 set boundary
    printf '%s\xed\xa0\x80' "$pad" | reject2 set boundary
    printf '%s\xe3\x81' "$pad" | reject2 set boundary
done
print "PASS  safe key paths, interrupted writes, corrupt store rejection, UTF-8 across SIMD boundaries"

awk 'BEGIN {for(i=0;i<65536;i++) print "長いメッセージ📎 line " i}' > long
"$tool" set big <long
"$tool" get big | cmp long -
cmp long "$clip"
typeset -a jobs_to_check
for i in {1..24}; do
    COPY_SLOW=1 "$tool" set concurrent "value-$i" &
    jobs_to_check+=($!)
done
for pid in $jobs_to_check; do wait "$pid"; done
"$tool" get concurrent | cmp "$clip" -
"$tool" ls > list
[[ $(head -1 list | cut -f1,2) == $'concurrent\t24' ]] || fail 'concurrent list'
for i in {0..23}; do "$tool" get concurrent "$i"; echo; done | sort > actual
for i in {1..24}; do echo "value-$i"; done | sort > expected
cmp actual expected
print "PASS  UTF-8, exact bytes, versions, invalid input, permissions, errors, large text, 24 writers"

"$tool" history concurrent 3 > top3
"$tool" history concurrent > all
head -3 all | cmp - top3
[[ $(wc -l <top3) -eq 3 ]] || fail 'history limit'
# A bounded request never needs to open older versions.
name=$(keyfile concurrent)
mv "$store/history/$name.21" ignored-version
printf 'invalid archive' > "$store/history/$name.21"
"$tool" history concurrent 3 | cmp top3 -
reject1 history concurrent 4 >/dev/null
mv ignored-version "$store/history/$name.21"
for unit in "🎨" $'\033' "a" "日"; do
    repeated=""
    for i in {1..72}; do repeated+="$unit"; done
    "$tool" set preview "${repeated}tail"
    "$tool" history preview 1 > line
    if [[ $unit == $'\033' ]]; then
        [[ $(grep -Fo '\x1b' line | wc -l) -eq 72 ]] || fail 'control character expansion'
    else
        [[ $(cut -f3 line) == "'$repeated'" ]] || fail 'preview boundary'
    fi
done
print "PASS  bounded history, preview boundaries and escaping"

# Header ending at/beyond a 512-byte read and a preview spanning the boundary.
for n in 440 508 509 510 1021 2049; do
    key=$(printf '%0*d' "$n" 1)
    "$tool" set "$key" "$repeated"
    [[ $("$tool" get "$key") == "$repeated" ]] || fail 'long key payload'
    [[ $("$tool" history "$key" 1 | cut -f3) == "'$repeated'" ]] || fail 'long key preview'
done
print 'PASS  long keys and split reads'

# Isolate short TTLs and removal from the other tests.
export HOME="$HOME/retention"
mkdir -p "$HOME/projects/ezclip" "$HOME/.local/bin"
cd "$HOME"
cp "$tool" projects/ezclip/ezclip
ln -s "$HOME/projects/ezclip/ezclip" .local/bin/ezclip
tool=$HOME/.local/bin/ezclip
store=$HOME/.local/share/ezclip
clip=$store/test.clip
[[ $("$tool" ttl) == 2592000000 && ! -e $store ]] || fail 'read default ttl'
for value in 0 -1 +1 1ms 1.5 '' 9223372036854775808; do reject2 ttl "$value"; done
reject2 purge
reject2 purge wrong
reject2 purge -- --yes
reject2 uninstall
reject2 uninstall wrong
reject2 rm
reject2 rm k unexpected
[[ ! -e $store ]] || fail 'invalid arguments created store'
"$tool" set saved keep
for i in {1..32}; do "$tool" set cap "entry$i"; done
name=$(keyfile cap)
[[ ! -e $store/history/$name.2 && -f $store/history/$name.3 ]] || fail 'limit on disk'
[[ $("$tool" get cap 29) == entry3 ]] || fail 'oldest retained version'
reject1 get cap 30
[[ $("$tool" history cap | wc -l) -eq 30 ]] || fail 'limit history'
"$tool" ls | grep -q $'^cap\t30\t' || fail 'limit count'
"$tool" rm cap
reject1 get cap
reject1 rm cap
[[ -z $("$tool" history cap) && ! -e $store/$name && ! -e $store/history/$name.32 ]] || fail 'delete current'
[[ -z $(find "$store/history" -name "$name.*") ]] || fail 'delete archives'
[[ $("$tool" get saved) == keep && $(cat "$clip") == entry32 ]] || fail 'delete isolation'
print 'PASS  30-version cap, rm and clipboard preservation'

"$tool" set --no-copy retry old
"$tool" set --no-copy retry latest
chmod 500 "$store/history"
{ reject1 rm retry } always { chmod 700 "$store/history" }
[[ $("$tool" get retry) == latest && $("$tool" get retry 1) == old ]] || fail 'failed rm hid key'
"$tool" rm retry
"$tool" set --no-copy retry fresh
reject1 get retry 1

# An interrupted v0.1.0 removal could leave archives without a head.
"$tool" set --no-copy retry newer
unlink "$store/$(keyfile retry)"
"$tool" rm retry
reject1 rm retry
"$tool" set --no-copy retry clean
reject1 get retry 1
"$tool" rm retry
[[ $("$tool" get saved) == keep && $(cat "$clip") == entry32 ]] || fail 'rm retry isolation'
print 'PASS  failed rm, retry, archive-only removal and key reuse'

"$tool" set mixed earlier
"$tool" set mixed recent
name=$(keyfile mixed)
touch -t 200001010000 "$store/history/$name.1" "$store/$(keyfile saved)"
mkdir "$store/.pending"
reject1 ttl 1
[[ -f $store/$name && ! -e $store/ttl ]] || fail 'failed ttl update removed fresh data'
rmdir "$store/.pending"
[[ $("$tool" ttl 600000) == 600000 && $("$tool" ttl) == 600000 ]] || fail 'ttl persistence'
[[ ! -e $store/history/$name.1 && ! -e $store/$(keyfile saved) ]] || fail 'physical expiry'
[[ $("$tool" history mixed | wc -l) -eq 1 && $("$tool" get mixed) == recent ]] || fail 'partial expiry'
reject1 cp mixed 1
[[ $(cat "$clip") == recent ]] || fail 'expired copy changed clipboard'
"$tool" set mixed next
[[ $("$tool" get mixed 1) == recent && $("$tool" ls | cut -f2) == 2 ]] || fail 'save after expiry'
"$tool" ttl 50 >/dev/null
"$tool" set temp one
"$tool" set other two
sleep 0.12
reject1 get temp
[[ ! -e $store/$(keyfile other) && -z $("$tool" ls) && $(cat "$clip") == two ]] || fail 'global ms expiry'
"$tool" set temp three
sleep 0.12
"$tool" ttl 2592000000 >/dev/null
reject1 get temp
print 'PASS  global TTL, partial history expiry, milliseconds, extension and write failure'

"$tool" set a first
"$tool" set a second
touch "$store/.pending" projects/ezclip/source.c
mv "$clip" clipboard
mv "$store/history" outside
ln -s "$HOME/outside" "$store/history"
reject1 uninstall --yes
[[ -e $store/$(keyfile a) && -e outside/$(keyfile a).1 ]] || fail 'followed history link'
unlink "$store/history"
mv outside "$store/history"
"$tool" uninstall --yes
[[ ! -L $tool && -x projects/ezclip/ezclip && ! -e $store && -e projects/ezclip/source.c ]] || fail uninstall
print 'PASS  isolated uninstall, source preservation and symlink refusal'
