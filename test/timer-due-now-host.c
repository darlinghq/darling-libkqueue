/*
 * A timer due at once (an absolute deadline equal to the current time, or no delay) arms its timerfd.
 * Built by run-timer-due-now-host.sh around the production convert_to_itimerspec().
 */
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/time.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#define dbg_printf(...) ((void)0)
#define NOTE_SECONDS 0x1
#define NOTE_USECONDS 0x2
#define NOTE_NSECONDS 0x4
#define NOTE_ABSOLUTE 0x8
#define NOTE_MACHTIME 0x100
#define NOTE_MACH_CONTINUOUS_TIME 0x80

/* a clock that stands still, with the 125/3 timebase of arm64 */
typedef struct { uint32_t numer, denom; } mach_timebase_info_data_t;
static uint64_t mach_absolute_time(void) { return 1000000; }
static uint64_t mach_continuous_time(void) { return 2000000; }
static void mach_timebase_info(mach_timebase_info_data_t *info) { info->numer = 125; info->denom = 3; }

#include "timer.inc"

static int failures;

static void check(const char *what, uint64_t data, int fflags, bool oneshot, long nsec)
{
    struct itimerspec ts;
    int tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
    struct pollfd p = { .fd = tfd, .events = POLLIN };

    convert_to_itimerspec(&ts, data, oneshot, fflags);
    if (ts.it_value.tv_sec != 0 || ts.it_value.tv_nsec != nsec
            || timerfd_settime(tfd, 0, &ts, NULL) != 0 || poll(&p, 1, 1000) != 1) {
        printf("FAIL %s: it_value %ld.%09ld\n", what, (long)ts.it_value.tv_sec, ts.it_value.tv_nsec);
        failures++;
    }
    close(tfd);
}

int main(void)
{
    check("Mach deadline of now", 1000000, NOTE_ABSOLUTE | NOTE_MACHTIME, true, 1);
    check("continuous deadline of now", 2000000, NOTE_ABSOLUTE | NOTE_MACHTIME | NOTE_MACH_CONTINUOUS_TIME, true, 1);
    check("no delay", 0, 0, true, 1);
    check("no delay, in nanoseconds", 0, NOTE_NSECONDS, true, 1);
    /* unchanged: a deadline that has passed, and one that is to come */
    check("Mach deadline in the past", 999999, NOTE_ABSOLUTE | NOTE_MACHTIME, true, 42);
    check("Mach deadline 3 ticks ahead", 1000003, NOTE_ABSOLUTE | NOTE_MACHTIME, true, 125);
    check("a delay of 5 us", 5, NOTE_USECONDS, true, 5000);

    printf("%s timer-due-now\n", failures ? "FAIL" : "PASS");
    return failures != 0;
}
