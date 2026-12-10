/* clock_fake.c: virtual time for test_sm (replaces wifi/clock.c): the sleeps advance it, nothing waits. */
#include "../clock.h"

int64_t fake_now = CLOCK_OFFSET + 5000;
static int ms_left;

int64_t clock_now(void)
{
	return fake_now;
}

int64_t clock_wall(void)
{
	return 1700000000;
}

void clock_sleep_ms(int ms)
{
	ms_left += ms;
	fake_now += ms_left / 1000;
	ms_left %= 1000;
}
