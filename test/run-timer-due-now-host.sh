#!/bin/sh
# Usage: test/run-timer-due-now-host.sh [source-root]
# Run on a Linux host. convert_to_itimerspec() is cut out of src/linux/timer.c and its result arms a real timerfd.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
src=$(cd "${1:-$here/..}" && pwd)/src
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

awk '/^static void convert_to_itimerspec\(/ { on = 1 } on { print } on && /^}/ { exit }' \
    "$src/linux/timer.c" > "$work/timer.inc"

${CC:-cc} -std=gnu11 ${CFLAGS:--O2 -g} -Wall -Werror -I"$work" "$here/timer-due-now-host.c" -o "$work/test"
"$work/test"
