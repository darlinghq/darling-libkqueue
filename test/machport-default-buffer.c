// Copyright (C) 2026 Lubos Dolezel
// Exercises the receive buffer supplied by Darling's Mach port kqueue filter.
#include <mach/mach.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/event.h>
#include <unistd.h>

enum { message_id = 43240, workqueue_data_size = 32 * 1024 };

static void check(const char *what, long actual, long expected)
{
    if (actual != expected) {
        fprintf(stderr, "%s got=%#lx expected=%#lx\n", what, actual, expected);
        exit(1);
    }
}

static void receive_message(size_t size, size_t supplied_size, mach_msg_return_t expected)
{
    const mach_msg_option_t trailer =
        MACH_RCV_TRAILER_ELEMENTS(MACH_RCV_TRAILER_AUDIT);
    const size_t capacity = size + sizeof(mach_msg_max_trailer_t);
    mach_msg_header_t *message = calloc(1, capacity);
    if (message == NULL) {
        perror("calloc");
        exit(1);
    }
    mach_port_t port;
    check("allocate receive right", mach_port_allocate(mach_task_self(),
        MACH_PORT_RIGHT_RECEIVE, &port), KERN_SUCCESS);
    check("insert send right", mach_port_insert_right(mach_task_self(),
        port, port, MACH_MSG_TYPE_MAKE_SEND), KERN_SUCCESS);
    message->msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
    message->msgh_remote_port = port;
    message->msgh_size = (mach_msg_size_t)size;
    message->msgh_id = message_id;
    ((unsigned char *)message)[size - 1] = 0x5a;
    check("send", mach_msg(message, MACH_SEND_MSG | MACH_SEND_TIMEOUT,
        (mach_msg_size_t)size, 0, MACH_PORT_NULL, 2000, MACH_PORT_NULL), MACH_MSG_SUCCESS);

    int kq = kqueue();
    if (kq < 0) {
        perror("kqueue");
        exit(1);
    }
    struct kevent64_s change, event;
    EV_SET64(&change, port, EVFILT_MACHPORT, EV_ADD | EV_DISPATCH,
        MACH_RCV_MSG | MACH_RCV_LARGE | MACH_RCV_LARGE_IDENTITY | trailer,
        0, 0, supplied_size ? (uintptr_t)message : 0, supplied_size);
    struct timespec timeout = { .tv_sec = 2 };
    check("kevent", kevent64(kq, &change, 1, &event, 1, 0, &timeout), 1);
    printf("message=%zu caller_buffer=%zu result=%#x event_size=%llu\n",
        size, supplied_size, event.fflags, (unsigned long long)event.ext[1]);
    check("kevent receive result", event.fflags, expected);

    mach_msg_header_t *received;
    if (expected == MACH_RCV_TOO_LARGE) {
        check("queued message size", event.ext[1], size);
        check("queued receive port", event.data, port);
        check("receive queued message", mach_msg(message, MACH_RCV_MSG | MACH_RCV_TIMEOUT | trailer,
            0, (mach_msg_size_t)capacity, port, 2000, MACH_PORT_NULL), MACH_MSG_SUCCESS);
        received = message;
    } else {
        check("message and audit trailer size", event.ext[1],
            size + sizeof(mach_msg_audit_trailer_t));
        received = (mach_msg_header_t *)(uintptr_t)event.ext[0];
    }
    check("received message ID", received->msgh_id, message_id);
    check("received message size", received->msgh_size, size);
    check("received payload", ((unsigned char *)received)[size - 1], 0x5a);
    close(kq);
    mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_RECEIVE, -1);
    mach_port_deallocate(mach_task_self(), port);
    free(message);
}

int main(void)
{
    receive_message(1024, 0, MACH_MSG_SUCCESS);
    receive_message(workqueue_data_size + 256, 0, MACH_RCV_TOO_LARGE);
    receive_message(1024, 512, MACH_RCV_TOO_LARGE);
    return 0;
}
