/*
 * A signal that is ignored does not change how long kevent() waits: neither does the timeout start again, nor does
 * the call fail with EINTR.
 *
 * Build: clang -o kevent-interrupted-timeout kevent-interrupted-timeout.c
 * Run without arguments. Exits with 0 if every check passed.
 */
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <mach/mach_time.h>
#include <sys/event.h>

static volatile int stop;
static volatile int interval_us;

static double
now_ms(void)
{
    static mach_timebase_info_data_t base;

    if (base.denom == 0)
        mach_timebase_info(&base);
    return ((double) mach_absolute_time() * base.numer / base.denom / 1e6);
}

static void *
sender(void *arg)
{
    sigset_t all;

    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, NULL);
    while (!stop) {
        usleep(interval_us);
        kill(getpid(), SIGUSR1);
    }
    return (NULL);
}

int
main(void)
{
    struct timespec half_second = { 0, 500 * 1000000 };
    struct timespec short_wait = { 0, 900 * 1000 };
    struct kevent event;
    pthread_t thread;
    double start, ms;
    int kq = kqueue();
    int rv, error, failed = 0, interrupted = 0;

    signal(SIGUSR1, SIG_IGN);
    interval_us = 200 * 1000;
    pthread_create(&thread, NULL, sender, NULL);

    alarm(20);      /* a timeout that starts again with every signal never ends */
    start = now_ms();
    rv = kevent(kq, NULL, 0, &event, 1, &half_second);
    error = errno;
    ms = now_ms() - start;
    if (rv != 0 || ms < 499 || ms > 800)
        failed = 1;
    printf("%s: a timeout of 500 ms with a signal every 200 ms: returned %d (%s) after %.0f ms\n",
            failed ? "FAIL" : "ok", rv, rv < 0 ? strerror(error) : "no error", ms);
    fflush(stdout);

    interval_us = 500;
    for (int i = 0; i < 1000; i++) {
        if (kevent(kq, NULL, 0, &event, 1, &short_wait) < 0)
            interrupted++;
    }
    printf("%s: 1000 timeouts of 0.9 ms with a signal every 0.5 ms: %d failed\n",
            interrupted ? "FAIL" : "ok", interrupted);

    stop = 1;
    pthread_join(thread, NULL);
    return (failed || interrupted);
}
