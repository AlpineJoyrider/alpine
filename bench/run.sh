#!/usr/bin/env bash
# Builds every benchmark with Alpine at -O0 to -O3, and with a C compiler at -O0, -O1
# and -O2 when one is found, runs each build, checks that they all print the same output, and
# prints a Markdown table of the best run time of each.
#
# usage: bench/run.sh <path to the alpine executable> [C compiler] [runs per build]
# Linux x86-64 only. Exits with 1 when a build fails or the outputs differ.

set -euo pipefail

alpine=$(realpath "$1")
cc=${2:-$(command -v cc || command -v gcc || command -v clang || true)}
runs=${3:-3}
here=$(cd "$(dirname "$0")" && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

alpine_levels=(O0 O1 O2 O3)
c_levels=(O0 O1 O2)
benchmarks=(fib collatz sieve matmul particles arrays)

"$alpine" build "$here/support.hil" --emit=obj -O1 -o "$work/support.o"

# Prints the best wall time of the command over $runs runs, in seconds, and saves its output.
best_time() {
    local output=$1
    shift
    local best=""
    for _ in $(seq "$runs"); do
        local start end
        start=$(date +%s%N)
        "$@" >"$output"
        end=$(date +%s%N)
        local ms=$(((end - start) / 1000000))
        if [[ -z $best || $ms -lt $best ]]; then
            best=$ms
        fi
    done
    printf '%d.%02d' $((best / 1000)) $((best % 1000 / 10))
}

header="| benchmark |"
rule="|---|"
for level in "${alpine_levels[@]}"; do
    header+=" alpine -$level |"
    rule+="---:|"
done
if [[ -n $cc ]]; then
    for level in "${c_levels[@]}"; do
        header+=" $(basename "$cc") -$level |"
        rule+="---:|"
    done
fi
echo "$header"
echo "$rule"

status=0
for name in "${benchmarks[@]}"; do
    row="| $name |"
    expected=""
    builds=()
    for level in "${alpine_levels[@]}"; do
        exe="$work/$name-alpine-$level"
        "$alpine" build "$here/$name.hil" "$work/support.o" -"$level" -o "$exe"
        builds+=("$exe")
    done
    if [[ -n $cc ]]; then
        for level in "${c_levels[@]}"; do
            exe="$work/$name-cc-$level"
            "$cc" -"$level" -I"$here/c" "$here/c/$name.c" -o "$exe"
            builds+=("$exe")
        done
    fi
    for exe in "${builds[@]}"; do
        time=$(best_time "$exe.out" "$exe")
        if [[ -z $expected ]]; then
            expected=$(cat "$exe.out")
        elif [[ $(cat "$exe.out") != "$expected" ]]; then
            echo "error: $(basename "$exe") printed '$(cat "$exe.out")', expected '$expected'" >&2
            status=1
            time="**wrong**"
        fi
        row+=" $time |"
    done
    echo "$row"
done
echo
echo "Best of $runs runs, in seconds."
exit $status
