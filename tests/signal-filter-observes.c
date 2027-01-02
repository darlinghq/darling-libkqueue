/*
 * EVFILT_SIGNAL only observes: a signal is delivered, ignored, or stays pending as without the filter, the filter
 * counts each one once, when it is sent, and no thread's signal mask changes.
 *
 * Build: clang -o signal-filter-observes signal-filter-observes.c
 * Run without arguments. Exits with 0 if every check passed.
 */
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/event.h>
#include <sys/resource.h>
#include <sys/wait.h>

static int failures;
static volatile int handled;

#define CHECK(cond, ...) do { \
        int ok_ = !!(cond); \
        printf("%s: ", ok_ ? "ok" : "FAIL"); printf(__VA_ARGS__); printf("\n"); \
        fflush(stdout); \
        failures += !ok_; \
    } while (0)

static void
handler(int sig)
{
    handled++;
}

static int
change(int kq, int sig, int flags)
{
    struct kevent kev;

    EV_SET(&kev, sig, EVFILT_SIGNAL, flags, 0, 0, NULL);
    return (kevent(kq, &kev, 1, NULL, 0, NULL));
}

static int
new_filter(int sig)
{
    int kq = kqueue();

    change(kq, sig, EV_ADD);
    return (kq);
}

static long
counted(int kq)
{
    struct timespec timeout = { 0, 50 * 1000000 };
    struct kevent kev;

    return (kevent(kq, NULL, 0, &kev, 1, &timeout) == 1 ? (long) kev.data : 0);
}

static void
mask(int how, int sig)
{
    sigset_t set;

    sigemptyset(&set);
    sigaddset(&set, sig);
    pthread_sigmask(how, &set, NULL);
}

static int
is_blocked(int sig)
{
    sigset_t set;

    pthread_sigmask(SIG_BLOCK, NULL, &set);
    return (sigismember(&set, sig));
}

static int
is_pending(int sig)
{
    sigset_t set;

    sigpending(&set);
    return (sigismember(&set, sig));
}

static int
wait_for(int sig)
{
    sigset_t set;
    int got = 0;

    sigemptyset(&set);
    sigaddset(&set, sig);
    sigwait(&set, &got);
    return (got);
}

/* A thread that waits in kevent() and takes no signal itself. */
static int watched_signal;
static volatile long watcher_count;
static volatile int watcher_ready;

static void *
watcher(void *arg)
{
    struct kevent kev;
    sigset_t all;
    int kq;

    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, NULL);
    kq = new_filter(watched_signal);
    watcher_ready = 1;
    for (;;) {
        if (kevent(kq, NULL, 0, &kev, 1, NULL) == 1)
            watcher_count += kev.data;
    }
}

static void
start_watcher(int sig)
{
    pthread_t thread;

    watched_signal = sig;
    watcher_count = 0;
    watcher_ready = 0;
    pthread_create(&thread, NULL, watcher, NULL);
    while (!watcher_ready)
        usleep(1000);
}

static int
within_a_second(volatile int *value, int expected)
{
    for (int i = 0; i < 100000 && *value != expected; i++)
        usleep(i < 1000 ? 0 : 10);
    return (*value == expected);
}

static void
test_delivery(void)
{
    enum { rounds = 5000 };
    int lost = 0, status, survived = 0;
    int kq;
    long count;

    signal(SIGUSR1, handler);
    start_watcher(SIGUSR1);
    for (int i = 0; i < rounds; i++) {
        handled = 0;
        kill(getpid(), SIGUSR1);
        lost += !within_a_second(&handled, 1);
    }
    usleep(100000);
    CHECK(lost == 0 && watcher_count == rounds, "%d signals while a thread waits in kevent(): %d not handled, %ld counted",
            rounds, lost, watcher_count);
    signal(SIGUSR1, SIG_DFL);

    for (int i = 0; i < 200; i++) {
        pid_t pid = fork();
        if (pid == 0) {
            start_watcher(SIGTERM);
            kill(getpid(), SIGTERM);
            sleep(1);
            _exit(0);
        }
        waitpid(pid, &status, 0);
        survived += !(WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM);
    }
    CHECK(survived == 0, "SIGTERM with its default action: %d of 200 processes survived it", survived);

    kq = new_filter(SIGUSR2);
    signal(SIGUSR2, SIG_IGN);
    for (int i = 0; i < 5; i++)
        kill(getpid(), SIGUSR2);
    count = counted(kq);
    CHECK(count == 5, "ignored: 5 sent, %ld counted", count);
    close(kq);

    kq = new_filter(SIGCHLD);
    for (int i = 0; i < 3; i++) {
        pid_t pid = fork();
        if (pid == 0)
            _exit(0);
        waitpid(pid, NULL, 0);
    }
    count = counted(kq);
    CHECK(count == 3, "SIGCHLD with its default action: 3 children, %ld counted", count);
    close(kq);
}

static void
test_blocked(void)
{
    struct rusage before, after;
    long first, second, third, ms;
    int kq, other, pending, taken = 0;

    signal(SIGUSR2, handler);
    handled = 0;
    kq = new_filter(SIGUSR2);
    other = new_filter(SIGUSR2);
    mask(SIG_BLOCK, SIGUSR2);

    kill(getpid(), SIGUSR2);
    first = counted(kq);
    second = counted(kq);
    pending = is_pending(SIGUSR2);
    CHECK(first == 1 && second == 0 && pending, "blocked: counted %ld, then %ld, %s", first, second,
            pending ? "still pending" : "no longer pending");

    getrusage(RUSAGE_SELF, &before);
    for (int i = 0; i < 20; i++)
        counted(kq);
    getrusage(RUSAGE_SELF, &after);
    ms = (after.ru_utime.tv_sec - before.ru_utime.tv_sec + after.ru_stime.tv_sec - before.ru_stime.tv_sec) * 1000
        + (after.ru_utime.tv_usec - before.ru_utime.tv_usec + after.ru_stime.tv_usec - before.ru_stime.tv_usec) / 1000;
    CHECK(ms < 200, "kevent() sleeps while the signal is pending: %ld ms of processor time in a second", ms);

    mask(SIG_UNBLOCK, SIGUSR2);
    second = counted(kq);
    CHECK(handled == 1 && second == 0, "unblocked: handled %d times, counted %ld more", handled, second);
    first = counted(other);
    CHECK(first == 1, "another kqueue asked only now: counted %ld", first);
    kill(getpid(), SIGUSR2);
    third = counted(kq);
    CHECK(handled == 2 && third == 1, "the next signal: handled %d times in all, counted %ld", handled, third);
    close(other);

    mask(SIG_BLOCK, SIGUSR2);
    for (int i = 0; i < 3; i++) {
        kill(getpid(), SIGUSR2);
        taken += counted(kq) == 1 && wait_for(SIGUSR2) == SIGUSR2 && counted(kq) == 0;
    }
    CHECK(taken == 3, "counted once and then taken with sigwait(): %d of 3", taken);
    close(kq);

    start_watcher(SIGUSR2);
    taken = 0;
    for (int i = 0; i < 2000; i++) {
        kill(getpid(), SIGUSR2);
        taken += wait_for(SIGUSR2) == SIGUSR2;
    }
    usleep(100000);
    CHECK(taken == 2000 && watcher_count == 2000, "2000 signals for sigwait() while a thread waits in kevent(): "
            "%d taken, %ld counted", taken, watcher_count);

    kill(getpid(), SIGUSR2);
    handled = 0;
    kq = new_filter(SIGUSR2);
    first = counted(kq);
    mask(SIG_UNBLOCK, SIGUSR2);
    second = counted(kq);
    CHECK(first == 0 && second == 0 && handled == 1, "pending before the filter came: counted %ld, handled %d times",
            first + second, handled);
    close(kq);
}

/* macOS discards an ignored signal, blocked or not, and counts each one. */
static void
test_blocked_ignored(void)
{
    int kq, other, counts = 0, pending = 0;

    signal(SIGUSR2, SIG_IGN);
    kq = new_filter(SIGUSR2);
    other = new_filter(SIGUSR2);
    mask(SIG_BLOCK, SIGUSR2);
    for (int i = 0; i < 5; i++) {
        kill(getpid(), SIGUSR2);
        counts += counted(kq) == 1;
        pending += is_pending(SIGUSR2);
    }
    CHECK(counts == 5 && pending == 0, "blocked and ignored: %d of 5 counted, pending %d times", counts, pending);
    counts = counted(other);
    CHECK(counts == 5, "another kqueue asked only now: counted %d of 5", counts);
    mask(SIG_UNBLOCK, SIGUSR2);
    close(kq);
    close(other);
}

static void
test_disabled(void)
{
    long disabled, enabled;
    int kq = kqueue();

    signal(SIGUSR2, handler);
    change(kq, SIGUSR2, EV_ADD | EV_DISPATCH);
    kill(getpid(), SIGUSR2);
    counted(kq);
    for (int i = 0; i < 3; i++)
        kill(getpid(), SIGUSR2);
    disabled = counted(kq);
    change(kq, SIGUSR2, EV_ENABLE | EV_DISPATCH);
    enabled = counted(kq);
    CHECK(disabled == 0 && enabled == 3, "3 signals while disabled: counted %ld, %ld once enabled", disabled, enabled);
    close(kq);
}

static void
test_mask(char *program)
{
    int kq = new_filter(SIGUSR2), second = new_filter(SIGUSR2);
    int changed = is_blocked(SIGUSR2), status;
    pid_t pid;

    change(kq, SIGUSR2, EV_ADD);
    changed |= is_blocked(SIGUSR2);
    change(kq, SIGUSR2, EV_DISABLE);
    change(kq, SIGUSR2, EV_ENABLE);
    changed |= is_blocked(SIGUSR2);
    change(kq, SIGUSR2, EV_DELETE);
    changed |= is_blocked(SIGUSR2);
    CHECK(!changed, "the thread that adds a filter does not block the signal");

    pid = fork();
    if (pid == 0) {
        if (is_blocked(SIGUSR2))
            _exit(2);
        execl(program, program, "mask", NULL);
        _exit(3);
    }
    waitpid(pid, &status, 0);
    CHECK(status == 0, "nor does a child, before and after exec");
    close(second);
}

static volatile int stop, pause_us;

static void *
toggler(void *arg)
{
    int kq = kqueue();

    while (!stop) {
        change(kq, SIGCHLD, EV_ADD);
        change(kq, SIGCHLD, EV_DELETE);
        if (pause_us)
            usleep(pause_us);
    }
    close(kq);
    return (NULL);
}

static void
test_changing_filters(void)
{
    pthread_t thread;
    int lost = 0, failed = 0, status;

    pthread_create(&thread, NULL, toggler, NULL);
    for (int i = 0; i < 5000; i++) {
        signal(SIGCHLD, handler);
        handled = 0;
        kill(getpid(), SIGCHLD);
        lost += !within_a_second(&handled, 1);
        signal(SIGCHLD, SIG_DFL);
    }
    CHECK(lost == 0, "5000 handlers while another thread adds and deletes a filter: %d not run", lost);

    pause_us = 50;      /* fork() waits for a thread that changes a filter */
    for (int i = 0; i < 100; i++) {
        pid_t pid = fork();
        if (pid == 0) {
            alarm(10);
            signal(SIGCHLD, handler);
            handled = 0;
            kill(getpid(), SIGCHLD);
            _exit(handled != 1);
        }
        waitpid(pid, &status, 0);
        failed += status != 0;
    }
    CHECK(failed == 0, "100 children forked meanwhile: %d could not handle a signal", failed);
    stop = 1;
    pthread_join(thread, NULL);
}

int
main(int argc, char **argv)
{
    if (argc > 1)
        return (is_blocked(SIGUSR2));

    test_mask(argv[0]);
    test_delivery();
    test_blocked();
    test_blocked_ignored();
    test_disabled();
    test_changing_filters();

    printf(failures ? "%d checks FAILED\n" : "all checks passed\n", failures);
    return (failures != 0);
}
