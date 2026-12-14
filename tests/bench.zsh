# Measure a new process per operation. The named pasteboard stays off the user's clipboard.
set -euo pipefail
export HOME=${1:?run this script through make}
shift
[[ $HOME == /* && -d $HOME ]] || exit 1
zmodload zsh/datetime
zmodload zsh/mathfunc
export LC_ALL=C
reader=$1:A
writer="$HOME/native"
cd "$HOME"
printf '%4096s' handoff > payload
for i in {1..30}; do "$writer" set bench < payload; done
"$reader" get bench | cmp - payload

measure() {
    local label=$1
    shift
    local -a timings
    local -F 6 start
    local i
    for i in {1..110}; do
        start=$EPOCHREALTIME
        "$@" < payload >/dev/null
        (( i <= 10 )) || timings+=($(( int((EPOCHREALTIME - start) * 1000000) )))
    done
    timings=(${(on)timings})
    printf '%-4s  median %6.2f ms   p95 %6.2f ms\n' "$label" \
        $(( (timings[50] + timings[51]) / 2000.0 )) $(( timings[95] / 1000.0 ))
}
printf '%s  macOS %s  %s bytes\n' "$(sysctl -n machdep.cpu.brand_string)" \
    "$(sw_vers -productVersion)" "$(stat -f %z "$reader")"
printf '%s  %s\n' "${CC:-clang}" "${CFLAGS:-default}"
print '4 KiB / 100 runs / fresh process / warm cache'
measure get "$reader" get bench
measure set "$writer" set bench
"$reader" get bench | cmp - payload
