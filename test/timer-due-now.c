// A one-shot kqueue timer whose absolute deadline is the very moment it is armed must fire at once.
// (Armed at exactly "now" it was given a delay of 0, which for a Linux timerfd means "off", so it never fired.)
// Build it for Darling (or a Mac) and run it there: cc -O1 -o timer-due-now timer-due-now.c && ./timer-due-now
// Arms timers from 0 to 511 ticks ahead for 20 s, or as many as asked. Exits 0 if every one fired within 2 s.
#include <mach/mach_time.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/event.h>
#include <time.h>

int main(int argc, char** argv)
{
	long count = argc > 1 ? atol(argv[1]) : 300000, lost = 0, i;
	time_t end = time(NULL) + 20;
	int kq = kqueue();
	for (i = 0; i < count && time(NULL) < end && lost < 5; i++)
	{
		struct timespec wait = {2, 0};
		struct kevent64_s ev, out;
		EV_SET64(&ev, 1, EVFILT_TIMER, EV_ADD | EV_ENABLE | EV_ONESHOT, NOTE_ABSOLUTE | NOTE_MACHTIME, 0, 0, 0, 0);
		ev.data = (int64_t) mach_absolute_time() + i % 512;
		if (kevent64(kq, &ev, 1, NULL, 0, 0, NULL) < 0)
			return perror("arm"), 2;
		if (kevent64(kq, NULL, 0, &out, 1, 0, &wait) != 1)
		{
			lost++;
			printf("timer %ld (%ld ticks ahead) never fired\n", i, i % 512);
			ev.flags = EV_DELETE;
			kevent64(kq, &ev, 1, NULL, 0, 0, NULL);
		}
	}
	printf("%ld timers, %ld lost\n", i, lost);
	return lost ? 1 : 0;
}
