#!/bin/sh
# Usage: test/run-proc-track-host.sh [source-root]
# Run on a Linux host. The proc filter's copyout, create, modify and delete and the registration code around them
# (kevent_copyin_one(), the knote tree) are cut out of the sources; darlingserver is played by a socket pair.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
src=$(cd "${1:-$here/..}" && pwd)/src
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

# prints the function $2 of the file $1, with the return type $3
cut_function() {
    awk -v f="^(void )?$2\\\\(" -v type="$3" '
        $0 ~ f { print type; on = 1; sub(/^void /, "") } on { print } on && /^}/ { exit }' "$1"
}
{
    cut_function "$src/common/knote.c" knote_udata_specific 'static int'
    cut_function "$src/common/knote.c" knote_cmp 'static int'
    echo 'RB_GENERATE(knt, knote, kn_entries, knote_cmp)'
    for f in knote_new:'struct knote *' knote_release:void knote_insert:void knote_delete:int knote_lookup:'struct knote *'; do
        cut_function "$src/common/knote.c" "${f%%:*}" "${f#*:}"
    done
    cut_function "$src/common/kevent.c" kevent_64_to_int void
    cut_function "$src/common/kevent.c" kevent_int_to_64 void
} > "$work/knote.inc"
{
    grep '^#define NOTE_PASSINGFD ' "$src/linux/proc.c"
    # a source tree without it never takes a notification in modify
    cut_function "$src/linux/proc.c" proc_watch 'static void'
    for f in copyout knote_create knote_modify knote_delete knote_enable knote_disable; do
        cut_function "$src/linux/proc.c" "evfilt_proc_$f" int
    done
    cut_function "$src/common/kevent.c" kevent_copyin_one_qos 'static int'
    cut_function "$src/common/kevent.c" kevent_copyin_one int
} > "$work/proc.inc"

${CC:-cc} -std=gnu11 ${CFLAGS:--O2 -g} -Wall -Werror -Wno-unused-function -Wno-misleading-indentation -DDARLING=1 -I"$work" -I"$src/common" \
    "$here/proc-track-host.c" -o "$work/test" -pthread
"$work/test"
