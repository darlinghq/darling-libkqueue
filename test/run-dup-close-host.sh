#!/bin/sh
# Usage: test/run-dup-close-host.sh [source-root]
# Run on a Linux host. linux_kqueue_init(), the number handling of kqueue_close() and kqueue_dup() and the
# deletion of read, write, user and fs knotes, the destruction of the vnode filter and the creation of read, write,
# fs and proc knotes are cut out of the sources and built against stand-ins; pass another checkout to run the same fixture there.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
src=$(cd "${1:-$here/..}" && pwd)/src
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

# kqueue_close()
awk '/^kqueue_close\(int kqfd\)$/ { print "int"; on = 1 } on { print } on && /^}/ { exit }' \
    "$src/common/kqueue.c" > "$work/close.inc"

# prints the function $2 of the file $1, with the return type $3
cut_function() {
    awk -v f="^(void )?$2\\\\(" -v type="$3" '
        $0 ~ f { print type; on = 1; sub(/^void /, "") } on { print } on && /^}/ { exit }' "$1"
}
{
    cut_function "$src/common/kqueue.c" kqueue_dup void
    cut_function "$src/common/kqueue.c" kqueue_delref void
    cut_function "$src/common/kqueue.c" 'static void kqueue_atfork_number_cb' ''
    # a source tree without it leaves the numbers to the child
    grep -q kqueue_atfork_number_cb "$src/common/kqueue.c" ||
        echo 'static void kqueue_atfork_number_cb(int fd, void *kq, void *p) {}'
} > "$work/dup.inc"
cut_function "$src/linux/platform.c" linux_kqueue_init 'static int' > "$work/init.inc"
{
    cut_function "$src/linux/read.c" evfilt_read_knote_delete int
    cut_function "$src/linux/write.c" evfilt_socket_knote_delete int
    cut_function "$src/linux/vnode.c" close_instance 'static void'
    cut_function "$src/linux/vnode.c" evfilt_vnode_destroy 'static void'
    cut_function "$src/linux/user.c" linux_evfilt_user_knote_delete int
    cut_function "$src/linux/read.c" evfilt_read_knote_create int
    cut_function "$src/linux/write.c" evfilt_socket_knote_create int
    cut_function "$src/linux/fs.c" evfilt_fs_knote_delete int
    cut_function "$src/linux/fs.c" evfilt_fs_knote_create int
    grep '^#define NOTE_PASSINGFD ' "$src/linux/proc.c"
    cut_function "$src/linux/proc.c" evfilt_proc_knote_create int
} > "$work/delete.inc"
sed '/^#include/d' "$src/common/map.c" > "$work/map.inc"

${CC:-cc} -std=gnu11 ${CFLAGS:--O2 -g} -Wall -Werror -Wno-unused-function -Wno-misleading-indentation -DDARLING=1 -I"$work" -I"$src/common" \
    "$here/dup-close-host.c" -o "$work/test" -pthread
"$work/test"
