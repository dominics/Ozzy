/* SPDX-License-Identifier: MIT */
/*
 * Input lost while no IN transfer is queued (Dynacord CMS 600-3, bulk in / isochronous out, at
 * 96 kHz): the device keeps nothing for a host that isn't asking, so a USB thread held up past
 * the transfers in flight loses (time without one) x rate frames, and the input that follows
 * lands in the ring that much before its time. The HAL reads input by the clock (the output's
 * anchors), so without the engine's input_lag_frames it reads slots not yet written: frames a
 * lap old, for good.
 *
 * A simulated device on a 24 MHz bus clock: output plays 12 frames a microframe and anchors the
 * clock, each anchor's host time either right or a whole 1 ms USB frame late, with jitter on
 * top, as the macOS daemon's come (the bus frame number's time); input fills the queued IN
 * transfers one after another as its frames come, and drops those that come with none queued.
 * IN completions run up to 0.15 ms late, and some are held up further (the USB thread busy).
 * After each completion an emulated HAL reads the input it would at that moment, by the device's
 * own clock (CoreAudio smooths the anchors into it), and each frame read must be the one of its
 * time.
 */

#include "fake_bus.h"
#include "check.h"
#include "engine/devices/ploytec/ploytec_isoc_engine.h"
#include <stdlib.h>
#include <string.h>

#define HZ          24000000ull           /* bus ticks a second (Apple silicon's mach clock) */
#define RATE        96000u
#define TPF         (HZ / RATE)           /* ticks a frame */
#define UFRAME      (HZ / 8000)           /* ticks a microframe */
#define T0          (HZ / 10)             /* the bus clock at the start */
#define EP_OUT      0x02
#define EP_IN       0x86
#define EP_FB       0x81
#define HAL_READ    32                    /* frames the emulated HAL reads at a time */
#define TOLERANCE   48                    /* frames a read may be off its time */
#define ANCHOR_LATE 64                    /* percent of anchors a USB frame late (as measured) */
#define JITTER      (8 * TPF)             /* and up to this either way */

struct pending {
	struct fake_xfer x;
	uint64_t done;      /* when the device completes it */
	uint64_t first;     /* IN: the device frame it starts with */
};

/* A stall: IN completions due in [at, at + len) run at at + len */
struct stall {
	uint64_t at, len;
};

struct sim {
	struct fake_bus fb;
	struct ozzy_shared_memory *shm;
	struct ozzy_engine *e;
	struct pending out[16], in[16];
	unsigned int n_out, n_in;
	uint64_t out_end;      /* when the last OUT microframe queued ends */
	uint64_t in_end;       /* the device frame after the last one an IN transfer will get */
	uint64_t lost;         /* device frames dropped with no IN transfer queued */
	uint64_t last_cb;      /* when the last IN completion ran */
	uint32_t jitter_seed;
	uint32_t anchor_seed;
	const struct stall *stalls;
	unsigned int n_stalls;
	int64_t base;          /* device frame - sample time, as the first good read found it */
	bool have_base;
};

/* What the engine queued since the last call: OUT transfers play on from the last one, IN
 * transfers take the device's frames from the last one's end, or from now if it ended already */
static void take_submissions(struct sim *s)
{
	struct fake_xfer x;
	uint32_t p;

	while (fake_bus_pop(&s->fb, &x)) {
		uint64_t now = s->fb.now;

		if (x.pipe == EP_OUT && x.isoc) {
			struct pending *q = &s->out[s->n_out++];
			uint64_t start = s->out_end > now ? s->out_end : now;
			uint64_t late = (fake_rand(&s->anchor_seed) % 100 < ANCHOR_LATE ? 8 * UFRAME : 0) +
					fake_rand(&s->anchor_seed) % (2 * JITTER);

			for (p = 0; p < x.count; p++) {
				x.packets[p].actual = x.packets[p].length;
				x.packets[p].status = 0;
				x.packets[p].time = start + (p + 1) * UFRAME + late - JITTER;
			}
			q->x = x;
			q->done = start + x.count * UFRAME;
			s->out_end = q->done;
		} else if (x.pipe == EP_IN) {
			struct pending *q = &s->in[s->n_in++];
			uint64_t frames = x.size / PLOYTEC_IN_FRAME_SIZE;
			uint64_t from_now = (now + TPF - 1) / TPF;
			uint64_t first = s->in_end > from_now ? s->in_end : from_now;

			s->lost += first - s->in_end;
			q->x = x;
			q->first = first;
			q->done = (first + frames) * TPF;
			s->in_end = first + frames;
		}
		/* the feedback and anything else stay queued: output runs at the nominal rate */
	}
}

/* When IN completion @q runs: a little late, later in a stall, never before the one before */
static uint64_t in_callback_time(struct sim *s, const struct pending *q)
{
	uint64_t t = q->done + fake_rand(&s->jitter_seed) % (HZ * 15 / 100000);   /* up to 0.15 ms */
	unsigned int i;

	for (i = 0; i < s->n_stalls; i++)
		if (q->done >= s->stalls[i].at && q->done < s->stalls[i].at + s->stalls[i].len)
			t = s->stalls[i].at + s->stalls[i].len;
	return t > s->last_cb ? t : s->last_cb;
}

/* The device frame number, plus one, in the first 4 bytes of each 64-byte input frame */
static void fill_in(struct pending *q)
{
	uint32_t f, n = q->x.size / PLOYTEC_IN_FRAME_SIZE;

	memset(q->x.buf, 0, q->x.size);
	for (f = 0; f < n; f++) {
		uint32_t v = (uint32_t)(q->first + f + 1);

		memcpy(q->x.buf + f * PLOYTEC_IN_FRAME_SIZE, &v, sizeof(v));
	}
}

/*
 * What the HAL reads at the moment: the last HAL_READ frames the clock says are complete (its
 * sample time less the input safety offset), at their ring positions less the input's lag. The
 * clock is the device's: output started at T0 and plays a frame every TPF.
 * Returns the frames that aren't the device's frame of their time.
 */
static unsigned int hal_read(struct sim *s)
{
	volatile struct ozzy_audio_buffer *a = &s->shm->audio;
	uint64_t clock = (s->fb.now - T0) / TPF, lag = a->input_lag_frames, f;
	unsigned int wrong = 0;

	if (clock < a->input_safety_offset_frames + HAL_READ + a->input_ring_frames)
		return 0;   /* before the first lap: nothing to tell a stale frame by */
	for (f = clock - a->input_safety_offset_frames - HAL_READ; f < clock - a->input_safety_offset_frames; f++) {
		uint64_t pos = ozzy_input_position(f, lag, a->input_ring_frames) % a->input_ring_frames;
		uint32_t v;
		int64_t d;

		memcpy(&v, (const uint8_t *)a->input_buffer + pos * PLOYTEC_IN_FRAME_SIZE, sizeof(v));
		d = (int64_t)v - 1 - (int64_t)f;
		if (!s->have_base) {
			s->base = d;
			s->have_base = true;
		}
		wrong += v == 0 || d - s->base > TOLERANCE || s->base - d > TOLERANCE;
	}
	return wrong;
}

/*
 * Run the simulation until @until, completing transfers in time order. Reads from @quiet_from
 * to @quiet_to (a stall and the engine's time to see it) aren't counted; the rest that are
 * wrong are. Returns them.
 */
static unsigned int run(struct sim *s, uint64_t until, uint64_t quiet_from, uint64_t quiet_to)
{
	unsigned int wrong = 0;

	while (s->n_out || s->n_in) {
		uint64_t in_t = s->n_in ? in_callback_time(s, &s->in[0]) : UINT64_MAX;
		uint64_t out_t = s->n_out ? s->out[0].done : UINT64_MAX;
		struct pending q;

		if ((in_t < out_t ? in_t : out_t) >= until)
			break;
		if (out_t <= in_t) {
			q = s->out[0];
			memmove(s->out, s->out + 1, --s->n_out * sizeof(q));
			s->fb.now = out_t;
			ozzy_engine_isoc_complete(s->e, q.x.pipe, q.x.xfer, 0, q.x.packets, q.x.count);
		} else {
			q = s->in[0];
			memmove(s->in, s->in + 1, --s->n_in * sizeof(q));
			s->fb.now = s->last_cb = in_t;
			fill_in(&q);
			ozzy_engine_complete(s->e, q.x.pipe, q.x.xfer, 0, q.x.size);
		}
		take_submissions(s);
		if (s->fb.now < quiet_from || s->fb.now >= quiet_to)
			wrong += hal_read(s);
	}
	return wrong;
}

static void sim_start(struct sim *s, struct ozzy_shared_memory *shm, const struct stall *stalls, unsigned int n)
{
	const struct ozzy_device *model = ozzy_device_lookup(0x0562, 0x03EB);

	memset(s, 0, sizeof(*s));
	s->shm = shm;
	s->stalls = stalls;
	s->n_stalls = n;
	s->jitter_seed = 5;
	s->anchor_seed = 9;
	fake_bus_init(&s->fb, shm, false, NULL);
	s->fb.hz = HZ;
	s->fb.now = T0;
	s->in_end = T0 / TPF;
	s->e = ozzy_engine_init(malloc(ozzy_engine_size(model)), model);
	ozzy_engine_set_endpoint(s->e, OZZY_PIPE_PCM_OUT, EP_OUT, 1, 156, 1);
	ozzy_engine_set_endpoint(s->e, OZZY_PIPE_PCM_IN, EP_IN, 2, 512, 1);
	ozzy_engine_set_endpoint(s->e, OZZY_PIPE_FEEDBACK, EP_FB, 1, 3, 4);
	ozzy_engine_attach(s->e, &s->fb.bus, shm);
	ozzy_engine_set_anchors(s->e, true);   /* as on macOS */
	CHECK(ozzy_engine_start(s->e), "CMS start");
	CHECK(shm->audio.sample_rate == RATE, "the CMS runs at %u Hz", shm->audio.sample_rate);
	take_submissions(s);
}

/* The ring position of a sample time some frames behind it, either side of the wrap */
static void check_position(void)
{
	CHECK(ozzy_input_position(1000, 0, 160) % 160 == 1000 % 160, "no lag");
	CHECK(ozzy_input_position(1000, 210, 160) % 160 == 790 % 160, "lag 210 at 1000");
	CHECK(ozzy_input_position(100, 210, 160) % 160 == 50, "lag 210 at 100: %llu",
	      (unsigned long long)(ozzy_input_position(100, 210, 160) % 160));
}

int main(void)
{
	static struct ozzy_shared_memory shm;
	/* Once the clock is followed (OZZY_INPUT_LAG_READY anchors, about a second here): held up
	 * 0.5 ms (a transfer still queued: nothing lost), then 1.5 and 3 ms (lost) */
	static const struct stall stalls[] = {
		{ T0 + HZ * 15 / 10, HZ * 5 / 10000 },
		{ T0 + HZ * 20 / 10, HZ * 15 / 10000 },
		{ T0 + HZ * 25 / 10, HZ * 30 / 10000 },
	};
	/* The engine sees a loss within this much of the stall's end */
	const uint64_t settle = HZ * 40 / 1000;
	struct sim s;
	unsigned int i, wrong;
	uint64_t lost;

	check_position();

	/* Late completions alone: no lag, every frame read the right one */
	sim_start(&s, &shm, NULL, 0);
	wrong = run(&s, T0 + HZ * 3, 0, 0);
	CHECK(s.have_base && !wrong, "no stall: %u frames read wrong", wrong);
	CHECK(!s.lost && !shm.audio.input_lag_frames, "no stall: %llu lost, lag %llu", (unsigned long long)s.lost,
	      (unsigned long long)shm.audio.input_lag_frames);
	free(s.e);

	/* Each stall: past the transfers in flight it loses frames; the lag takes them in */
	sim_start(&s, &shm, stalls, 3);
	for (i = 0; i < 3; i++) {
		lost = s.lost;
		wrong = run(&s, stalls[i].at, 0, 0);
		CHECK(!wrong, "before stall %u: %u frames read wrong", i, wrong);
		wrong = run(&s, stalls[i].at + stalls[i].len + settle * 4, stalls[i].at, stalls[i].at + stalls[i].len + settle);
		lost = s.lost - lost;
		CHECK(!wrong, "stall %u (%llu us, %llu frames lost): %u frames read wrong after it, lag %llu", i,
		      (unsigned long long)(stalls[i].len * 1000000 / HZ), (unsigned long long)lost, wrong,
		      (unsigned long long)shm.audio.input_lag_frames);
	}
	CHECK(s.lost > 200, "the stalls lost %llu frames", (unsigned long long)s.lost);
	CHECK(shm.audio.input_lag_frames >= s.lost - OZZY_INPUT_LAG_SLACK && shm.audio.input_lag_frames <= s.lost + 20,
	      "lag %llu for %llu frames lost", (unsigned long long)shm.audio.input_lag_frames, (unsigned long long)s.lost);
	free(s.e);
	return CHECK_DONE("input lag");
}
