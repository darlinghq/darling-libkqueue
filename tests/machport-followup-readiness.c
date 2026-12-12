// Copyright (C) 2026 Lubos Dolezel
#include <dlfcn.h>
#include <mach/mach.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/event.h>
#include <unistd.h>

struct kevent_qos_s {
    uint64_t ident;
    int16_t filter;
    uint16_t flags;
    int32_t qos;
    uint64_t udata;
    uint32_t fflags;
    uint32_t xflags;
    int64_t data;
    uint64_t ext[4];
};

typedef int (*qos_syscall)(int, const struct kevent_qos_s *, int,
    struct kevent_qos_s *, int, void *, size_t *, unsigned int);

#ifndef KEVENT_FLAG_STACK_DATA
#define KEVENT_FLAG_STACK_DATA 0x008
#endif

static int receive_one(qos_syscall kevent_qos, int queue, mach_msg_id_t expected)
{
    struct kevent_qos_s event;
    unsigned char area[512];
    size_t available = sizeof(area);
    int count = kevent_qos(queue, NULL, 0, &event, 1, area, &available, KEVENT_FLAG_STACK_DATA);
    if (count != 1 || event.fflags || event.ext[1] > sizeof(area) ||
        event.ext[0] != (uintptr_t)area + sizeof(area) - event.ext[1])
        return 1;
    mach_msg_header_t header;
    memcpy(&header, (const void *)(uintptr_t)event.ext[0], sizeof(header));
    return header.msgh_id != expected;
}

static int verify(qos_syscall kevent_qos, bool dispatch)
{
    int queue = kqueue();
    mach_port_t port;
    if (queue < 0 ||
        mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port) ||
        mach_port_insert_right(mach_task_self(), port, port, MACH_MSG_TYPE_MAKE_SEND))
        return 2;

    struct kevent_qos_s change = {
        .ident = port, .filter = EVFILT_MACHPORT, .flags = EV_ADD | (dispatch ? EV_DISPATCH : 0),
        .fflags = MACH_RCV_MSG | MACH_RCV_LARGE,
    };
    if (kevent_qos(queue, &change, 1, NULL, 0, NULL, NULL, 0))
        return 3;
    for (mach_msg_id_t id = 1; id <= 2; id++) {
        mach_msg_header_t message = {
            .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0),
            .msgh_size = sizeof(message), .msgh_remote_port = port, .msgh_id = id
        };
        if (mach_msg(&message, MACH_SEND_MSG, sizeof(message), 0, MACH_PORT_NULL, 0, MACH_PORT_NULL))
            return 4;
    }

    struct pollfd fd = { .fd = queue, .events = POLLIN };
    if (poll(&fd, 1, 1000) != 1 || !(fd.revents & POLLIN) ||
        receive_one(kevent_qos, queue, 1))
        return 5;
    if (dispatch) {
        if (poll(&fd, 1, 0) != 0)
            return 6;
        change.flags = EV_ENABLE;
        if (kevent_qos(queue, &change, 1, NULL, 0, NULL, NULL, 0))
            return 7;
    }

    int ready = poll(&fd, 1, 1000);
    printf("dispatch=%d second readiness=%d revents=%#x\n", dispatch, ready, fd.revents);
    int status = 8;
    if (ready == 1 && (fd.revents & POLLIN) && !receive_one(kevent_qos, queue, 2)) {
        int drained = poll(&fd, 1, 0);
        printf("dispatch=%d drained readiness=%d\n", dispatch, drained);
        status = drained != 0;
    }
    close(queue);
    mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_RECEIVE, -1);
    mach_port_deallocate(mach_task_self(), port);
    return status;
}

int main(void)
{
    alarm(10);
    qos_syscall kevent_qos = (qos_syscall)dlsym(RTLD_DEFAULT, "kevent_qos");
    if (!kevent_qos)
        return 2;
    int level = verify(kevent_qos, false);
    int dispatch = verify(kevent_qos, true);
    return level || dispatch;
}
