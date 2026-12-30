/**
 *    Name:        sound_chips.c
 *    Description: the sound board's chips on the board's time: the YM3438 and the MultiPCM, their samples
 *                 frame by frame
 *    Version:     0.1.0
 *    Created:     13-10-2026
 *    Modified:    13-11-2026
 *    Author:      Sebastian Toyos
 *
 *    license:BSD-3-Clause
 *    Plugs runtime/src/ym3438.c and multipcm.c into the Z80's side of the board (s32_board.chips). The
 *    chips keep no time: before every write they make the samples that start before it, at the time the
 *    Z80's block makes its accesses (s32_board.sound_cycles, sound_cpu.c), and the timers they ask for run
 *    out where sound_cpu.c says (sound_chips_timers_due). Sample n of the YM3438 starts at n x 360 board
 *    cycles (144 of its clocks, at 8 MHz), the MultiPCM's at n x 448 (224 of its clocks, at 10 MHz).
 *    tools/core/system32/reference/sound/s32sound.cpp does the same with ymfm's YM3438 and MAME's MultiPCM: the frame's
 *    hashes compare. OutRunners uses the YM3438 for its timers only: it plays no note.
 */
#include "sound/chips.h"

#include "s32/multipcm.h"
#include "s32/ym3438.h"
#include "s32/byte_order.h"

#include <stdlib.h>
#include <string.h>

#define FM_PERIOD           (144ull * S32_CPU_CLOCK / S32_SOUND_CLOCK)     /* board cycles a YM3438 sample takes */
#define PCM_PERIOD          (224ull * S32_CPU_CLOCK / S32_MULTIPCM_CLOCK)  /* ... and a MultiPCM one */
#define NO_TIMER            UINT64_MAX
#define STACK_START         0xFD00u                                     /* the Z80's stack, FD00-FDFF: not in the hash */
#define STACK_END           0xFE00u

/* The samples a chip has made and the frame has not taken yet: its two outputs, from sample 'first' on */
typedef struct sample_buffer
{
	int32_t *data;
	size_t count;           /* values (two a sample) */
	size_t capacity;
	uint64_t first;
} sample_buffer;

static struct
{
	s32_fm fm;
	uint64_t fm_samples;                /* made so far */
	uint64_t deadline[2];               /* when its timers run out, board cycles */
	uint64_t busy_until;
	sample_buffer fm_buffer;
	multipcm pcm;
	uint64_t pcm_samples;
	sample_buffer pcm_buffer;
	uint64_t override;                  /* while a timer runs out: its own time */
	uint64_t frame_hash;
	int32_t *frame[2];                  /* the frame's samples, for the mix */
	size_t frame_counts[2];
	size_t frame_capacity[2];
	int16_t *mix;
	size_t mix_capacity;
	size_t mix_frames;
} sound = { .override = NO_TIMER };

uint64_t sound_cpu_now(void);
void sound_cpu_deadline_changed(void);

static uint64_t now(void)
{
	return sound.override != NO_TIMER ? sound.override : sound_cpu_now();
}

/* board cycles 'clocks' of the YM3438 (which runs on the Z80's clock) take, rounded up */
static uint64_t fm_span(uint64_t clocks)
{
#if S32_CPU_CLOCK * 2ull == S32_SOUND_CLOCK * 5ull
	/* (the same value without a 64-bit division, a library call on the Dreamcast's SH4: this runs for
	   every YM3438 write and timer load, a couple of hundred times a frame) */
	return (clocks * 5u + 1u) >> 1;
#else
	return (clocks * S32_CPU_CLOCK + S32_SOUND_CLOCK - 1) / S32_SOUND_CLOCK;
#endif
}

/* the earlier of the two timers' ends, kept for sound_cpu.c's z80_block, which runs 5,000 times a frame
   and only needs to come here when a timer is due */
uint64_t sound_chips_next_deadline = NO_TIMER;
static void deadlines_changed(void);

#if !defined(S32_FM_MUTE) || !defined(__PPU__)
static void append(sample_buffer *buffer, int32_t first, int32_t second)
{
	if (buffer->count + 2 > buffer->capacity)
	{
		buffer->capacity = buffer->capacity ? buffer->capacity * 2 : 4096;
		buffer->data = (int32_t *)realloc(buffer->data, buffer->capacity * sizeof(int32_t));
	}
	buffer->data[buffer->count++] = first;
	buffer->data[buffer->count++] = second;
}
#endif

static void append_block(sample_buffer *buffer, const int32_t *first, const int32_t *second, int count)
{
	const size_t needed = buffer->count + (size_t)count * 2u;

	if (needed > buffer->capacity)
	{
		size_t capacity = buffer->capacity ? buffer->capacity : 4096u;
		while (capacity < needed)
			capacity *= 2u;
		buffer->capacity = capacity;
		buffer->data = (int32_t *)realloc(buffer->data, capacity * sizeof(int32_t));
	}
	int32_t *dst = buffer->data + buffer->count;
	for (int i = 0; i < count; i++)
	{
		dst[i * 2] = first[i];
		dst[i * 2 + 1] = second[i];
	}
	buffer->count = needed;
}

static void sync_pcm_banks(void)
{
	if (!s32_board.pcm_rom)
	{
		sound.pcm.banks[0] = NULL;
		return;
	}
	const uint8_t *rom = s32_board.pcm_rom;
	const uint32_t bank0 = ((uint32_t)(s32_board.pcm_bank & 7u) * 0x80000u) % S32_PCM_ROM_SIZE;
	const uint32_t bank1 = ((uint32_t)((s32_board.pcm_bank >> 3) & 7u) * 0x80000u) % S32_PCM_ROM_SIZE;
	sound.pcm.banks[0] = rom;
	sound.pcm.banks[1] = rom + 0x80000u;
	sound.pcm.banks[2] = rom + bank0;
	sound.pcm.banks[3] = rom + bank1;
}

/* ---- the YM3438 ---- */

static void fm_catch_up(uint64_t time)
{
	const uint64_t due = (time + FM_PERIOD - 1) / FM_PERIOD;
#if defined(S32_FM_MUTE) && defined(__PPU__)
	if (sound.fm_samples < due)
		sound.fm_samples = due;
#else
	int32_t out[2];

	while (sound.fm_samples < due)
	{
#ifdef S32_FM_MUTE
		/* (PS3 port: the FM chip never sounds in this game — attract 600 + race 4000 frames
		   hash-identical muted; the chip's registers, timers and busy times run as ever,
		   only the samples are not made) */
		out[0] = out[1] = 0;
#else
		s32_fm_generate(&sound.fm, out);
#endif
		append(&sound.fm_buffer, out[0], out[1]);
		sound.fm_samples++;
	}
#endif
}

static void fm_set_timer(void *opaque, int timer, int32_t clocks)
{
	(void)opaque;
	sound.deadline[timer] = clocks < 0 ? NO_TIMER : now() + fm_span((uint64_t)clocks);
	deadlines_changed();
}

static void fm_update_irq(void *opaque, bool asserted)
{
	(void)opaque;
	if (asserted)
		s32_sound_signal_irq(S32_SOUND_IRQ_FM);
	else
		s32_sound_clear_irq(S32_SOUND_IRQ_FM);
}

static void fm_set_busy_end(void *opaque, uint32_t clocks)
{
	(void)opaque;
	sound.busy_until = now() + fm_span(clocks);
}

static bool fm_is_busy(void *opaque)
{
	(void)opaque;
	return now() < sound.busy_until;
}

static uint64_t fm_next_timer(void)
{
	return sound.deadline[0] < sound.deadline[1] ? sound.deadline[0] : sound.deadline[1];
}

static void deadlines_changed(void)
{
	sound_chips_next_deadline = fm_next_timer();
	sound_cpu_deadline_changed();
}

/* (for sound_cpu.c's idle skip) the board time until which the chips change nothing the Z80 can read by
   themselves: the next timer to run out; and whether the YM3438's busy flag is still up at 'time' */
uint64_t sound_chips_quiet_until(void) { return fm_next_timer(); }
bool sound_chips_busy_at(uint64_t time) { return time < sound.busy_until; }

void sound_chips_timers_due(uint64_t time)
{
	/* the timers due by 'time', in the order they run out */
	while (fm_next_timer() <= time)
	{
		const int timer = sound.deadline[0] <= sound.deadline[1] ? 0 : 1;
		const uint64_t when = sound.deadline[timer];

		sound.deadline[timer] = NO_TIMER;
		deadlines_changed();
		fm_catch_up(when);
		sound.override = when;
		s32_fm_timer_expired(&sound.fm, timer);
		sound.override = NO_TIMER;
	}
}

static uint8_t fm_read(int offset)
{
	return s32_fm_read(&sound.fm, offset);
}

static void fm_write(int offset, uint8_t data)
{
	fm_catch_up(now());
	s32_fm_write(&sound.fm, offset, data);
}

/* ---- the MultiPCM ---- */

static void pcm_catch_up(uint64_t time)
{
	const uint64_t due = (time + PCM_PERIOD - 1) / PCM_PERIOD;
	int32_t first[256];
	int32_t second[256];

	sync_pcm_banks();
	while (sound.pcm_samples < due)
	{
		const int count = due - sound.pcm_samples > 256 ? 256 : (int)(due - sound.pcm_samples);

		multipcm_generate(&sound.pcm, first, second, count);
		append_block(&sound.pcm_buffer, first, second, count);
		sound.pcm_samples += (uint64_t)count;
	}
}

static uint8_t pcm_read(int offset)
{
	(void)offset;
	return multipcm_read(&sound.pcm);
}

static void pcm_write(int offset, uint8_t data)
{
	pcm_catch_up(now());
	multipcm_write(&sound.pcm, offset, data);
}

void sound_chips_pcm_banks_changing(void)
{
	pcm_catch_up(now());
}

/* ---- frames ---- */

static uint64_t hash_bytes(const void *data, size_t size, uint64_t hash)
{
	const uint8_t *bytes = (const uint8_t *)data;

	for (size_t index = 0; index < size; index++)
		hash = (hash ^ bytes[index]) * 0x100000001b3ull;
	return hash;
}

/* 32-bit samples hashed by their bytes low first, as the PC holds them, on a processor of either order */
static uint64_t hash_samples(const int32_t *samples, size_t count, uint64_t hash)
{
	for (size_t index = 0; index < count; index++)
		for (int shift = 0; shift < 32; shift += 8)
			hash = (hash ^ (uint8_t)((uint32_t)samples[index] >> shift)) * 0x100000001b3ull;
	return hash;
}

/* the samples before sample number 'due': hashed and moved to the frame's list 'which' */
static uint64_t take(sample_buffer *buffer, uint64_t due, uint64_t hash, int which)
{
	size_t values = (size_t)(due - buffer->first) * 2;

	if (values > buffer->count)
		values = buffer->count;
	if (values > sound.frame_capacity[which])
	{
		sound.frame_capacity[which] = values;
		sound.frame[which] = (int32_t *)realloc(sound.frame[which], values * sizeof(int32_t));
	}
	if (values)
		memcpy(sound.frame[which], buffer->data, values * sizeof(int32_t));
	sound.frame_counts[which] = values;
	memmove(buffer->data, buffer->data + values, (buffer->count - values) * sizeof(int32_t));
	buffer->count -= values;
	buffer->first += values / 2;
#ifdef __PPU__
	(void)hash_samples;
	return hash;
#else
	return hash_samples(sound.frame[which], values, hash);
#endif
}

static int16_t clamp16(double value)
{
	return (int16_t)(value < -32768.0 ? -32768.0 : (value > 32767.0 ? 32767.0 : value));
}

/* The mix at the YM3438's rate: the MultiPCM's latest sample at each of its samples' start; each chip's
   second output goes to the left speaker, its first to the right one (MAME's routes) */
static void mix(void)
{
	const size_t frames = sound.frame_counts[0] / 2;
	const size_t pcm_frames = sound.frame_counts[1] / 2;

	if (frames * 2 > sound.mix_capacity)
	{
		sound.mix_capacity = frames * 2;
		sound.mix = (int16_t *)realloc(sound.mix, sound.mix_capacity * sizeof(int16_t));
	}
#if defined(S32_FM_MUTE) && defined(__PPU__)
	(void)clamp16;
	if (!pcm_frames || !frames)
	{
		if (frames)
			memset(sound.mix, 0, frames * 2 * sizeof(int16_t));
		sound.mix_frames = frames;
		return;
	}
	{
		const int32_t *pcm = sound.frame[1];
		int16_t *out = sound.mix;
		const size_t max_at = pcm_frames - 1;
		for (size_t index = 0; index < frames; index++)
		{
			size_t at = (index * pcm_frames) / frames;
			if (at > max_at)
				at = max_at;
			/* output = 1 - side: left speaker = pcm[1], right speaker = pcm[0];
			   multipcm outputs are already clamped to [-32768, 32767], so 0.35 * val never overflows int16_t */
			out[index * 2 + 0] = (int16_t)(0.35 * pcm[at * 2 + 1]);
			out[index * 2 + 1] = (int16_t)(0.35 * pcm[at * 2 + 0]);
		}
	}
#else
	for (size_t index = 0; index < frames; index++)
	{
		size_t at = 0;

		if (pcm_frames)
		{
			at = index * pcm_frames / (frames ? frames : 1);
			if (at > pcm_frames - 1)
				at = pcm_frames - 1;
		}
		for (int side = 0; side < 2; side++)
		{
			const int output = 1 - side;
			const double fm_part = 0.15 * sound.frame[0][index * 2 + (size_t)output];
			const double pcm_part = pcm_frames ? 0.35 * sound.frame[1][at * 2 + (size_t)output] : 0.0;

			sound.mix[index * 2 + (size_t)side] = clamp16(fm_part + pcm_part);
		}
	}
#endif
	sound.mix_frames = frames;
}

void sound_chips_end_frame(uint64_t time)
{
	uint64_t hash = 0xcbf29ce484222325ull;

	fm_catch_up(time);
	pcm_catch_up(time);
#if defined(S32_FM_MUTE) && defined(__PPU__)
	{
		const uint64_t fm_due = (time + FM_PERIOD - 1) / FM_PERIOD;
		const size_t fm_frames = fm_due > sound.fm_buffer.first ? (size_t)(fm_due - sound.fm_buffer.first) : 0;
		sound.fm_buffer.first += fm_frames;
		sound.frame_counts[0] = fm_frames * 2;
	}
#else
	hash = take(&sound.fm_buffer, (time + FM_PERIOD - 1) / FM_PERIOD, hash, 0);
#endif
	sound.frame_hash = take(&sound.pcm_buffer, (time + PCM_PERIOD - 1) / PCM_PERIOD, hash, 1);
	mix();
}

uint64_t sound_chips_frame_hash(void)
{
	return sound.frame_hash;
}

uint64_t sound_board_state_hash(void)
{
	const uint8_t *ram = s32_order_v70(s32_board.shared_ram);    /* (as the Z80 holds it: s32/byte_order.h) */
	uint64_t hash = 0xcbf29ce484222325ull;

	hash = hash_bytes(ram, STACK_START - 0xE000u, hash);
	return hash_bytes(ram + (STACK_END - 0xE000u), 0x10000u - STACK_END, hash);
}

const int32_t *sound_chips_frame_samples(int chip, size_t *count)
{
	if (count)
		*count = sound.frame_counts[chip & 1] / 2;
	return sound.frame[chip & 1];
}

const int16_t *sound_chips_frame_mix(size_t *frames)
{
	if (frames)
		*frames = sound.mix_frames;
	return sound.mix;
}

uint32_t sound_chips_mix_rate(void)
{
	return S32_SOUND_CLOCK / 144;
}

void sound_chips_attach(void)
{
	memset(&sound.fm, 0, sizeof(sound.fm));
	sound.deadline[0] = sound.deadline[1] = NO_TIMER;
	deadlines_changed();
	sound.fm.host = NULL;
	sound.fm.set_timer = fm_set_timer;
	sound.fm.update_irq = fm_update_irq;
	sound.fm.set_busy_end = fm_set_busy_end;
	sound.fm.is_busy = fm_is_busy;
	s32_fm_init(&sound.fm);
	multipcm_init(&sound.pcm, S32_MULTIPCM_CLOCK, s32_pcm_sample_read);
	multipcm_reset(&sound.pcm);
	sync_pcm_banks();
	sound.fm_samples = sound.pcm_samples = 0;
	sound.fm_buffer.first = sound.pcm_buffer.first = 0;
	sound.fm_buffer.count = sound.pcm_buffer.count = 0;
	sound.frame_counts[0] = sound.frame_counts[1] = 0;
	sound.mix_frames = 0;
	s32_board.chips.fm_read = fm_read;
	s32_board.chips.fm_write = fm_write;
	s32_board.chips.pcm_read = pcm_read;
	s32_board.chips.pcm_write = pcm_write;
}
