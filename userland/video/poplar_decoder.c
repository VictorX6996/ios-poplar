/*
 * iOS's H.264 and HEVC decoder on the phone's video chip: a plug-in for VideoToolbox in mediaserverd, over /dev/poplar-video
 * (bsd/dev/sweet_poplar_video.c). It is registered for 'avc1' and 'hvc1' with a higher rating than Apple's H264SW and
 * VCPHEVC, so it is asked first.
 *
 * Each decoder has one of Apple's inside, which is told of everything (properties, session, pixel buffers). The chip takes one
 * video at a time, 8 bits 4:2:0 without interlacing up to 1920x1088; Apple's decodes the rest, and goes on from the next
 * picture that needs no other when the chip fails. A video that gets no frames for a while gives the chip up, at once when
 * another wants it; it keeps the H.264 since the last picture that needs no other, and has that decoded again, unseen, when
 * it goes on. VideoToolbox gets each frame back exactly once, in the order of decoding.
 *
 * The tables are those of iOS 16.7's CoreMedia and VideoToolbox, as TestIPBVideoDecoder and H264SW have them.
 */
#ifndef DECODER_TEST
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include "sweet_poplar_video.h"
#endif
#include "poplar_chip.h"

extern void poplar_decoder_register(void);

#define SAY(...) do { if (__atomic_fetch_add(&said, 1, __ATOMIC_RELAXED) < 400) { \
	fprintf(stderr, "poplar-why: [10C.63] video: " __VA_ARGS__); } } while (0)
static uint32_t said;

#define IN_CHIP                 4u      /* frames under way at most */
#define STALL_MS                1000u   /* a frame that takes longer does not come */
#define BUSY_MS                 2000u   /* how often a video that Apple's decodes asks again for the chip */
#define LEADING_MS              300u    /* a leading picture that takes longer was left out */
#define PARK_MS                 300000u /* a video without frames for so long gives the chip up: going on takes over a second then */
#define PARK_DARK_MS            15000u  /* ... and after so long with the screen off */
#define YIELD_MS                500u    /* and after so long when another one wants it */
#define WANT_MS                 1200u   /* how long that one waits at most; half of it for one that is playing */
#define CLAIM_MS                700u    /* an encoder waits so long at most for a picture that needs no other */
#define KEPT                    900u    /* pictures and bytes kept for going on */
#define KEPT_BYTES              (16u << 20)
#define FAILURES                3u      /* so many, and the chip is left alone until mediaserverd starts anew */

enum { DECODE_ASYNCHRONOUS = 1, DECODE_NO_OUTPUT = 2 };
enum { INFO_ASYNCHRONOUS = 1, INFO_DROPPED = 2 };

typedef const void *object_ref;         /* a CMBaseObject: a decoder; or a decoder's session */

struct base_class {
	uint64_t version, storage;
	const void *none;
	OSStatus (*invalidate)(object_ref);
	void (*finalize)(object_ref);
	CFStringRef (*describe)(object_ref);
	OSStatus (*copy_property)(object_ref, CFStringRef, CFAllocatorRef, void *);
	OSStatus (*set_property)(object_ref, CFStringRef, CFTypeRef);
	const void *rest[3];
};

struct decoder_class {
	uint64_t version;
	OSStatus (*start)(object_ref, object_ref session, CMVideoFormatDescriptionRef);
	OSStatus (*decode)(object_ref, object_ref frame, CMSampleBufferRef, uint32_t flags, uint32_t *info);
	OSStatus (*copy_supported)(object_ref, CFDictionaryRef *);
	OSStatus (*set_properties)(object_ref, CFDictionaryRef);
	OSStatus (*copy_serializable)(object_ref, CFDictionaryRef *);
	Boolean (*can_accept)(object_ref, CMFormatDescriptionRef);
	OSStatus (*finish)(object_ref);
	const void *rest[6];
};

struct decoder_table {
	const void *protocols;
	const struct base_class *base;
	const struct decoder_class *decoder;
};

typedef OSStatus (*create_fn)(uint32_t codec, CFAllocatorRef, object_ref *);

/* What is not in the public headers. */
static struct {
	OSStatus (*enlist)(uint32_t codec, CFDictionaryRef, create_fn);
	OSStatus (*select)(uint32_t codec, CFAllocatorRef, CFDictionaryRef, object_ref *);
	size_t (*class_id)(void);
	OSStatus (*emit)(object_ref session, object_ref frame, OSStatus, uint32_t info, CVImageBufferRef);
	CVPixelBufferPoolRef (*pool)(object_ref session);
	OSStatus (*create)(CFAllocatorRef, const struct decoder_table *, size_t class_id, object_ref *);
	void *(*storage)(object_ref);
	const struct decoder_table *(*table)(object_ref);
	CVReturn (*pool_buffer)(CFAllocatorRef, CVPixelBufferPoolRef, CVPixelBufferRef *);
	CVReturn (*lock)(CVPixelBufferRef, uint64_t);
	CVReturn (*unlock)(CVPixelBufferRef, uint64_t);
	void *(*plane)(CVPixelBufferRef, size_t);
	size_t (*plane_row)(CVPixelBufferRef, size_t);
	size_t (*width)(CVPixelBufferRef);
	size_t (*height)(CVPixelBufferRef);
	uint32_t (*format)(CVPixelBufferRef);
	void *(*surface)(CVPixelBufferRef);             /* (these two may be missing) */
	uint32_t (*surface_id)(void *);
} vt;

struct frame {
	object_ref frame;
	CMSampleBufferRef sample;
	uint8_t *h264;
	uint32_t size, flags;
	uint64_t number, since;
	bool sync;
	bool anew;                              /* what was before it is gone: a jump */
	bool leading;                           /* HEVC: may need pictures from before the last one that needs no other */
};

enum way { APPLES, CHIP, BROKEN };      /* BROKEN: Apple's from the next frame that needs no other */

struct decoder {
	pthread_mutex_t lock;
	pthread_cond_t changed;
	pthread_t thread;
	object_ref session, inner;
	CMVideoFormatDescriptionRef format;
	enum way way;
	/* silent: the decoder is gone, and so is the session */
	bool suited, busy, worker, quit, silent, gone, opened, held;
	bool anew;                              /* Apple's has not heard of the format that the chip went on with */
	int device;
	uint32_t codec;                         /* 'avc1' or 'hvc1' */
	uint32_t width, height;                 /* as coded */
	uint64_t next, asked, heard;            /* frame number; when the chip was asked for; when it last gave something */
	struct frame waiting[IN_CHIP], under_way[IN_CHIP];
	/* the worker's own: what the chip has been given since the last picture that needs no other */
	struct kept {
		uint8_t *h264;
		uint32_t size;
		uint64_t number;
		bool leading;
	} *kept;
	uint32_t keeps, kept_bytes;
	bool fresh;                             /* the chip has had no picture yet */
	bool skipping;                          /* it began at the last one that needs no other: no leading ones */
	bool lost;                              /* that was too much to keep */
	bool parked;                            /* the chip was given up in the middle of the video */
	uint32_t waits, flies;
	CVPixelBufferRef spare;
	uint64_t start, first_ms, copied_us;
	uint32_t pictures, dropped;
};

static struct {
	pthread_mutex_t lock;
	pthread_cond_t changed;
	uint32_t closing, failures[2], sessions, wanted;
	bool off[2], held;                      /* H.264, HEVC */
	bool coder;                             /* the one that holds it is an encoder: it keeps it */
	uint64_t claimed;                       /* since when an encoder waits for it; 0: none does */
	uint64_t last;                          /* when the one that holds it last had a frame */
} chip = { .lock = PTHREAD_MUTEX_INITIALIZER, .changed = PTHREAD_COND_INITIALIZER };

static _Thread_local bool inside;       /* Apple's decoder is being asked for: ours says no */

static uint64_t
ms_now(void)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return (uint64_t)now.tv_sec * 1000 + (uint64_t)now.tv_nsec / 1000000;
}

static bool
is_hevc(const struct decoder *d)
{
	return d->codec == 'hvc1';
}

static const char *
name_of(const struct decoder *d)
{
	return is_hevc(d) ? "HEVC" : "H.264";
}

/* ---- the H.264 and the HEVC ---- */

struct bits {
	const uint8_t *at;
	size_t size, bit;
	bool bad;
};

static uint32_t
bit(struct bits *b)
{
	if (b->bit >= b->size * 8) {
		b->bad = true;
		return 0;
	}
	uint32_t value = b->at[b->bit / 8] >> (7 - b->bit % 8) & 1;
	b->bit++;
	return value;
}

static uint32_t
bits(struct bits *b, uint32_t count)
{
	uint32_t value = 0;

	while (count-- != 0) {
		value = value << 1 | bit(b);
	}
	return value;
}

static uint32_t
golomb(struct bits *b)
{
	uint32_t zeros = 0;

	while (bit(b) == 0) {
		if (b->bad || ++zeros > 31) {
			b->bad = true;
			return 0;
		}
	}
	return (1u << zeros) - 1 + bits(b, zeros);
}

static int32_t
golomb_signed(struct bits *b)
{
	uint32_t value = golomb(b);

	return value & 1 ? (int32_t)(value / 2 + 1) : -(int32_t)(value / 2);
}

/* A parameter set without the `skip' bytes of its header and without the 3s that keep start codes out of it. */
static size_t
plain(const uint8_t *from, size_t size, size_t skip, uint8_t *to, size_t room)
{
	size_t n = 0;

	for (size_t i = skip, zeros = 0; i < size && n < room; i++) {
		if (zeros >= 2 && from[i] == 3) {
			zeros = 0;
			continue;
		}
		zeros = from[i] == 0 ? zeros + 1 : 0;
		to[n++] = from[i];
	}
	return n;
}

static OSStatus
set_get(CMFormatDescriptionRef format, size_t i, const uint8_t **set, size_t *size, size_t *sets, int *length)
{
	if (CMFormatDescriptionGetMediaSubType(format) == 'hvc1') {
		return CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(format, i, set, size, sets, length);
	}
	return CMVideoFormatDescriptionGetH264ParameterSetAtIndex(format, i, set, size, sets, length);
}

/* The size of the coded pictures. False: nothing for the chip. */
static bool
sps_read(const uint8_t *sps, size_t size, uint32_t *width, uint32_t *height, uint32_t *cut_right, uint32_t *cut_bottom)
{
	uint8_t text[512];
	struct bits b = { .at = text, .size = plain(sps, size, 1, text, sizeof(text)) };
	uint32_t profile = bits(&b, 8), cut_left = 0, cut_top = 0;

	(void)bits(&b, 16);
	(void)golomb(&b);
	if (size == 0 || (sps[0] & 0x1f) != 7 || (profile != 66 && profile != 77 && profile != 100)) {
		return false;
	}
	if (profile == 100) {
		if (golomb(&b) != 1 || golomb(&b) != 0 || golomb(&b) != 0 || bit(&b) != 0) {
			return false;           /* not 4:2:0, not 8 bits, or kept as it is */
		}
		if (bit(&b)) {
			for (uint32_t list = 0; list < 8; list++) {
				int32_t last = 8, next = 8;
				if (!bit(&b)) {
					continue;
				}
				for (uint32_t i = 0; i < (list < 6 ? 16u : 64u); i++) {
					if (next != 0) {
						next = (last + golomb_signed(&b)) & 0xff;
					}
					last = next == 0 ? last : next;
				}
			}
		}
	}
	(void)golomb(&b);
	uint32_t order = golomb(&b);
	if (order == 0) {
		(void)golomb(&b);
	} else if (order == 1) {
		(void)bit(&b);
		(void)golomb(&b);
		(void)golomb(&b);
		uint32_t cycle = golomb(&b);
		if (cycle > 255) {
			return false;
		}
		while (cycle-- != 0) {
			(void)golomb(&b);
		}
	}
	(void)golomb(&b);
	(void)bit(&b);
	uint32_t across = golomb(&b), down = golomb(&b);
	bool whole_frames = bit(&b);
	(void)bit(&b);
	*cut_right = *cut_bottom = 0;
	if (bit(&b)) {
		cut_left = golomb(&b);
		*cut_right = golomb(&b) * 2;
		cut_top = golomb(&b);
		*cut_bottom = golomb(&b) * 2;
	}
	if (b.bad || !whole_frames || across > 119 || down > 119 || (across + 1) * (down + 1) > 8160 || cut_left != 0 || cut_top != 0) {
		return false;
	}
	*width = (across + 1) * 16;
	*height = (down + 1) * 16;
	return *width >= 64 && *height >= 64 && *cut_right < *width && *cut_bottom < *height;
}

/* The same of HEVC: Main profile, or Main 10 with 8 bits after all. */
static bool
hevc_sps_read(const uint8_t *sps, size_t size, uint32_t *width, uint32_t *height, uint32_t *cut_right, uint32_t *cut_bottom)
{
	uint8_t text[512];
	struct bits b = { .at = text, .size = plain(sps, size, 2, text, sizeof(text)) };
	uint32_t layers, profile, cut_left = 0, cut_top = 0, has = 0;

	if (size < 3 || (sps[0] >> 1 & 0x3f) != 33) {
		return false;
	}
	(void)bits(&b, 4);
	layers = bits(&b, 3);
	(void)bits(&b, 1 + 3);
	profile = bits(&b, 5);
	(void)bits(&b, 32);
	(void)bits(&b, 32);
	(void)bits(&b, 16 + 8);
	if (profile != 1 && profile != 2) {
		return false;
	}
	for (uint32_t i = 0; i < layers; i++) {
		has |= bits(&b, 2) << 2 * i;
	}
	for (uint32_t i = layers; layers != 0 && i < 8; i++) {
		(void)bits(&b, 2);
	}
	for (uint32_t i = 0; i < layers; i++) {
		b.bit += (has >> 2 * i & 2 ? 88 : 0) + (has >> 2 * i & 1 ? 8 : 0);
	}
	(void)golomb(&b);
	if (golomb(&b) != 1) {
		return false;                   /* not 4:2:0 */
	}
	*width = golomb(&b);
	*height = golomb(&b);
	*cut_right = *cut_bottom = 0;
	if (bit(&b)) {
		cut_left = golomb(&b);
		*cut_right = golomb(&b) * 2;
		cut_top = golomb(&b);
		*cut_bottom = golomb(&b) * 2;
	}
	if (golomb(&b) != 0 || golomb(&b) != 0 || b.bad || cut_left != 0 || cut_top != 0) {
		return false;                   /* not 8 bits */
	}
	return *width >= 64 && *height >= 64 && *width <= 1920 && *height <= 1920 && ((*width | *height) & 7) == 0 &&
	    ((*width + 15) / 16) * ((*height + 15) / 16) <= 8160 && *cut_right < *width && *cut_bottom < *height;
}

static bool
hevc_suits(CMFormatDescriptionRef format, uint32_t *width, uint32_t *height)
{
	size_t sets = 0, size = 0;
	int length = 0;
	const uint8_t *set = NULL;
	uint32_t right = 0, bottom = 0, found = 0;

	if (set_get(format, 0, &set, &size, &sets, &length) != 0 || (length != 1 && length != 2 && length != 4)) {
		return false;
	}
	for (size_t i = 0; i < sets; i++) {
		if (set_get(format, i, &set, &size, NULL, NULL) != 0 || size < 2) {
			return false;
		}
		if ((set[0] >> 1 & 0x3f) == 33 && (found++ != 0 || !hevc_sps_read(set, size, width, height, &right, &bottom))) {
			return false;
		}
	}
	CMVideoDimensions shown = CMVideoFormatDescriptionGetDimensions(format);
	return found == 1 && shown.width > 0 && shown.height > 0 && (uint32_t)shown.width == *width - right &&
	    (uint32_t)shown.height == *height - bottom;
}

/* Is this a video for the chip? */
static bool
format_suits(uint32_t codec, CMFormatDescriptionRef format, uint32_t *width, uint32_t *height)
{
	const uint8_t *set = NULL;
	size_t size = 0, sets = 0;
	int length = 0;
	uint32_t right, bottom;
	CMVideoDimensions shown;

	if (format == NULL || CMFormatDescriptionGetMediaSubType(format) != codec) {
		return false;
	}
	if (codec == 'hvc1') {
		return hevc_suits(format, width, height);
	}
	if (set_get(format, 0, &set, &size, &sets, &length) != 0 || set == NULL ||
	    (length != 1 && length != 2 && length != 4) || !sps_read(set, size, width, height, &right, &bottom)) {
		return false;
	}
	shown = CMVideoFormatDescriptionGetDimensions(format);
	if (shown.width <= 0 || shown.height <= 0 || (uint32_t)shown.width != *width - right || (uint32_t)shown.height != *height - bottom) {
		return false;
	}
	for (size_t i = 1; i < sets; i++) {
		uint8_t text[256];
		if (set_get(format, i, &set, &size, NULL, NULL) != 0 || size == 0) {
			return false;
		}
		if ((set[0] & 0x1f) == 7) {
			return false;           /* more than one kind of picture */
		}
		if ((set[0] & 0x1f) == 8) {
			struct bits b = { .at = text, .size = plain(set, size, 1, text, sizeof(text)) };
			(void)golomb(&b);
			(void)golomb(&b);
			(void)bits(&b, 2);
			if (golomb(&b) != 0 || b.bad) {
				return false;   /* slice groups */
			}
		}
	}
	return true;
}

/* HEVC says itself what kind of picture it is. */
static void
hevc_look(struct frame *f)
{
	CMFormatDescriptionRef format = CMSampleBufferGetFormatDescription(f->sample);
	CMBlockBufferRef block = CMSampleBufferGetDataBuffer(f->sample);
	size_t size = block != NULL ? CMBlockBufferGetDataLength(block) : 0;
	const uint8_t *set;
	size_t set_size;
	int length = 0;

	f->sync = false;
	if (format == NULL || set_get(format, 0, &set, &set_size, NULL, &length) != 0 || length < 1 || length > 4) {
		return;
	}
	for (size_t at = 0; at + (size_t)length < size;) {
		uint8_t head[5] = { 0 };
		size_t part = 0;
		if (CMBlockBufferCopyDataBytes(block, at, (size_t)length + 1, head) != 0) {
			return;
		}
		for (int i = 0; i < length; i++) {
			part = part << 8 | head[i];
		}
		uint32_t type = head[length] >> 1 & 0x3f;
		if (part != 0 && type < 32) {
			f->sync = type >= 16 && type <= 23;
			f->leading = type == 8 || type == 9;    /* RASL */
			return;
		}
		if (part > size - at - (size_t)length) {
			return;
		}
		at += (size_t)length + part;
	}
}

static bool
is_sync(CMSampleBufferRef sample)
{
	CFArrayRef all = CMSampleBufferGetSampleAttachmentsArray(sample, false);
	CFDictionaryRef first = all != NULL && CFArrayGetCount(all) > 0 ? CFArrayGetValueAtIndex(all, 0) : NULL;

	return first == NULL || CFDictionaryGetValue(first, kCMSampleAttachmentKey_NotSync) != kCFBooleanTrue;
}

/* The picture's H.264 with start codes, after the parameter sets where it needs no other picture. */
static bool
h264_make(struct frame *f)
{
	static const uint8_t start[4] = { 0, 0, 0, 1 };
	CMFormatDescriptionRef format = CMSampleBufferGetFormatDescription(f->sample);
	CMBlockBufferRef block = CMSampleBufferGetDataBuffer(f->sample);
	size_t size = block != NULL ? CMBlockBufferGetDataLength(block) : 0, sets = 0, before = 0, set_size = 0, n = 0;
	const uint8_t *set = NULL;
	int length = 0;

	if (format == NULL || size == 0 || size > 8u << 20 ||
	    set_get(format, 0, &set, &set_size, &sets, &length) != 0 || length <= 0) {
		return false;
	}
	for (size_t i = 0; f->sync && i < sets; i++) {
		if (set_get(format, i, &set, &set_size, NULL, NULL) != 0) {
			return false;
		}
		before += 4 + set_size;
	}
	/* a start code may be longer than the length it takes the place of */
	uint8_t *raw = malloc(size), *to = malloc(before + size + (length < 4 ? (4 - (size_t)length) * (size / ((size_t)length + 1) + 1) : 0));
	bool good = raw != NULL && to != NULL && CMBlockBufferCopyDataBytes(block, 0, size, raw) == 0;
	for (size_t i = 0; good && before != 0 && i < sets; i++) {
		good = set_get(format, i, &set, &set_size, NULL, NULL) == 0 &&
		    n + 4 + set_size <= before;
		if (good) {
			memcpy(to + n, start, 4);
			memcpy(to + n + 4, set, set_size);
			n += 4 + set_size;
		}
	}
	for (size_t at = 0; good && at < size;) {
		size_t part = 0;
		if (size - at < (size_t)length) {
			good = false;
			break;
		}
		for (int i = 0; i < length; i++) {
			part = part << 8 | raw[at++];
		}
		good = part <= size - at;
		if (good && part != 0) {
			memcpy(to + n, start, 4);
			memcpy(to + n + 4, raw + at, part);
			n += 4 + part;
			at += part;
		}
	}
	free(raw);
	if (!good || n == 0) {
		free(to);
		return false;
	}
	f->h264 = to;
	f->size = (uint32_t)n;
	return true;
}

/* ---- the chip's side: a thread for each decoder that uses it ---- */

static const struct decoder_class *
inner_class(const struct decoder *d)
{
	return vt.table(d->inner)->decoder;
}

static void
frame_forget(struct frame *f)
{
	free(f->h264);
	if (f->sample != NULL) {
		CFRelease(f->sample);
	}
	memset(f, 0, sizeof(*f));
}

/*
 * Apple's HEVC decoder writes what it did to `info` without a look at the pointer: the worker, who has nobody to tell it to,
 * gave none, and mediaserverd ended, with the screen recording it had at work (Stage 10C.66's log).
 */
static OSStatus
apples_decode(struct decoder *d, object_ref frame, CMSampleBufferRef sample, uint32_t flags, uint32_t *info)
{
	uint32_t unheard = 0;

	if (d->anew) {
		d->anew = false;
		(void)inner_class(d)->start(d->inner, d->session, CMSampleBufferGetFormatDescription(sample));
	}
	return inner_class(d)->decode(d->inner, frame, sample, flags, info != NULL ? info : &unheard);
}

/* Not under the lock: what VideoToolbox does with it may lead back here. */
static void
frame_drop(struct decoder *d, struct frame *f)
{
	d->dropped++;
	if (!d->silent) {
		(void)vt.emit(d->session, f->frame, 0, INFO_ASYNCHRONOUS | INFO_DROPPED, NULL);
	}
	frame_forget(f);
}

/* The oldest of a list, taken out of it; only the worker does that. */
static bool
frame_next(struct decoder *d, struct frame *list, uint32_t *count, struct frame *to)
{
	pthread_mutex_lock(&d->lock);
	bool any = *count != 0;
	if (any) {
		*to = list[0];
		(*count)--;
		memmove(&list[0], &list[1], *count * sizeof(list[0]));
	}
	pthread_mutex_unlock(&d->lock);
	return any;
}

/* After frame_next() and once VideoToolbox has the frame: who waits for room, or for this frame, goes on. */
static void
frame_done(struct decoder *d, uint64_t number)
{
	pthread_mutex_lock(&d->lock);
	if (d->heard < number) {
		d->heard = number;
	}
	pthread_cond_broadcast(&d->changed);
	pthread_mutex_unlock(&d->lock);
}

static void
kept_forget(struct decoder *d)
{
	while (d->keeps != 0) {
		free(d->kept[--d->keeps].h264);
	}
	d->kept_bytes = 0;
}

/* Takes over the H.264. */
static void
kept_add(struct decoder *d, const struct frame *f)
{
	if (f->sync) {
		kept_forget(d);
		d->lost = false;
	}
	if (d->kept == NULL) {
		d->kept = calloc(KEPT, sizeof(*d->kept));
	}
	if (d->lost || d->kept == NULL || d->keeps == KEPT || f->size > KEPT_BYTES - d->kept_bytes) {
		kept_forget(d);
		d->lost = true;
		free(f->h264);
		return;
	}
	d->kept[d->keeps++] = (struct kept){ .h264 = f->h264, .size = f->size, .number = f->number,
	    .leading = f->leading };
	d->kept_bytes += f->size;
}

void
chip_used(void)
{
	pthread_mutex_lock(&chip.lock);
	chip.last = ms_now();
	pthread_mutex_unlock(&chip.lock);
}

/* An encoder's: it has the chip for itself, before any decoder that has it now (nothing else makes H.264 here). */
int
chip_claim(uint32_t wait)
{
	const uint64_t before = ms_now();
	int device, error;

	pthread_mutex_lock(&chip.lock);
	if (wait != 0) {
		chip.claimed = before;
	}
	chip.wanted += wait != 0;
	pthread_mutex_unlock(&chip.lock);
	for (;;) {
		device = open(POPLAR_VIDEO_DEVICE, O_RDWR | O_CLOEXEC);
		error = device < 0 ? errno : 0;
		if (error != EBUSY || ms_now() - before >= wait) {
			break;
		}
		usleep(5000);
	}
	pthread_mutex_lock(&chip.lock);
	if (wait != 0) {
		chip.wanted--;
		chip.claimed = 0;
	}
	if (device >= 0) {
		chip.held = chip.coder = true;
		chip.last = ms_now();
	}
	pthread_mutex_unlock(&chip.lock);
	errno = error;
	return device;
}

void
chip_release(int device)
{
	pthread_mutex_lock(&chip.lock);
	chip.closing++;
	chip.held = chip.coder = false;
	pthread_mutex_unlock(&chip.lock);
	close(device);
	pthread_mutex_lock(&chip.lock);
	chip.closing--;
	pthread_cond_broadcast(&chip.changed);
	pthread_mutex_unlock(&chip.lock);
}

static bool
stopping(struct decoder *d)
{
	pthread_mutex_lock(&d->lock);
	bool quit = d->quit;
	pthread_mutex_unlock(&d->lock);
	return quit;
}

static void
device_close(struct decoder *d)
{
	if (d->device < 0) {
		return;
	}
	pthread_mutex_lock(&chip.lock);
	chip.closing++;
	if (d->held) {
		d->held = chip.held = false;    /* before it is closed: right after that it may be another one's */
	}
	pthread_mutex_unlock(&chip.lock);
	uint64_t before = ms_now();
	close(d->device);
	if (d->opened) {
		SAY("%s %ux%u: %u pictures by the chip, %u dropped, the first after %llu ms, copying one %llu us; closed in %llu ms\n",
		    name_of(d), d->width, d->height, d->pictures, d->dropped, (unsigned long long)d->first_ms,
		    (unsigned long long)(d->pictures != 0 ? d->copied_us / d->pictures : 0), (unsigned long long)(ms_now() - before));
	}
	d->device = -1;
	d->opened = false;
	pthread_mutex_lock(&chip.lock);
	chip.closing--;
	pthread_cond_broadcast(&chip.changed);
	pthread_mutex_unlock(&chip.lock);
}

/* What waits goes to Apple's decoder, from the first frame on that needs no other, and so does all that follows. */
static void
apples_from_here(struct decoder *d, bool from_start)
{
	bool going = from_start;
	struct frame f;

	kept_forget(d);
	d->parked = false;

	for (;;) {
		pthread_mutex_lock(&d->lock);
		if (d->waits == 0 || d->quit) {
			d->way = going ? APPLES : BROKEN;
			pthread_cond_broadcast(&d->changed);
			pthread_mutex_unlock(&d->lock);
			return;
		}
		pthread_mutex_unlock(&d->lock);
		if (!frame_next(d, d->waiting, &d->waits, &f)) {
			continue;
		}
		uint64_t number = f.number;
		going = going || f.sync;
		if (going) {
			(void)apples_decode(d, f.frame, f.sample, f.flags, NULL);
			frame_forget(&f);
		} else {
			frame_drop(d, &f);
		}
		frame_done(d, number);
	}
}

/* The chip does not do it: each frame it has is given up. */
static void
chip_failed(struct decoder *d, const char *why, int error)
{
	struct frame f;

	pthread_mutex_lock(&chip.lock);
	bool off = ++chip.failures[is_hevc(d)] >= FAILURES;
	chip.off[is_hevc(d)] = chip.off[is_hevc(d)] || off;
	pthread_mutex_unlock(&chip.lock);
	SAY("%s %ux%u: THE CHIP FAILED: %s (errno %d), after %u pictures, %u under way; Apple's decoder goes on%s\n",
	    name_of(d), d->width, d->height, why, error, d->pictures, d->flies, off ? ", and the chip is left alone for this kind from now on" : "");
	while (frame_next(d, d->under_way, &d->flies, &f)) {
		uint64_t number = f.number;
		frame_drop(d, &f);
		frame_done(d, number);
	}
	device_close(d);
	apples_from_here(d, false);
}

/* True: the chip is ours and knows the size. */
static bool
chip_open(struct decoder *d)
{
	struct poplar_video_open size = { .codec = is_hevc(d) ? POPLAR_VIDEO_HEVC : POPLAR_VIDEO_H264,
		 .width = d->width, .height = d->height };
	uint64_t before = ms_now();
	int error = 0;

	pthread_mutex_lock(&chip.lock);
	bool never = chip.off[is_hevc(d)];
	pthread_mutex_unlock(&chip.lock);
	if (never) {
		return false;
	}
	bool wanting = false;
	for (;;) {
		d->device = open(POPLAR_VIDEO_DEVICE, O_RDWR | O_CLOEXEC);
		error = d->device < 0 ? errno : 0;
		uint64_t now = ms_now(), waited = now - before;
		/* one of ours that is just being closed is waited for, and one that has nothing to do gives it up */
		pthread_mutex_lock(&chip.lock);
		if (error == 0) {
			d->held = chip.held = true;
			chip.last = now;
		} else if (error == EBUSY && !wanting) {
			wanting = true;
			chip.wanted++;
		}
		bool hope = chip.closing != 0 ? waited < 1500 : chip.held && !chip.coder ? waited < WANT_MS / 2 ||
		    (waited < WANT_MS && now - chip.last > 100) : waited < 50;
		bool off = chip.off[is_hevc(d)];
		pthread_mutex_unlock(&chip.lock);
		if (error != EBUSY || !hope || off || stopping(d)) {
			break;
		}
		usleep(10000);
	}
	if (wanting) {
		pthread_mutex_lock(&chip.lock);
		chip.wanted--;
		pthread_mutex_unlock(&chip.lock);
	}
	if (error == 0 && ioctl(d->device, POPLAR_VIDEO_OPEN, &size) != 0) {
		error = errno;
	}
	d->busy = error == EBUSY;
	d->asked = ms_now();
	if (error != 0) {
		SAY("%s %ux%u: by Apple's decoder: the chip is %s (errno %d)\n", name_of(d), d->width, d->height,
		    d->busy ? "busy with another video" : "NOT READY", error);
		if (error == EIO || error == EPERM || error == EACCES || error == ENOENT) {
			pthread_mutex_lock(&chip.lock);
			chip.off[is_hevc(d)] = true;
			pthread_mutex_unlock(&chip.lock);
		}
		device_close(d);
		return false;
	}
	d->opened = d->fresh = true;
	d->skipping = false;
	d->pictures = d->dropped = 0;
	d->first_ms = d->copied_us = 0;
	d->start = ms_now();
	SAY("%s %ux%u: BY THE CHIP, ready after %llu ms\n", name_of(d), d->width, d->height, (unsigned long long)(d->start - before));
	return true;
}

/* A picture for its frame. False: the chip has failed, and that is dealt with. */
static bool
picture_take(struct decoder *d, uint32_t wait)
{
	struct poplar_video_picture picture = { .wait = wait };
	bool wanted = false, only_read = false;
	int error = 0;

	/* (the first of them may be one that does not come) */
	for (uint32_t i = 0; i < d->flies; i++) {
		wanted = wanted || !(d->under_way[i].flags & DECODE_NO_OUTPUT);
	}

	if (wanted) {
		CVPixelBufferPoolRef pool = d->spare == NULL ? vt.pool(d->session) : NULL;
		uint32_t format = 0;
		if (d->spare == NULL && (pool == NULL || vt.pool_buffer(NULL, pool, &d->spare) != 0 || d->spare == NULL)) {
			d->spare = NULL;
			chip_failed(d, "no pixel buffer", 0);
			return false;
		}
		format = vt.format(d->spare);
		/* an IOSurface is written and told of by the kernel, so its memory is only asked for here */
		void *surface = vt.surface != NULL && vt.surface_id != NULL ? vt.surface(d->spare) : NULL;
		picture.surface = surface != NULL ? vt.surface_id(surface) : 0;
		only_read = picture.surface != 0;
		if ((format != '420v' && format != '420f') || vt.lock(d->spare, only_read) != 0) {
			chip_failed(d, "a pixel buffer of another kind", (int)format);
			return false;
		}
		picture.luma = (uintptr_t)vt.plane(d->spare, 0);
		picture.chroma = (uintptr_t)vt.plane(d->spare, 1);
		picture.luma_row = (uint32_t)vt.plane_row(d->spare, 0);
		picture.chroma_row = (uint32_t)vt.plane_row(d->spare, 1);
		picture.room_width = (uint32_t)vt.width(d->spare);
		picture.room_height = (uint32_t)vt.height(d->spare);
	}
	if (ioctl(d->device, POPLAR_VIDEO_TAKE, &picture) != 0) {
		error = errno;
	}
	if (wanted) {
		(void)vt.unlock(d->spare, only_read);
		if (only_read && error == 0 && picture.state == POPLAR_VIDEO_PICTURE && picture.surface == 0 &&
		    vt.lock(d->spare, 0) == 0) {
			(void)vt.unlock(d->spare, 0);   /* the kernel has written it as any memory: now it is told */
		}
	}
	if (error != 0 || picture.state == POPLAR_VIDEO_END) {
		chip_failed(d, error != 0 ? "no picture" : "it says that the video has ended", error);
		return false;
	}
	if (picture.state == POPLAR_VIDEO_NONE) {
		/* leading pictures of a place that was jumped to are left out by the chip, without a word */
		while (d->flies != 0 && d->under_way[0].leading && ms_now() - d->under_way[0].since > LEADING_MS) {
			struct frame f;
			(void)frame_next(d, d->under_way, &d->flies, &f);
			uint64_t number = f.number;
			frame_drop(d, &f);
			frame_done(d, number);
		}
		if (d->flies != 0 && ms_now() - d->under_way[0].since > STALL_MS) {
			chip_failed(d, "a picture does not come", 0);
			return false;
		}
		return true;
	}
	if (picture.width < d->width || picture.height < d->height) {
		chip_failed(d, "pictures of another size", 0);
		return false;
	}
	/* in the order of decoding: those before it do not come any more */
	while (d->flies != 0 && d->under_way[0].number <= picture.time) {
		struct frame f;
		(void)frame_next(d, d->under_way, &d->flies, &f);
		uint64_t number = f.number;
		if (number < picture.time) {
			frame_drop(d, &f);
		} else {
			bool shown = !(f.flags & DECODE_NO_OUTPUT);
			if (d->pictures++ == 0) {
				d->first_ms = ms_now() - d->start;
			}
			d->copied_us += picture.copy_us;
			if (shown && wanted) {
				CVPixelBufferRef full = d->spare;
				d->spare = NULL;
				(void)vt.emit(d->session, f.frame, 0, INFO_ASYNCHRONOUS, full);
				CFRelease(full);
				frame_forget(&f);
			} else if (shown) {
				frame_drop(d, &f);
			} else {
				(void)vt.emit(d->session, f.frame, 0, INFO_ASYNCHRONOUS, NULL);
				frame_forget(&f);
			}
		}
		frame_done(d, number);
	}
	for (uint32_t i = 0; i < d->flies; i++) {
		d->under_way[i].since = ms_now();       /* their time begins now */
	}
	return true;
}

/* The next waiting frame's H.264, if the chip has room. False: the chip has failed, and that is dealt with. */
static bool
picture_give(struct decoder *d, bool *full)
{
	const struct frame *f = &d->waiting[0];
	struct poplar_video_data data = { .at = (uintptr_t)f->h264, .size = f->size, .time = f->number };

	*full = false;
	if (f->sync) {
		d->skipping = d->fresh || f->anew;
	} else if (f->leading && d->skipping) {
		struct frame gone;
		if (d->flies != 0) {
			*full = true;           /* those before it come first */
			return true;
		}
		(void)frame_next(d, d->waiting, &d->waits, &gone);
		uint64_t number = gone.number;
		frame_drop(d, &gone);
		frame_done(d, number);
		return true;
	}
	if (ioctl(d->device, POPLAR_VIDEO_DECODE, &data) != 0) {
		int error = errno;
		if (error == EAGAIN && d->flies != 0) {
			*full = true;
			return true;
		}
		chip_failed(d, "H.264 is refused", error);
		return false;
	}
	d->fresh = false;
	kept_add(d, f);
	chip_used();
	pthread_mutex_lock(&d->lock);
	d->under_way[d->flies] = d->waiting[0];
	d->under_way[d->flies].since = ms_now();
	d->under_way[d->flies].h264 = NULL;
	d->flies++;
	d->waits--;
	memmove(&d->waiting[0], &d->waiting[1], d->waits * sizeof(d->waiting[0]));
	pthread_mutex_unlock(&d->lock);
	return true;
}

/*
 * What the chip has had since the last picture that needs no other, once more, and the pictures thrown away: then it can go
 * on in the middle. False: it can not, and that is dealt with.
 */
static bool
catch_up(struct decoder *d)
{
	uint32_t all = 0;
	const uint64_t start = ms_now();
	uint64_t heard = start;
	uint32_t given = 0, ahead = 0;

	/* it begins at the first of them now: the leading ones after that can not be decoded, and nothing needs them */
	for (uint32_t i = 0; i < d->keeps; i++) {
		if (d->kept[i].leading) {
			d->kept_bytes -= d->kept[i].size;
			free(d->kept[i].h264);
		} else {
			d->kept[all++] = d->kept[i];
		}
	}
	d->keeps = all;
	d->fresh = false;
	d->skipping = true;
	if (d->lost || all == 0) {
		SAY("%s %ux%u: goes on in the middle, and too much was before it\n", name_of(d), d->width, d->height);
		device_close(d);
		apples_from_here(d, false);
		return false;
	}
	const uint64_t last = d->kept[all - 1].number;
	for (bool there = false; !there;) {
		if (stopping(d)) {
			return false;
		}
		while (given < all && ahead < IN_CHIP) {
			const struct kept *k = &d->kept[given];
			struct poplar_video_data data = { .at = (uintptr_t)k->h264, .size = k->size, .time = k->number };
			if (ioctl(d->device, POPLAR_VIDEO_DECODE, &data) != 0) {
				int error = errno;
				if (error == EAGAIN && ahead != 0) {
					break;
				}
				chip_failed(d, "H.264 is refused the second time", error);
				return false;
			}
			given++;
			ahead++;
		}
		struct poplar_video_picture picture = { .wait = 10 };
		if (ioctl(d->device, POPLAR_VIDEO_TAKE, &picture) != 0 || picture.state == POPLAR_VIDEO_END) {
			chip_failed(d, "no picture the second time", errno);
			return false;
		}
		uint64_t now = ms_now();
		if (picture.state == POPLAR_VIDEO_PICTURE) {
			heard = now;
			/* (one that did not come does not count any more either) */
			for (ahead = 0; ahead < given && d->kept[given - 1 - ahead].number > picture.time; ahead++) {
			}
			there = picture.time >= last;
		} else if (now - heard > STALL_MS) {
			chip_failed(d, "a picture does not come the second time", 0);
			return false;
		}
		chip_used();
	}
	SAY("%s %ux%u: GOES ON, after %u pictures decoded again in %llu ms\n", name_of(d), d->width, d->height, all,
	    (unsigned long long)(ms_now() - start));
	return true;
}

/* Nothing to do, and the chip is ours: gives it up after a while. Under the lock, which is let go meanwhile. */
static void
idle(struct decoder *d, uint64_t since)
{
	struct timespec until;

	pthread_mutex_lock(&chip.lock);
	const bool wanted = chip.wanted != 0;
	pthread_mutex_unlock(&chip.lock);
	const uint64_t quiet = ms_now() - since;
	uint32_t dark = 0;
	if (quiet >= PARK_DARK_MS && ioctl(d->device, POPLAR_VIDEO_DARK, &dark) != 0) {
		dark = 1;
	}
	if (quiet >= PARK_MS || dark != 0 || (wanted && quiet >= YIELD_MS)) {
		pthread_mutex_unlock(&d->lock);
		SAY("%s %ux%u: GIVES THE CHIP UP, %s, without frames for %llu ms; %u kept, %u KB\n", name_of(d), d->width, d->height,
		    wanted ? "another video wants it" : dark != 0 ? "the screen is off" : "paused", (unsigned long long)quiet, d->keeps, d->kept_bytes >> 10);
		d->parked = true;
		device_close(d);
		pthread_mutex_lock(&d->lock);
		return;
	}
	clock_gettime(CLOCK_REALTIME, &until);
	until.tv_nsec += 50000000;
	if (until.tv_nsec >= 1000000000) {
		until.tv_nsec -= 1000000000;
		until.tv_sec++;
	}
	(void)pthread_cond_timedwait(&d->changed, &d->lock, &until);
}

/*
 * An encoder waits for the chip: once what is under way is there, Apple's decoder goes on, from a picture that needs no other
 * if one comes soon. (waiting[0] is there, and only the worker takes it away.) True: nothing is to be given to the chip now.
 */
static bool
chip_yielded(struct decoder *d)
{
	pthread_mutex_lock(&chip.lock);
	const uint64_t since = chip.claimed;
	pthread_mutex_unlock(&chip.lock);
	const bool clean = d->waiting[0].sync;
	if (since == 0 || (!clean && ms_now() - since < CLAIM_MS)) {
		return false;
	}
	if (d->flies != 0) {
		(void)picture_take(d, 4);
		return true;
	}
	SAY("%s %ux%u: LEAVES THE CHIP TO AN ENCODER, %s\n", name_of(d), d->width, d->height,
	    clean ? "at a picture that needs no other" : "in the middle: the next pictures are left out");
	d->busy = true;                         /* it asks again when the encoder is gone */
	d->asked = ms_now();
	device_close(d);
	apples_from_here(d, clean);
	return true;
}

static void *
worker_main(void *argument)
{
	struct decoder *d = argument;
	struct frame f;

#ifndef DECODER_TEST
	pthread_setname_np("poplar video");
	(void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
	for (;;) {
		bool full = false;

		const uint64_t since = ms_now();
		pthread_mutex_lock(&d->lock);
		while (!d->quit && d->waits == 0 && d->flies == 0) {
			if (d->opened) {
				idle(d, since);
			} else {
				pthread_cond_wait(&d->changed, &d->lock);
			}
		}
		bool quit = d->quit;
		uint32_t waits = d->waits;
		pthread_mutex_unlock(&d->lock);
		if (quit) {
			break;
		}
		if (!d->opened) {
			if (!chip_open(d)) {
				apples_from_here(d, !d->parked);
				continue;
			}
			/* (waiting[0] is there, and only we take it away) */
			if (d->parked && !d->waiting[0].sync && !catch_up(d)) {
				continue;
			}
			d->parked = false;
		}
		if (waits != 0 && chip_yielded(d)) {
			continue;
		}
		if (waits != 0 && !picture_give(d, &full)) {
			continue;
		}
		if (d->flies != 0) {
			(void)picture_take(d, waits > 1 && !full ? 0 : 4);
		}
	}
	while (frame_next(d, d->under_way, &d->flies, &f) || frame_next(d, d->waiting, &d->waits, &f)) {
		uint64_t number = f.number;
		frame_drop(d, &f);
		frame_done(d, number);
	}
	if (d->spare != NULL) {
		CFRelease(d->spare);
		d->spare = NULL;
	}
	kept_forget(d);
	free(d->kept);
	int device = d->device;
	if (device >= 0) {
		pthread_mutex_lock(&chip.lock);
		chip.closing++;                 /* before anyone can go on and ask for it */
		pthread_mutex_unlock(&chip.lock);
	}
	pthread_mutex_lock(&d->lock);
	d->gone = true;
	pthread_cond_broadcast(&d->changed);
	pthread_mutex_unlock(&d->lock);
	device_close(d);
	if (device >= 0) {
		pthread_mutex_lock(&chip.lock);
		chip.closing--;
		pthread_mutex_unlock(&chip.lock);
	}
	pthread_mutex_lock(&d->lock);
	while (!d->silent) {
		pthread_cond_wait(&d->changed, &d->lock);       /* the decoder is still there: decoder_finalize() */
	}
	pthread_mutex_unlock(&d->lock);
	pthread_mutex_destroy(&d->lock);
	pthread_cond_destroy(&d->changed);
	free(d);
	return NULL;
}

/* ---- what VideoToolbox calls ---- */

static struct decoder *
decoder_of(object_ref self)
{
	return *(struct decoder **)vt.storage(self);
}

/* The worker gives back what it has and lets go of VideoToolbox's session. */
static void
worker_stop(struct decoder *d)
{
	pthread_mutex_lock(&d->lock);
	d->quit = true;
	pthread_cond_broadcast(&d->changed);
	/* (it may be the worker itself, with a session that ends as it gets a picture: then it stops when it is back) */
	while (d->worker && !d->gone && !pthread_equal(d->thread, pthread_self())) {
		pthread_cond_wait(&d->changed, &d->lock);
	}
	pthread_mutex_unlock(&d->lock);
}

static OSStatus
decoder_invalidate(object_ref self)
{
	struct decoder *d = decoder_of(self);

	if (d == NULL) {
		return 0;
	}
	worker_stop(d);
	OSStatus (*invalidate)(object_ref) = vt.table(d->inner)->base->invalidate;
	return invalidate != NULL ? invalidate(d->inner) : 0;
}

static void
decoder_finalize(object_ref self)
{
	struct decoder *d = decoder_of(self);

	if (d == NULL) {
		return;
	}
	*(struct decoder **)vt.storage(self) = NULL;
	worker_stop(d);
	CFRelease(d->inner);
	if (d->format != NULL) {
		CFRelease(d->format);
	}
	pthread_mutex_lock(&d->lock);
	bool worker = d->worker;
	d->silent = true;
	pthread_cond_broadcast(&d->changed);
	pthread_mutex_unlock(&d->lock);
	if (!worker) {
		pthread_mutex_destroy(&d->lock);
		pthread_cond_destroy(&d->changed);
		free(d);
	}                                       /* (or the worker does that, once the chip is closed) */
}

static CFStringRef
decoder_describe(object_ref self)
{
	return CFStringCreateWithFormat(NULL, NULL, CFSTR("<poplar video chip decoder %p>"), self);
}

static OSStatus
decoder_copy_property(object_ref self, CFStringRef key, CFAllocatorRef allocator, void *to)
{
	object_ref inner = decoder_of(self)->inner;

	return vt.table(inner)->base->copy_property(inner, key, allocator, to);
}

static OSStatus
decoder_set_property(object_ref self, CFStringRef key, CFTypeRef value)
{
	object_ref inner = decoder_of(self)->inner;

	return vt.table(inner)->base->set_property(inner, key, value);
}

static OSStatus
decoder_copy_supported(object_ref self, CFDictionaryRef *to)
{
	struct decoder *d = decoder_of(self);

	return inner_class(d)->copy_supported(d->inner, to);
}

static OSStatus
decoder_start(object_ref self, object_ref session, CMVideoFormatDescriptionRef format)
{
	struct decoder *d = decoder_of(self);
	OSStatus status = inner_class(d)->start(d->inner, session, format);

	if (status != 0) {
		return status;
	}
	pthread_mutex_lock(&chip.lock);
	bool off = chip.off[is_hevc(d)];
	uint32_t number = ++chip.sessions;
	pthread_mutex_unlock(&chip.lock);
	d->session = session;
	if (d->format != NULL) {
		CFRelease(d->format);
	}
	d->format = (CMVideoFormatDescriptionRef)CFRetain(format);
	d->suited = format_suits(d->codec, format, &d->width, &d->height);
	d->way = d->suited && !off ? CHIP : APPLES;
	if (d->way == APPLES) {
		CMVideoDimensions shown = CMVideoFormatDescriptionGetDimensions(format);
		SAY("session %u, %s %dx%d: by Apple's decoder: %s\n", number, name_of(d), shown.width, shown.height, off ? "the chip is off" :
		    "not a kind for the chip");
	}
	return 0;
}

/* VideoToolbox asks this only for another description of the same size. */
static Boolean
decoder_can_accept(object_ref self, CMFormatDescriptionRef format)
{
	struct decoder *d = decoder_of(self);
	uint32_t width = 0, height = 0;

	pthread_mutex_lock(&d->lock);
	enum way way = d->way;
	pthread_mutex_unlock(&d->lock);
	if (way == CHIP) {
		CFTypeRef range = CMFormatDescriptionGetExtension(d->format, kCMFormatDescriptionExtension_FullRangeVideo);
		CFTypeRef other = CMFormatDescriptionGetExtension(format, kCMFormatDescriptionExtension_FullRangeVideo);

		if (!format_suits(d->codec, format, &width, &height) || width != d->width || height != d->height ||
		    (range == kCFBooleanTrue) != (other == kCFBooleanTrue)) {
			return false;
		}
		d->anew = true;
		return true;
	}
	return inner_class(d)->can_accept != NULL && inner_class(d)->can_accept(d->inner, format);
}

/* A video that found the chip busy asks again, where a picture needs no other. Under the lock. */
static void
chip_again(struct decoder *d)
{
	uint64_t now = ms_now();

	if (!d->suited || !d->busy || now - d->asked < BUSY_MS) {
		return;
	}
	d->asked = now;
	pthread_mutex_lock(&chip.lock);
	bool no = chip.off[is_hevc(d)] || chip.coder || chip.claimed != 0 || (chip.held && now - chip.last < YIELD_MS);
	bool ours = chip.held || chip.closing != 0;
	pthread_mutex_unlock(&chip.lock);
	if (no) {
		return;
	}
	int device = ours ? -1 : open(POPLAR_VIDEO_DEVICE, O_RDWR | O_CLOEXEC);
	if (device >= 0) {
		close(device);                  /* the worker opens it anew: now it is known that no other program has it */
	}
	if (ours || device >= 0) {
		d->busy = false;
		d->way = CHIP;
	}
}

static OSStatus
decoder_decode(object_ref self, object_ref frame, CMSampleBufferRef sample, uint32_t flags, uint32_t *info)
{
	struct decoder *d = decoder_of(self);
	struct frame f = { .frame = frame, .sample = sample, .flags = flags, .sync = is_sync(sample) };

	if (is_hevc(d)) {
		hevc_look(&f);
	}
	f.anew = CMGetAttachment(sample, kCMSampleBufferAttachmentKey_ResetDecoderBeforeDecoding, NULL) == kCFBooleanTrue;

	pthread_mutex_lock(&d->lock);
	if (d->way == APPLES && f.sync) {
		chip_again(d);
	}
	while (d->way == CHIP && !d->quit && d->waits + d->flies >= IN_CHIP) {
		pthread_cond_wait(&d->changed, &d->lock);
	}
	if (d->way == BROKEN && f.sync && !d->quit) {
		d->way = APPLES;
		SAY("%s %ux%u: Apple's decoder has taken over\n", name_of(d), d->width, d->height);
	}
	if (d->way == APPLES) {
		pthread_mutex_unlock(&d->lock);
		return apples_decode(d, frame, sample, flags, info);
	}
	if (d->way == BROKEN || d->quit || !h264_make(&f)) {
		pthread_mutex_unlock(&d->lock);
		return vt.emit(d->session, frame, 0, INFO_DROPPED, NULL);
	}
	if (!d->worker) {
		pthread_t thread;
		if (pthread_create(&thread, NULL, worker_main, d) != 0) {
			d->way = APPLES;
			d->suited = false;
			pthread_mutex_unlock(&d->lock);
			free(f.h264);
			return apples_decode(d, frame, sample, flags, info);
		}
		pthread_detach(thread);
		d->thread = thread;
		d->worker = true;
	}
	CFRetain(sample);
	uint64_t number = f.number = ++d->next;
	d->waiting[d->waits++] = f;
	pthread_cond_broadcast(&d->changed);
	if (!(flags & DECODE_ASYNCHRONOUS)) {
		while (d->heard < number) {
			pthread_cond_wait(&d->changed, &d->lock);
		}
	} else if (info != NULL) {
		*info |= INFO_ASYNCHRONOUS;
	}
	pthread_mutex_unlock(&d->lock);
	return 0;
}

/* None is ever kept for later: those under way come by themselves, or are given up after STALL_MS. */
static OSStatus
decoder_finish(object_ref self)
{
	struct decoder *d = decoder_of(self);

	return inner_class(d)->version >= 2 && inner_class(d)->finish != NULL ? inner_class(d)->finish(d->inner) : 0;
}

static const struct base_class base_table = {
	.version = 1, .storage = sizeof(struct decoder *), .invalidate = decoder_invalidate, .finalize = decoder_finalize,
	.describe = decoder_describe, .copy_property = decoder_copy_property, .set_property = decoder_set_property,
};
static const struct decoder_class class_table = {
	.version = 2, .start = decoder_start, .decode = decoder_decode, .copy_supported = decoder_copy_supported,
	.can_accept = decoder_can_accept, .finish = decoder_finish,
};
static const struct decoder_table our_table = { .base = &base_table, .decoder = &class_table };

/* An error here has VideoToolbox go on to the next decoder of its list: Apple's. */
static OSStatus
decoder_create(uint32_t codec, CFAllocatorRef allocator, object_ref *to)
{
	object_ref self = NULL, inner = NULL;

	*to = NULL;
	if (inside) {
		return -12906;                  /* kVTCouldNotFindVideoDecoderErr */
	}
	inside = true;
	OSStatus status = vt.select(codec, allocator, NULL, &inner);
	inside = false;
	if (status != 0 || inner == NULL) {
		return status != 0 ? status : -12906;
	}
	const struct decoder_table *table = vt.table(inner);
	struct decoder *d = calloc(1, sizeof(*d));
	if (d == NULL || table->base->copy_property == NULL || table->base->set_property == NULL || table->decoder->start == NULL ||
	    table->decoder->decode == NULL || table->decoder->copy_supported == NULL ||
	    vt.create(allocator, &our_table, vt.class_id(), &self) != 0 || self == NULL) {
		free(d);
		CFRelease(inner);
		return -12904;                  /* kVTAllocationFailedErr */
	}
	pthread_mutex_init(&d->lock, NULL);
	pthread_cond_init(&d->changed, NULL);
	d->inner = inner;
	d->codec = codec;
	d->device = -1;
	*(struct decoder **)vt.storage(self) = d;
	*to = self;
	return 0;
}

void
poplar_decoder_register(void)
{
	static const struct {
		const char *name;
		void **to;
	} wanted[] = {
		{ "VTRegisterVideoDecoderWithInfo", (void **)&vt.enlist },
		{ "VTSelectAndCreateVideoDecoderInstance", (void **)&vt.select },
		{ "VTVideoDecoderGetClassID", (void **)&vt.class_id },
		{ "VTDecoderSessionEmitDecodedFrame", (void **)&vt.emit },
		{ "VTDecoderSessionGetPixelBufferPool", (void **)&vt.pool },
		{ "CMDerivedObjectCreate", (void **)&vt.create },
		{ "CMBaseObjectGetDerivedStorage", (void **)&vt.storage },
		{ "CMBaseObjectGetVTable", (void **)&vt.table },
		{ "CVPixelBufferPoolCreatePixelBuffer", (void **)&vt.pool_buffer },
		{ "CVPixelBufferLockBaseAddress", (void **)&vt.lock },
		{ "CVPixelBufferUnlockBaseAddress", (void **)&vt.unlock },
		{ "CVPixelBufferGetBaseAddressOfPlane", (void **)&vt.plane },
		{ "CVPixelBufferGetBytesPerRowOfPlane", (void **)&vt.plane_row },
		{ "CVPixelBufferGetWidth", (void **)&vt.width },
		{ "CVPixelBufferGetHeight", (void **)&vt.height },
		{ "CVPixelBufferGetPixelFormatType", (void **)&vt.format },
	};

	for (size_t i = 0; i < sizeof(wanted) / sizeof(wanted[0]); i++) {
		*wanted[i].to = dlsym(RTLD_DEFAULT, wanted[i].name);
		if (*wanted[i].to == NULL) {
			SAY("%s is not there: Apple's decoder stays\n", wanted[i].name);
			return;
		}
	}
	vt.surface = (void *(*)(CVPixelBufferRef))dlsym(RTLD_DEFAULT, "CVPixelBufferGetIOSurface");
	vt.surface_id = (uint32_t (*)(void *))dlsym(RTLD_DEFAULT, "IOSurfaceGetID");
	int device = open(POPLAR_VIDEO_DEVICE, O_RDWR | O_CLOEXEC), rating = 1000;
	if (device < 0 && errno != EBUSY) {
		SAY("the chip's device does not open (errno %d): Apple's decoder stays\n", errno);
		return;
	}
	if (device >= 0) {
		close(device);
	}
	CFNumberRef number = CFNumberCreate(NULL, kCFNumberIntType, &rating);
	const void *keys[] = { CFSTR("CMClassImplementationID"), CFSTR("VTIsHardwareAccelerated"), CFSTR("VTRating") };
	const void *values[] = { CFSTR("com.apple.videotoolbox.videodecoder.poplar"), kCFBooleanTrue, number };
	CFDictionaryRef info = CFDictionaryCreate(NULL, keys, values, 3, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	OSStatus status = vt.enlist('avc1', info, decoder_create), hevc = vt.enlist('hvc1', info, decoder_create);
	CFRelease(info);
	CFRelease(number);
	SAY("the chip's decoder is %s for H.264 (%d), %s for HEVC (%d)\n", status == 0 ? "REGISTERED" : "NOT registered", (int)status,
	    hevc == 0 ? "REGISTERED" : "NOT registered", (int)hevc);
	poplar_encoder_register();
}
