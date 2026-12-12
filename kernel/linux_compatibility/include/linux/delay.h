/* linux/delay.h — busy delays (microseconds) and sleeps (milliseconds). */
#pragma once
#include <linux/types.h>

void udelay(unsigned long microseconds);
void msleep(unsigned int milliseconds);
void usleep_range(unsigned long minimum_microseconds, unsigned long maximum_microseconds);

#define ndelay(nanoseconds)          udelay(((nanoseconds) + 999) / 1000)
#define mdelay(milliseconds)         udelay((unsigned long)(milliseconds) * 1000)
#define ssleep(seconds)              msleep((seconds) * 1000)
#define msleep_interruptible(milliseconds) ({ msleep(milliseconds); 0UL; })
#define usleep_range_state(minimum, maximum, state) usleep_range(minimum, maximum)
#define fsleep(microseconds)         usleep_range(microseconds, (microseconds) * 2)
