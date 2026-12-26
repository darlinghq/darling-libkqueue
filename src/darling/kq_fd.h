/*
 * The descriptors that libkqueue creates to back a kqueue (the eventfds, timerfds, signalfds and inotify descriptors
 * of the filters and the knotes) are not descriptors a macOS program has: they do not exist there. They are kept in
 * Darling's internal descriptor range, above the numbers a program counts on open() and pipe() to hand out, with
 * close-on-exec. The kqueue descriptor that kqueue() returns stays an ordinary lowest-numbered one.
 */
#ifndef KQ_FD_H
#define KQ_FD_H

#include <darling/emulation/linux_premigration/ext/for-libkqueue.h>

/* Moves `fd` into the internal range (see darling_internal_fd); a negative `fd` is returned as it is, and a
 * descriptor that cannot be moved stays where it is. x86Sim: through libsystem_kernel's export, so that
 * libkqueue_sim.dylib links too. */
static inline int
kq_internal_fd(int fd)
{
    return (_internal_fd_4libkqueue(fd));
}

#endif
