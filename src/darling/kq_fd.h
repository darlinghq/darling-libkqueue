/*
 * The descriptors that libkqueue creates to back a kqueue (the eventfds, timerfds, signalfds and inotify descriptors
 * of the filters and the knotes) are not descriptors a macOS program has: they do not exist there. They are kept in
 * Darling's internal descriptor range, above the numbers a program counts on open() and pipe() to hand out, with
 * close-on-exec. The kqueue descriptor that kqueue() returns stays an ordinary lowest-numbered one.
 */
#ifndef KQ_FD_H
#define KQ_FD_H

#define KQ_INTERNAL_FD_BASE 1000

/* Moves `fd` into the internal range and returns the new number; a negative `fd` is returned as it is, and a
 * descriptor that cannot be moved (the process limit does not reach the range) stays where it is. */
static inline int
kq_internal_fd(int fd)
{
    int high;

    if (fd < 0)
        return (fd);
    high = fcntl(fd, F_DUPFD_CLOEXEC, KQ_INTERNAL_FD_BASE);
    if (high < 0)
        return (fd);
    (void) __close_for_kqueue(fd);
    return (high);
}

#endif
