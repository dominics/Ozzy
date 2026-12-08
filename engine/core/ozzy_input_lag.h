/* SPDX-License-Identifier: MIT */
/*
 * How far a bulk input stream has fallen behind the device's clock (shm audio.input_lag_frames).
 *
 * A device that sends PCM IN over bulk and keeps nothing for a host that isn't asking (the
 * Dynacord CMS 600-3) drops the frames that come while no IN transfer is queued: a USB thread
 * held up past the transfers in flight costs (time without one) x rate frames. The input that
 * follows lands in the ring that many frames before its time, for good, so the HAL, reading by
 * the clock, reads slots not yet written and gets the frames a lap old.
 *
 * The clock: the output's anchors (sample time, host time) are the device's frames against the
 * host's time, but on macOS an anchor's host time comes from the bus frame number's, which is
 * either right or a whole 1 ms USB frame late, with some jitter on top. So each anchor's
 * distance from the clock so far is taken modulo 1 ms, and an alpha-beta filter keeps the
 * clock's offset and drift from the host's (about 90 ppm on the CMS 600-3) to within a frame.
 *
 * The lag: at each IN completion the engine samples that clock less the input frames
 * completed. A completion only ever runs late, so a sample is the stream's offset from the
 * clock plus however late the completion ran: the least over a window of completions is the
 * offset itself. Once it sits more than OZZY_INPUT_LAG_SLACK frames above the least seen since
 * the start, the input lost that many frames and the lag grows by them. The window it grew from
 * still holds the completions the hold-up made late, so a step can come out a few frames large:
 * for a window after it, a sample below the least seen gives that much of the step back.
 * Otherwise the lag never shrinks: one too large reads input a little later than it could, one
 * too small reads slots not yet written. Each change is a click.
 *
 * Integer only (it builds into the Linux module, which has no anchors and doesn't call it).
 */

#ifndef OZZY_INPUT_LAG_H
#define OZZY_INPUT_LAG_H

#include "../shared/ozzy_shared_data.h"

#ifdef __cplusplus
extern "C" {
#endif

#define OZZY_INPUT_LAG_WINDOW   24   /* completions (20 ms of 80-frame transfers at 96 kHz) */
#define OZZY_INPUT_LAG_SLACK    12   /* frames */
#define OZZY_INPUT_LAG_READY    32   /* anchors before the clock is followed */
#define OZZY_INPUT_LAG_FRAC     8    /* fixed point: frames in 1/256ths */
#define OZZY_INPUT_LAG_ALPHA    5    /* the clock's offset moves 1/32 of an anchor's error */
#define OZZY_INPUT_LAG_BETA     11   /* its drift 1/2048 of the error over the anchor's spacing */

/*
 * struct ozzy_input_lag (frames in 1/256ths, OZZY_INPUT_LAG_FRAC)
 * @rate, @hz:  the device's rate, the bus clock's ticks a second
 * @base:       bus time of the first anchor (host frames count from there)
 * @base_st:    its sample time
 * @last_st:    the last anchor's sample time
 * @anchors:    anchors seen since the start
 * @clock_h:    host frames at the clock's last anchor
 * @clock_d:    host frames less device frames there
 * @clock_drift: device frames' drift from the host's per host frame, << 24
 * @samples:    completions sampled since the clock was followed
 * @floor:      the least sample, less the lag at the time
 * @window:     the last OZZY_INPUT_LAG_WINDOW samples, less the lag
 * @lag:        frames lost so far
 * @step_left:  frames of the last step that may still go back
 * @refine:     samples left in which they may
 */
struct ozzy_input_lag {
	uint32_t rate;
	uint64_t hz;
	uint64_t base;
	uint64_t base_st;
	uint64_t last_st;
	uint32_t anchors;
	int64_t clock_h;
	int64_t clock_d;
	int64_t clock_drift;
	uint64_t samples;
	int64_t floor;
	int64_t window[OZZY_INPUT_LAG_WINDOW];
	int64_t lag;
	int64_t step_left;
	uint32_t refine;
};

static inline void ozzy_input_lag_reset(struct ozzy_input_lag *l, uint32_t rate, uint64_t hz)
{
	memset(l, 0, sizeof(*l));
	l->rate = rate;
	l->hz = hz;
}

/* The frames (lag) a caller sees: the 1/256ths rounded */
static inline uint64_t ozzy_input_lag_frames(const struct ozzy_input_lag *l)
{
	return (uint64_t)(l->lag + (1 << (OZZY_INPUT_LAG_FRAC - 1))) >> OZZY_INPUT_LAG_FRAC;
}

/* @a / @b for a signed @a */
static inline int64_t ozzy_input_lag_div(int64_t a, uint64_t b)
{
	return a < 0 ? -(int64_t)ozzy_div_u64((uint64_t)-a, b) : (int64_t)ozzy_div_u64((uint64_t)a, b);
}

/* Host frames (1/256ths) from @base to bus time @t */
static inline int64_t ozzy_input_lag_host(const struct ozzy_input_lag *l, uint64_t t)
{
	uint64_t d = t >= l->base ? t - l->base : l->base - t;
	uint64_t f = ozzy_div_u64(d, l->hz) * l->rate << OZZY_INPUT_LAG_FRAC;

	f += ozzy_div_u64((uint64_t)ozzy_mod_u64(d, (uint32_t)l->hz) * l->rate << OZZY_INPUT_LAG_FRAC, l->hz);
	return t >= l->base ? (int64_t)f : -(int64_t)f;
}

/* Host frames less device frames at host frame @h, as the clock has it */
static inline int64_t ozzy_input_lag_clock(const struct ozzy_input_lag *l, int64_t h)
{
	return l->clock_d + ((h - l->clock_h) * l->clock_drift >> 24);
}

/* A new anchor: device frame @st at bus time @ht */
static inline void ozzy_input_lag_anchor(struct ozzy_input_lag *l, uint64_t st, uint64_t ht)
{
	int64_t ms = (int64_t)ozzy_div_u64((uint64_t)l->rate << OZZY_INPUT_LAG_FRAC, 1000);   /* a USB frame */
	int64_t h, e, err, k;

	if (!l->anchors) {
		l->base = ht;
		l->base_st = st;
	}
	h = ozzy_input_lag_host(l, ht);
	e = h - ((int64_t)(st - l->base_st) << OZZY_INPUT_LAG_FRAC);
	if (!l->anchors) {
		l->clock_h = h;
		l->clock_d = e;
	} else if (h > l->clock_h) {
		err = e - ozzy_input_lag_clock(l, h);
		k = ozzy_input_lag_div(err < 0 ? err - ms / 2 : err + ms / 2, (uint64_t)ms);
		err -= k * ms;   /* the error less whole USB frames */
		l->clock_d = ozzy_input_lag_clock(l, h) + (err >> OZZY_INPUT_LAG_ALPHA);
		l->clock_drift += ozzy_input_lag_div(err * ((int64_t)1 << (24 - OZZY_INPUT_LAG_BETA)), (uint64_t)(h - l->clock_h));
		l->clock_h = h;
	}
	l->last_st = st;
	l->anchors++;
}

/*
 * ozzy_input_lag_sample - One IN completion at bus time @now, with @in_frames input frames
 * completed since the start and the last anchor (@st, @ht; @ht 0: none yet). Returns how many
 * frames ozzy_input_lag_frames changed by (0: it didn't).
 */
static inline int64_t ozzy_input_lag_sample(struct ozzy_input_lag *l, uint64_t now, uint64_t in_frames, uint64_t st,
					    uint64_t ht)
{
	int64_t before = (int64_t)ozzy_input_lag_frames(l), h, s, least, back;
	uint32_t i, oldest;
	bool least_oldest;

	if (ht && (!l->anchors || st != l->last_st))
		ozzy_input_lag_anchor(l, st, ht);
	if (l->anchors < OZZY_INPUT_LAG_READY)
		return 0;

	/* The device's frames now (from the first anchor) less the input's, less the lag */
	h = ozzy_input_lag_host(l, now);
	s = h - ozzy_input_lag_clock(l, h) - ((int64_t)in_frames << OZZY_INPUT_LAG_FRAC) - l->lag;
	if (l->refine) {
		l->refine--;
		if (s < l->floor && l->step_left) {
			back = l->floor - s < l->step_left ? l->floor - s : l->step_left;
			l->step_left -= back;
			l->lag -= back;
			s += back;
			for (i = 0; i < OZZY_INPUT_LAG_WINDOW; i++)
				l->window[i] += back;
		}
	}
	l->window[l->samples % OZZY_INPUT_LAG_WINDOW] = s;
	if (!l->samples++ || s < l->floor)
		l->floor = s;
	if (l->samples >= OZZY_INPUT_LAG_WINDOW) {
		/* The oldest sample may be the completion the hold-up made late, before the loss: a
		 * least that is the oldest waits for it to go */
		oldest = l->samples % OZZY_INPUT_LAG_WINDOW;
		least = l->window[oldest];
		least_oldest = true;
		for (i = 0; i < OZZY_INPUT_LAG_WINDOW; i++)
			if (i != oldest && l->window[i] <= least) {
				least = l->window[i];
				least_oldest = false;
			}
		least -= l->floor;
		if (!least_oldest && least > (int64_t)OZZY_INPUT_LAG_SLACK << OZZY_INPUT_LAG_FRAC) {
			l->lag += least;
			for (i = 0; i < OZZY_INPUT_LAG_WINDOW; i++)
				l->window[i] -= least;
			l->step_left = least;
			l->refine = OZZY_INPUT_LAG_WINDOW;
		}
	}
	return (int64_t)ozzy_input_lag_frames(l) - before;
}

#ifdef __cplusplus
}
#endif

#endif /* OZZY_INPUT_LAG_H */
