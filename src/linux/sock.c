/*
 * Copyright (C) 2026 Lubos Dolezel
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

/*
 * EVFILT_SOCK: changes in a socket's connection state (Darwin's <sys/event.h>,
 * xnu's filt_sockev). The filter reports the NOTE_* conditions the knote asked
 * for in fflags; data is SOCKEV_CONNECTED or SOCKEV_DISCONNECTED.
 *
 * The conditions NOTE_CONNECTED, NOTE_DISCONNECTED, NOTE_READCLOSED and
 * NOTE_WRITECLOSED are states: each is delivered once while it holds, as by
 * xnu, and the others whenever they happen. The state is read from the host:
 * the TCP state for a TCP socket, otherwise whether the socket has a peer and
 * which of its directions epoll reports as shut down. The socket's pending
 * error is not read (that would clear it): an error is reported as EV_EOF
 * with NOTE_CONNRESET, and the program asks for the error with SO_ERROR.
 * Not reported: NOTE_TIMEOUT, NOTE_NOSRCADDR, NOTE_IFDENIED, NOTE_KEEPALIVE,
 * NOTE_ADAPTIVE_*, NOTE_SUSPEND, NOTE_CONNINFO_UPDATED and NOTE_NOTIFY_ACK;
 * the host has no equivalents. NOTE_RESUME (the output queue is not
 * suspended) holds always.
 *
 * Test: darling/tests/kevent-sock.c in darling-xnu.
 */

#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <darling/emulation/linux_premigration/ext/for-libkqueue.h>

#include "private.h"

/* Shared with EVFILT_WRITE (write.c): the registration is the duplicated
 * descriptor in the filter's epoll set. */
int evfilt_socket_knote_delete(struct filter *, struct knote *);
int evfilt_socket_knote_enable(struct filter *, struct knote *);
int evfilt_socket_knote_disable(struct filter *, struct knote *);

#define SOCK_LEVEL_TRIGGERED (NOTE_READCLOSED | NOTE_WRITECLOSED | NOTE_SUSPEND | NOTE_RESUME | \
    NOTE_CONNECTED | NOTE_DISCONNECTED)
#define SOCKEV_CONNECTED 0x1
#define SOCKEV_DISCONNECTED 0x2

/* TCP states as Linux numbers them (include/net/tcp_states.h). */
enum {
    LINUX_TCP_ESTABLISHED = 1, LINUX_TCP_SYN_SENT, LINUX_TCP_SYN_RECV, LINUX_TCP_FIN_WAIT1,
    LINUX_TCP_FIN_WAIT2, LINUX_TCP_TIME_WAIT, LINUX_TCP_CLOSE, LINUX_TCP_CLOSE_WAIT,
    LINUX_TCP_LAST_ACK, LINUX_TCP_LISTEN, LINUX_TCP_CLOSING,
};

/* The conditions that hold for the socket, given the epoll events it has. */
static uint32_t
sock_conditions(struct knote *kn, uint32_t events)
{
    uint32_t conditions = NOTE_RESUME;
    int state = _tcp_state_4libkqueue(kn->kev.ident);

    if (state >= 0) {
        switch (state) {
        case LINUX_TCP_ESTABLISHED:
        case LINUX_TCP_CLOSE_WAIT:
        case LINUX_TCP_FIN_WAIT1:
        case LINUX_TCP_FIN_WAIT2:
        case LINUX_TCP_CLOSING:
        case LINUX_TCP_LAST_ACK:
            kn->kn_sock_was_connected = 1;
            conditions |= NOTE_CONNECTED;
            break;
        }
        switch (state) {
        case LINUX_TCP_CLOSE_WAIT:
        case LINUX_TCP_LAST_ACK:
        case LINUX_TCP_CLOSING:
            conditions |= NOTE_READCLOSED;
            break;
        case LINUX_TCP_FIN_WAIT1:
        case LINUX_TCP_FIN_WAIT2:
            conditions |= NOTE_WRITECLOSED;
            break;
        case LINUX_TCP_TIME_WAIT:
            conditions |= NOTE_READCLOSED | NOTE_WRITECLOSED | NOTE_DISCONNECTED;
            break;
        case LINUX_TCP_CLOSE:
            /* A socket that was never connected is in this state too; it is
             * disconnected only once a connection ended or failed. */
            if (kn->kn_sock_was_connected || (events & EPOLLERR))
                conditions |= NOTE_READCLOSED | NOTE_WRITECLOSED | NOTE_DISCONNECTED;
            break;
        }
        if (state == LINUX_TCP_CLOSING || state == LINUX_TCP_LAST_ACK)
            conditions |= NOTE_WRITECLOSED;
    } else {
        struct sockaddr_storage peer;
        socklen_t length = sizeof(peer);
        if (getpeername(kn->kev.ident, (struct sockaddr *) &peer, &length) == 0) {
            kn->kn_sock_was_connected = 1;
            conditions |= NOTE_CONNECTED;
        }
        if (events & EPOLLRDHUP)
            conditions |= NOTE_READCLOSED;
        if ((events & EPOLLHUP) && kn->kn_sock_was_connected)
            conditions |= NOTE_READCLOSED | NOTE_WRITECLOSED | NOTE_DISCONNECTED;
    }
    if (events & EPOLLRDHUP)
        conditions |= NOTE_READCLOSED;
    if (events & EPOLLERR)
        conditions |= NOTE_CONNRESET;
    return conditions;
}

int
evfilt_sock_copyout(struct kevent64_s *dst, struct knote *src, void *ptr)
{
    struct epoll_event * const ev = (struct epoll_event *) ptr;
    uint32_t wanted = src->kev.fflags;
    uint32_t conditions = sock_conditions(src, ev->events) & wanted;
    uint32_t repeated = conditions & SOCK_LEVEL_TRIGGERED & src->kn_sock_delivered;

    kevent_int_to_64(&src->kev, dst);
    if ((conditions & ~repeated) == 0) {
        dst->filter = EVFILT_DROP;
        return (0);
    }
    src->kn_sock_delivered |= conditions & SOCK_LEVEL_TRIGGERED;

    dst->fflags = conditions;
    if (ev->events & EPOLLERR) {
        dst->flags |= EV_EOF;
        dst->data = 0;
    } else if (conditions & NOTE_CONNECTED) {
        dst->data = SOCKEV_CONNECTED;
    } else if (conditions & NOTE_DISCONNECTED) {
        dst->data = SOCKEV_DISCONNECTED;
    } else {
        dst->data = 0;
    }
    return (0);
}

static void
sock_epoll_events(struct knote *kn)
{
    /* Edge-triggered: the conditions are re-read on every change, and the
     * ones that hold are delivered once. No EPOLLONESHOT: an event that
     * brings nothing new is dropped, and the registration must stay armed;
     * EV_DISPATCH and EV_ONESHOT are carried out by the common code. */
    kn->data.events = EPOLLOUT | EPOLLRDHUP | EPOLLET;
}

int
evfilt_sock_knote_create(struct filter *filt, struct knote *kn)
{
    struct epoll_event ev;

    if (linux_get_descriptor_type(kn) < 0)
        return (-1);
    if (!(kn->kn_flags & KNFL_SOCKET)) {
        errno = EBADF;
        return (-1);
    }

    kn->kn_sock_delivered = 0;
    kn->kn_sock_was_connected = 0;
    sock_epoll_events(kn);
    kn->kn_epollfd = filter_epfd(filt);
    kn->kdata.kn_dupfd = kq_internal_fd(_dup_4libkqueue(kn->kev.ident));
    if (kn->kdata.kn_dupfd < 0)
        return (-1);

    memset(&ev, 0, sizeof(ev));
    ev.events = kn->data.events;
    ev.data.ptr = kn;
    if (epoll_ctl(kn->kn_epollfd, EPOLL_CTL_ADD, kn->kdata.kn_dupfd, &ev) < 0) {
        dbg_printf("epoll_ctl(2): %s", strerror(errno));
        (void) __close_for_kqueue(kn->kdata.kn_dupfd);
        kn->kdata.kn_dupfd = -1;
        return (-1);
    }
    return (0);
}

int
evfilt_sock_knote_modify(struct filter *filt, struct knote *kn,
        const struct kevent64_s *kev)
{
    struct epoll_event ev;

    /* As xnu does when the interest changes: conditions no longer asked
     * for may be delivered again once they are asked for again. */
    kn->kn_sock_delivered &= kev->fflags;
    kn->kev.fflags = kev->fflags;
    sock_epoll_events(kn);
    if (kn->kev.flags & EV_DISABLE)
        return (0);

    memset(&ev, 0, sizeof(ev));
    ev.events = kn->data.events;
    ev.data.ptr = kn;
    /* MOD re-arms the edge, so the conditions that hold are looked at again. */
    if (epoll_ctl(kn->kn_epollfd, EPOLL_CTL_MOD, kn->kdata.kn_dupfd, &ev) < 0) {
        dbg_printf("epoll_ctl(2): %s", strerror(errno));
        return (-1);
    }
    return (0);
}

const struct filter evfilt_sock = {
    EVFILT_SOCK,
    NULL,
    NULL,
    evfilt_sock_copyout,
    evfilt_sock_knote_create,
    evfilt_sock_knote_modify,
    evfilt_socket_knote_delete,
    evfilt_socket_knote_enable,
    evfilt_socket_knote_disable,
};
