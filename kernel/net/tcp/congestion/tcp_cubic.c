/* kernel/net/tcp/congestion/tcp_cubic.c — CUBIC (RFC 9438): C = 0.4, beta = 0.7, fast convergence (see docs/kernel/network-stack.md, "TCP"). */
#include "tcp_cubic.h"

#define CUBIC_PERIOD_LIMIT 30000   // |t - K| in milliseconds is clamped so that the cube cannot overflow

/* Integer cube root, bit by bit (Hacker's Delight 11-2). */
static uint32_t cube_root(uint64_t value) {
    uint64_t root = 0;
    for (int shift = 63; shift >= 0; shift -= 3) {
        root <<= 1;
        uint64_t candidate = 3 * root * (root + 1) + 1;
        if ((value >> shift) >= candidate) { value -= candidate << shift; root++; }
    }
    return (uint32_t)root;
}

/* W_cubic(t) = C (t - K)^3 + W_max with t in milliseconds, in bytes. */
static uint64_t cubic_window(const tcp_cubic_t *cubic, uint64_t elapsed, uint32_t mss) {
    int64_t distance = (int64_t)elapsed - cubic->period;
    if (distance > CUBIC_PERIOD_LIMIT) distance = CUBIC_PERIOD_LIMIT;
    if (distance < -CUBIC_PERIOD_LIMIT) distance = -CUBIC_PERIOD_LIMIT;
    int64_t change = distance * distance * distance * (int64_t)mss * 2 / 5000000000LL;
    int64_t window = (int64_t)cubic->maximum_window + change;
    return window > 0 ? (uint64_t)window : 0;
}

/* RFC 9438 4.2: K = cubic_root((W_max - cwnd_epoch) / C), here in milliseconds. */
static void start_epoch(tcp_cubic_t *cubic, const tcp_cubic_state_t *state) {
    uint32_t window = state->congestion_window;
    cubic->epoch_start = state->now;
    cubic->estimated_window = window;
    cubic->growth_remainder = cubic->estimate_remainder = 0;
    if (cubic->after_timeout || !cubic->maximum_window || window >= cubic->maximum_window) {
        cubic->maximum_window = window;
        cubic->period = 0;
        cubic->after_timeout = 0;
        return;
    }
    uint32_t difference = cubic->maximum_window - window;
    uint64_t scaled = (uint64_t)(difference / state->mss) * 2500000000ULL + (uint64_t)(difference % state->mss) * 2500000000ULL / state->mss;
    cubic->period = cube_root(scaled);
}

/* Adds numerator / denominator bytes to window, carrying the fraction in remainder. */
static uint64_t grow(uint64_t window, uint64_t numerator, uint64_t *remainder, uint32_t denominator) {
    *remainder += numerator;
    window += *remainder / denominator;
    *remainder %= denominator;
    return window;
}

uint32_t tcp_cubic_avoid(tcp_cubic_t *cubic, const tcp_cubic_state_t *state, uint32_t acknowledged) {
    uint32_t window = state->congestion_window;
    if (!cubic->epoch_start) start_epoch(cubic, state);
    uint64_t elapsed = state->now - cubic->epoch_start;
    uint64_t target = cubic_window(cubic, elapsed + state->smoothed_rtt, state->mss);
    if (target < window) target = window;
    if (target > (uint64_t)window * 3 / 2) target = (uint64_t)window * 3 / 2;
    uint64_t next = grow(window, (target - window) * acknowledged, &cubic->growth_remainder, window);
    // RFC 9438 4.3: alpha = 3 (1 - beta) / (1 + beta) = 9/17 until W_est reaches cwnd_prior, then 1.
    int full_alpha = cubic->estimated_window >= cubic->prior_window;
    uint64_t estimate_numerator = (uint64_t)state->mss * acknowledged * (full_alpha ? 17 : 9);
    cubic->estimated_window = grow(cubic->estimated_window, estimate_numerator, &cubic->estimate_remainder, window * 17);
    if (cubic_window(cubic, elapsed, state->mss) < cubic->estimated_window && cubic->estimated_window > next) next = cubic->estimated_window;
    return next > UINT32_MAX ? UINT32_MAX : (uint32_t)next;
}

uint32_t tcp_cubic_reduce(tcp_cubic_t *cubic, uint32_t congestion_window, uint32_t flight_size, uint32_t mss) {
    cubic->maximum_window = congestion_window < cubic->maximum_window ? (uint32_t)((uint64_t)congestion_window * 17 / 20) : congestion_window;
    cubic->prior_window = congestion_window;
    cubic->epoch_start = 0;
    uint32_t threshold = (uint32_t)((uint64_t)flight_size * 7 / 10);
    return threshold > 2 * mss ? threshold : 2 * mss;
}

void tcp_cubic_timeout(tcp_cubic_t *cubic) { cubic->after_timeout = 1; }
void tcp_cubic_restart(tcp_cubic_t *cubic) { cubic->epoch_start = 0; }
