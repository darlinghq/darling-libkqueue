/*
 * Copyright (C) 2026 Lubos Dolezel
 *
 * Compile as a macOS guest executable and run on Darwin or Darling.
 * Uses Mach message vector packing from Apple's published mach/message.h.
 */

#include <dlfcn.h>
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <unistd.h>

struct qos_event {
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

struct message_vector {
    mach_vm_address_t data;
    mach_vm_address_t receive_address;
    mach_msg_size_t send_size;
    mach_msg_size_t receive_size;
};

struct auxiliary_message {
    uint32_t size;
    uint32_t reserved;
    char payload[32];
};

typedef mach_msg_return_t (*send_msg2_fn)(void *, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
typedef int (*kevent_qos_fn)(int, const struct qos_event *, int, struct qos_event *, int, void *, size_t *, unsigned int);

enum { immediate = 1, stack_data = 8 };

static void expect(int condition, const char *description)
{
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", description);
        exit(1);
    }
}

static uint64_t message_word(uint32_t low, uint32_t high)
{
    return low | ((uint64_t)high << 32);
}

static int wait_for_event(kevent_qos_fn kevent_qos, int queue, struct qos_event *result,
    void *buffer, size_t *available, unsigned int flags)
{
    /* A Darwin-compatible backend can publish channel readiness asynchronously. */
    for (unsigned int attempt = 0; attempt < 100; ++attempt) {
        int count = kevent_qos(queue, NULL, 0, result, 1, buffer, available, flags | immediate);
        if (count != 0) {
            return count;
        }
        usleep(10000);
    }
    return 0;
}

static void check_delivery(kevent_qos_fn kevent_qos, send_msg2_fn send_msg2, mach_port_t port,
    int descending, int has_auxiliary)
{
    fprintf(stderr, "Testing %s receive %s auxiliary data\n",
        descending ? "descending" : "explicit", has_auxiliary ? "with" : "without");
    unsigned char output[256];
    const uint64_t vector_send = (UINT64_C(1) << 32) | (UINT64_C(1) << 34) | MACH_SEND_MSG | MACH_SEND_TIMEOUT;
    int queue = kqueue();
    expect(queue >= 0, "create a kqueue");
    memset(output, 0xab, sizeof(output));

    struct qos_event change = {
        .ident = port,
        .filter = EVFILT_MACHPORT,
        .flags = EV_ADD | EV_ENABLE,
        .fflags = MACH_RCV_MSG | MACH_RCV_LARGE | MACH_RCV_LARGE_IDENTITY,
        .ext = { (uintptr_t)output, 40 },
    };
    expect(kevent_qos(queue, &change, 1, NULL, 0, NULL, NULL, 0) == 0, "register a Mach port");

    mach_msg_header_t header = {
        .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0),
        .msgh_size = sizeof(header),
        .msgh_remote_port = port,
        .msgh_id = 1234,
    };
    struct auxiliary_message sent = {
        .size = sizeof(sent),
        .payload = "Darling auxiliary message",
    };
    struct message_vector vectors[] = {
        { .data = (uintptr_t)&header, .send_size = sizeof(header) },
        { .data = (uintptr_t)&sent, .send_size = sizeof(sent) },
    };
    expect(send_msg2(vectors, vector_send, message_word(header.msgh_bits, has_auxiliary ? 2 : 1),
        message_word(port, 0), message_word(0, header.msgh_id), 0, 0, 100) == MACH_MSG_SUCCESS,
        "queue the Mach message");

    struct qos_event result = {0};
    if (has_auxiliary) {
        expect(wait_for_event(kevent_qos, queue, &result, NULL, NULL, 0) == 1, "read the size-only event");
        expect(result.fflags == MACH_RCV_TOO_LARGE && result.ext[1] == sizeof(header) &&
            result.ext[3] == sizeof(sent) && result.data == port, "report both required sizes and the receive port");
        for (size_t i = 0; i < sizeof(output); ++i) {
            expect(output[i] == 0xab, "preserve the short receive buffer");
        }
    }

    change.ext[0] = descending ? 0 : (uintptr_t)output;
    change.ext[1] = descending ? 0 : sizeof(output);
    expect(kevent_qos(queue, &change, 1, NULL, 0, NULL, NULL, 0) == 0, "update the receive buffer");
    size_t available = sizeof(output);
    expect(wait_for_event(kevent_qos, queue, &result, descending ? output : NULL,
        descending ? &available : NULL, descending ? stack_data : 0) == 1, "receive the queued message");
    expect(result.fflags == MACH_MSG_SUCCESS, "deliver the message");
    expect(result.ext[1] == sizeof(header) + sizeof(mach_msg_trailer_t), "report the message and trailer size");
    expect(result.ext[3] == (has_auxiliary ? sizeof(sent) : 0), "report the auxiliary size");

    const size_t total = result.ext[1] + result.ext[3];
    unsigned char *start = descending ? output + sizeof(output) - total : output;
    expect(result.ext[0] == (uintptr_t)start, "place the message in the receive buffer");
    expect(!descending || available == sizeof(output) - total, "account for every descending receive byte");

    mach_msg_header_t received;
    memcpy(&received, start, sizeof(received));
    expect(received.msgh_id == header.msgh_id, "retain the original Mach message");
    if (has_auxiliary) {
        struct auxiliary_message got;
        memcpy(&got, start + result.ext[1], sizeof(got));
        expect(got.size == sizeof(sent) && got.reserved == 0 &&
            memcmp(got.payload, sent.payload, sizeof(got.payload)) == 0, "copy auxiliary data after the trailer");
    }
    close(queue);
}

int main(void)
{
    kevent_qos_fn kevent_qos = dlsym(RTLD_DEFAULT, "kevent_qos");
    if (kevent_qos == NULL) {
        kevent_qos = dlsym(RTLD_DEFAULT, "__kevent_qos");
    }
    send_msg2_fn send_msg2 = dlsym(RTLD_DEFAULT, "mach_msg2_internal");
    expect(kevent_qos && send_msg2, "resolve kevent_qos and mach_msg2_internal");

    mach_port_t port = MACH_PORT_NULL;
    expect(mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port) == KERN_SUCCESS, "allocate a receive port");
    expect(mach_port_insert_right(mach_task_self(), port, port, MACH_MSG_TYPE_MAKE_SEND) == KERN_SUCCESS, "make a send right");
    check_delivery(kevent_qos, send_msg2, port, 0, 1);
    check_delivery(kevent_qos, send_msg2, port, 1, 1);
    check_delivery(kevent_qos, send_msg2, port, 1, 0);
    puts("PASS linear Mach auxiliary events");
}
