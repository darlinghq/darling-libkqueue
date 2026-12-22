/*
 * Copyright (C) 2026 Lubos Dolezel
 *
 * EVFILT_VNODE registrations of one kqueue share one inotify instance. This
 * checks that more vnodes can be watched than a user may have inotify
 * instances, and that sharing the instance keeps the registrations apart.
 *
 * Build for the guest and run it there:
 *   clang -target x86_64-apple-macos11 -o vnode-shared vnode-shared.c
 */
#include <sys/event.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>

#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int failures;
static char dir[] = "/tmp/vnode-shared.XXXXXX";

static void
check(int ok, const char *what)
{
    printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static int
make_file(int i)
{
    char path[128];

    snprintf(path, sizeof(path), "%s/%d", dir, i);
    return open(path, O_RDWR | O_CREAT, 0600);
}

static void
remove_file(int i)
{
    char path[128];

    snprintf(path, sizeof(path), "%s/%d", dir, i);
    unlink(path);
}

static int
watch(int kq, int fd, int action, unsigned int fflags)
{
    struct kevent kev;

    EV_SET(&kev, fd, EVFILT_VNODE, action, fflags, 0, NULL);
    return kevent(kq, &kev, 1, NULL, 0, NULL);
}

/* The events pending now, at most max of them per call */
static int
poll_events(int kq, struct kevent *events, int max)
{
    struct timespec none = { 0, 0 };

    return kevent(kq, NULL, 0, events, max, &none);
}

static unsigned int
fflags_of(const struct kevent *events, int n, int fd)
{
    unsigned int fflags = 0;

    for (int i = 0; i < n; i++)
        if ((int) events[i].ident == fd)
            fflags |= events[i].fflags;
    return fflags;
}

/* More watched vnodes than the user may have inotify instances */
static void
test_many(int kq)
{
    int limit = 8192, count, registered = 0, n;
    int *fds;
    struct kevent events[8];
    FILE *f = fopen("/Volumes/SystemRoot/proc/sys/fs/inotify/max_user_instances", "r");

    if (f != NULL) {
        if (fscanf(f, "%d", &limit) != 1)
            limit = 8192;
        fclose(f);
    }
    if (limit > 16384) {
        printf("SKIP: max_user_instances is %d\n", limit);
        return;
    }
    count = limit + 16;
    fds = malloc(count * sizeof(*fds));
    for (int i = 0; i < count; i++) {
        fds[i] = make_file(i);
        if (fds[i] >= 0 && watch(kq, fds[i], EV_ADD | EV_CLEAR, NOTE_WRITE) == 0)
            registered++;
    }
    printf("registered %d of %d (max_user_instances %d)\n", registered, count, limit);
    check(registered == count, "watch more vnodes than there may be inotify instances");

    check(write(fds[0], "a", 1) == 1 && write(fds[count - 1], "a", 1) == 1, "write two files");
    n = poll_events(kq, events, 8);
    check(n == 2 && fflags_of(events, n, fds[0]) == NOTE_WRITE
              && fflags_of(events, n, fds[count - 1]) == NOTE_WRITE,
          "only the two written vnodes report NOTE_WRITE");

    for (int i = 0; i < count; i++) {
        close(fds[i]);
        remove_file(i);
    }
    free(fds);
}

static void
test_same_vnode(int kq)
{
    int a = make_file(0), b, n;
    char path[128];
    struct kevent events[8];

    snprintf(path, sizeof(path), "%s/0", dir);
    b = open(path, O_RDONLY);

    check(watch(kq, a, EV_ADD | EV_CLEAR, NOTE_WRITE) == 0
              && watch(kq, b, EV_ADD | EV_CLEAR, NOTE_ATTRIB) == 0,
          "two registrations of one vnode");
    check(write(a, "x", 1) == 1, "write");
    n = poll_events(kq, events, 8);
    check(n == 1 && fflags_of(events, n, a) == NOTE_WRITE, "a write reaches the NOTE_WRITE registration only");
    check(chmod(path, 0640) == 0, "chmod");
    n = poll_events(kq, events, 8);
    check(n == 1 && fflags_of(events, n, b) == NOTE_ATTRIB, "a chmod reaches the NOTE_ATTRIB registration only");

    check(watch(kq, a, EV_DELETE, 0) == 0, "delete one");
    check(chmod(path, 0600) == 0, "chmod");
    n = poll_events(kq, events, 8);
    check(n == 1 && fflags_of(events, n, b) == NOTE_ATTRIB, "the other registration still reports");

    /* what happened before a registration is not reported to it */
    check(chmod(path, 0640) == 0, "chmod before the second registration");
    check(watch(kq, a, EV_ADD | EV_CLEAR, NOTE_ATTRIB) == 0, "register again");
    n = poll_events(kq, events, 8);
    check(n == 1 && fflags_of(events, n, b) == NOTE_ATTRIB, "the earlier registration alone reports it");

    check(watch(kq, b, EV_DISABLE, 0) == 0 && chmod(path, 0600) == 0, "disable one, chmod");
    n = poll_events(kq, events, 8);
    check(n == 1 && fflags_of(events, n, a) == NOTE_ATTRIB, "the disabled registration does not report");
    check(watch(kq, b, EV_ENABLE, 0) == 0 && chmod(path, 0640) == 0, "enable it, chmod");
    n = poll_events(kq, events, 8);
    check(n == 2 && fflags_of(events, n, a) == NOTE_ATTRIB && fflags_of(events, n, b) == NOTE_ATTRIB,
          "both report again");

    close(a);
    close(b);
    remove_file(0);
}

/* More events pending than the event list holds */
static void
test_small_list(int kq)
{
    int fds[5], seen = 0, calls = 0, n;
    struct kevent event;

    for (int i = 0; i < 5; i++) {
        fds[i] = make_file(i);
        watch(kq, fds[i], EV_ADD | EV_CLEAR, NOTE_WRITE);
    }
    for (int i = 0; i < 5; i++)
        check(write(fds[i], "x", 1) == 1, "write");
    while (calls < 10 && (n = poll_events(kq, &event, 1)) == 1) {
        for (int i = 0; i < 5; i++)
            if ((int) event.ident == fds[i])
                seen |= 1 << i;
        calls++;
    }
    check(calls == 5 && seen == 0x1f, "five events through a list of one");
    for (int i = 0; i < 5; i++) {
        close(fds[i]);
        remove_file(i);
    }
}

/* libdispatch delivers through its own kqueue */
static void
test_dispatch(void)
{
    int fds[5], done = 0;
    dispatch_source_t sources[5];
    dispatch_semaphore_t semaphore = dispatch_semaphore_create(0);
    dispatch_queue_t queue = dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0);

    for (int i = 0; i < 5; i++) {
        fds[i] = make_file(i);
        sources[i] = dispatch_source_create(DISPATCH_SOURCE_TYPE_VNODE, fds[i],
                DISPATCH_VNODE_WRITE, queue);
        dispatch_source_set_event_handler(sources[i], ^{
            dispatch_semaphore_signal(semaphore);
        });
        dispatch_resume(sources[i]);
    }
    sleep(1);
    for (int i = 0; i < 5; i++)
        check(write(fds[i], "x", 1) == 1, "write");
    while (done < 5 && dispatch_semaphore_wait(semaphore,
                dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0)
        done++;
    check(done == 5, "five dispatch vnode sources fire");
    for (int i = 0; i < 5; i++) {
        dispatch_source_cancel(sources[i]);
        close(fds[i]);
        remove_file(i);
    }
}

/* A forked child closes its descriptors without removing the parent's watches */
static void
test_fork(int kq)
{
    int fd = make_file(0), status = 0, n;
    struct kevent events[2];
    pid_t child;

    check(watch(kq, fd, EV_ADD | EV_CLEAR, NOTE_WRITE) == 0, "watch before fork");
    child = fork();
    if (child == 0)
        _exit(0);
    check(child > 0 && waitpid(child, &status, 0) == child, "fork");
    check(write(fd, "x", 1) == 1, "write");
    n = poll_events(kq, events, 2);
    check(n == 1 && fflags_of(events, n, fd) == NOTE_WRITE, "the parent still watches after fork");
    close(fd);
    remove_file(0);
}

int
main(void)
{
    struct rlimit limit;

    if (getrlimit(RLIMIT_NOFILE, &limit) == 0) {
        limit.rlim_cur = limit.rlim_max > 20000 ? 20000 : limit.rlim_max;
        setrlimit(RLIMIT_NOFILE, &limit);
    }
    if (mkdtemp(dir) == NULL) {
        perror("mkdtemp");
        return 1;
    }

    int kq = kqueue();
    test_same_vnode(kq);
    test_small_list(kq);
    test_fork(kq);
    test_dispatch();
    test_many(kq);
    close(kq);
    rmdir(dir);

    printf("%s\n", failures ? "FAILED" : "OK");
    return failures != 0;
}
