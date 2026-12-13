#ifndef AFE_MONOTONIC_H
#define AFE_MONOTONIC_H
#include <time.h>

static inline double afe_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

#endif
