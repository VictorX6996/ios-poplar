/*
 * gl_test --video: a known clip through /dev/poplar-video into an IOSurface, then two as any app has them decoded, by
 * VideoToolbox: each picture compared with what it has to be, and how fast it goes. Then the other way round: drawn pictures
 * made H.264 by the chip, decoded again and compared with what was drawn. Started once a boot by libpoplar-inject (boot argument vidtest=1); the log is all that comes of it.
 */
#ifndef VIDEO_TEST
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>
#include <IOSurface/IOSurfaceRef.h>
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
#include <zlib.h>
#endif
#include "sweet_poplar_video.h"
#include "clips.h"

#define HEVC_ENTRY              11      /* the clip's first open place to begin: leading pictures follow it */

extern int video_test(void);

#define SAY(...) fprintf(stderr, "poplar-why: [10C.63] video test: " __VA_ARGS__)

/* Where the pictures go. */
struct target {
	uint8_t *luma, *chroma;
	uint32_t luma_row, chroma_row, width, height;
};

struct film {
	const char *name;
	const uint8_t *h264;
	const struct clip_picture *pictures;
	uint32_t count, width, height;
	uint32_t codec;                         /* 0: H.264 */
};

static uint32_t
plane_sum(const uint8_t *from, uint32_t row, uint32_t width, uint32_t rows)
{
	uLong sum = crc32(0, NULL, 0);

	for (uint32_t y = 0; y < rows; y++) {
		sum = crc32(sum, from + (size_t)y * row, width);
	}
	return (uint32_t)sum;
}

static double
now_ms(void)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return (double)now.tv_sec * 1e3 + (double)now.tv_nsec / 1e6;
}

/*
 * The clip, `rounds` times over, and then the end. With `check` each picture is looked at. True: as many pictures came back
 * as went in, in their order, and all that were looked at are right.
 */
static bool
film_play(int device, const struct film *f, const struct target *to, uint32_t rounds, bool check)
{
	const uint32_t all = f->count * rounds;
	uint32_t given = 0, taken = 0, right = 0, disordered = 0, wide = 0, high = 0, full = 0;
	double start = now_ms(), heard = start, first = 0, copies = 0;
	bool told_end = false, ended = false;

	while (!ended) {
		while (given < all || !told_end) {
			const struct clip_picture *p = &f->pictures[given % f->count];
			struct poplar_video_data data = { .at = (uintptr_t)(f->h264 + p->at), .size = p->size, .time = 1000ull + given };

			if (given == all) {
				data.at = data.size = 0;
			}
			if (ioctl(device, POPLAR_VIDEO_DECODE, &data) != 0) {
				if (errno == EAGAIN) {
					full++;
					break;
				}
				SAY("%s: H.264 %u is refused (errno %d)\n", f->name, given, errno);
				return false;
			}
			told_end = given == all;
			given += !told_end;
		}
		struct poplar_video_picture picture = {
			.luma = (uintptr_t)to->luma, .chroma = (uintptr_t)to->chroma, .luma_row = to->luma_row, .chroma_row = to->chroma_row,
			.room_width = to->width, .room_height = to->height, .wait = 20,
		};
		if (ioctl(device, POPLAR_VIDEO_TAKE, &picture) != 0) {
			SAY("%s: no picture after %u of %u (errno %d)\n", f->name, taken, all, errno);
			return false;
		}
		if (picture.state == POPLAR_VIDEO_NONE) {
			if (now_ms() - heard > 5000) {
				SAY("%s: NOTHING for 5 s, after %u of %u pictures, %u given\n", f->name, taken, all, given);
				return false;
			}
			continue;
		}
		heard = now_ms();
		if (picture.state == POPLAR_VIDEO_END) {
			ended = true;
			break;
		}
		if (taken == 0) {
			first = heard - start;
			wide = picture.width;
			high = picture.height;
		}
		copies += picture.copy_us / 1e3;
		disordered += picture.time != 1000ull + taken;
		if (check && picture.time >= 1000 && picture.time < 1000ull + all) {
			const struct clip_picture *p = &f->pictures[(picture.time - 1000) % f->count];
			uint32_t luma = plane_sum(to->luma, to->luma_row, f->width, f->height);
			uint32_t chroma = plane_sum(to->chroma, to->chroma_row, f->width, f->height / 2);

			if (luma == p->luma && chroma == p->chroma) {
				right++;
			} else if (taken - right < 4) {
				SAY("%s: picture %u IS WRONG: brightness %#x (not %#x), colour %#x (not %#x), flags %#x\n", f->name, taken, luma,
				    p->luma, chroma, p->chroma, picture.flags);
			}
		}
		taken++;
	}
	double whole = heard - start;
	bool good = taken == all && disordered == 0 && (!check || right == all);
	if (check) {
		SAY("%s: %u OF %u PICTURES ARE RIGHT, %u came, %u out of order, %ux%u, the first after %.1f ms\n", f->name, right, all, taken,
		    disordered, wide, high, first);
	} else {
		SAY("%s: %u of %u pictures in %.0f ms: %.1f A SECOND; first after %.1f ms, copying one %.2f ms, %u times full\n", f->name,
		    taken, all, whole, whole > 0 ? taken * 1e3 / whole : 0, first, taken != 0 ? copies / taken : 0, full);
	}
	return good;
}

/* The device opened anew for one clip: its check, then the same session goes on after the end, then what a jump does. */
static bool
film_test(const struct film *f, const struct target *to, uint32_t rounds)
{
	struct poplar_video_open size = { .codec = f->codec != 0 ? f->codec : POPLAR_VIDEO_H264, .width = f->width, .height = f->height };
	double start = now_ms();
	int device = open(POPLAR_VIDEO_DEVICE, O_RDWR | O_CLOEXEC);

	if (device < 0) {
		SAY("%s: " POPLAR_VIDEO_DEVICE " does not open (errno %d)\n", f->name, errno);
		return false;
	}
	bool good = ioctl(device, POPLAR_VIDEO_OPEN, &size) == 0;
	SAY("%s: the chip is %s after %.0f ms (errno %d)\n", f->name, good ? "ready" : "NOT READY", now_ms() - start, good ? 0 : errno);
	if (good) {
		good = film_play(device, f, to, 1, true);
	}
	if (good) {
		good = film_play(device, f, to, rounds, false);
		SAY("%s: after its end it %s\n", f->name, good ? "goes on" : "DOES NOT GO ON");
	}
	if (good) {
		/* some of it is given, and then forgotten */
		for (uint32_t i = 0; i < 3; i++) {
			struct poplar_video_data data = { .at = (uintptr_t)(f->h264 + f->pictures[i].at), .size = f->pictures[i].size, .time = i };
			(void)ioctl(device, POPLAR_VIDEO_DECODE, &data);
		}
		good = ioctl(device, POPLAR_VIDEO_FLUSH) == 0 && film_play(device, f, to, 1, true);
		SAY("%s: after a jump it %s\n", f->name, good ? "goes on" : "DOES NOT GO ON");
	}
	start = now_ms();
	close(device);
	SAY("%s: closed in %.0f ms\n", f->name, now_ms() - start);
	return good;
}

/* ---- the other way round: H.264 made of pictures ---- */

#define DRAWN           60u
#define LEAST_LIKENESS  30.0            /* dB; 1080p at 8 million bits a second should have more than 35 of these */

/* Picture `number': shades that move, a bright box that moves faster, and other colours all over. */
static uint8_t
drawn_luma(uint32_t x, uint32_t y, uint32_t number)
{
	const uint32_t left = (number * 12) % 512, top = 40 + number * 2;

	if (x >= left && x < left + 96 && y >= top && y < top + 64) {
		return 220;
	}
	const uint32_t shade = (x + y / 2 + number * 4) >> 2 & 0xff;
	return (uint8_t)(32 + (shade < 128 ? shade : 255 - shade));
}

static uint8_t
drawn_chroma(uint32_t x, uint32_t y, uint32_t number)
{
	return (uint8_t)((x & 1) != 0 ? 96 + (y >> 4 & 63) : 96 + ((x >> 5) + number & 63));
}

static void
draw(const struct target *to, uint32_t number)
{
	for (uint32_t y = 0; y < to->height; y++) {
		for (uint32_t x = 0; x < to->width; x++) {
			to->luma[(size_t)y * to->luma_row + x] = drawn_luma(x, y, number);
		}
	}
	for (uint32_t y = 0; y < to->height / 2; y++) {
		for (uint32_t x = 0; x < to->width; x++) {
			to->chroma[(size_t)y * to->chroma_row + x] = drawn_chroma(x, y, number);
		}
	}
}

/* How far it is from what was drawn: the mean of the squares, brightness and colour. */
static double
drawn_error(const struct target *t, uint32_t number)
{
	uint64_t sum = 0;

	for (uint32_t y = 0; y < t->height; y++) {
		for (uint32_t x = 0; x < t->width; x++) {
			const int by = (int)t->luma[(size_t)y * t->luma_row + x] - drawn_luma(x, y, number);
			sum += (uint64_t)(by * by);
		}
	}
	for (uint32_t y = 0; y < t->height / 2; y++) {
		for (uint32_t x = 0; x < t->width; x++) {
			const int by = (int)t->chroma[(size_t)y * t->chroma_row + x] - drawn_chroma(x, y, number);
			sum += (uint64_t)(by * by);
		}
	}
	return (double)sum / ((double)t->width * t->height * 1.5);
}

/* 10^(LEAST_LIKENESS / -10) * 255^2: more error than that is not alike. */
#define MOST_ERROR      (255.0 * 255.0 / 1000.0)

struct coded { uint8_t *data; uint32_t size, flags; uint64_t time; };

/* The chip makes H.264 of DRAWN pictures, one that needs no other every 30, and picture 40 asked to be one. */
static bool
coder_by_device(uint32_t width, uint32_t height, const struct target *t, struct coded *all, uint8_t *into, uint32_t room)
{
	const struct poplar_video_encode wanted = { .width = width, .height = height, .bits = 8000000, .rate = 30 << 16, .key_every = 30,
		.profile = POPLAR_VIDEO_HIGH };
	uint32_t given = 0, taken = 0, used = 0, full = 0, first_bytes = 0;
	double start = now_ms(), heard, first = 0;
	int device = open(POPLAR_VIDEO_DEVICE, O_RDWR | O_CLOEXEC);

	if (device < 0) {
		SAY("encoder: " POPLAR_VIDEO_DEVICE " does not open (errno %d)\n", errno);
		return false;
	}
	bool good = ioctl(device, POPLAR_VIDEO_ENCODE_OPEN, &wanted) == 0;
	SAY("encoder %ux%u: the chip is %s after %.0f ms (errno %d)\n", width, height, good ? "ready" : "NOT READY", now_ms() - start,
	    good ? 0 : errno);
	draw(t, 0);
	start = heard = now_ms();
	while (good && taken < DRAWN) {
		while (given < DRAWN) {
			const struct poplar_video_source source = { .luma = (uintptr_t)t->luma, .chroma = (uintptr_t)t->chroma,
				.time = 1000000 + given * 33333ull, .luma_row = t->luma_row, .chroma_row = t->chroma_row, .key = given == 40 };
			if (ioctl(device, POPLAR_VIDEO_ENCODE, &source) != 0) {
				if (errno == EAGAIN) {
					full++;
					break;
				}
				SAY("encoder: picture %u is refused (errno %d)\n", given, errno);
				good = false;
				break;
			}
			if (++given < DRAWN) {
				draw(t, given);
			}
		}
		struct poplar_video_coded coded = { .at = (uintptr_t)(into + used), .room = room - used, .wait = 20 };
		if (!good || ioctl(device, POPLAR_VIDEO_TAKE_CODED, &coded) != 0) {
			SAY("encoder: no H.264 after %u of %u (errno %d)\n", taken, DRAWN, errno);
			good = false;
		} else if (coded.state == POPLAR_VIDEO_NONE) {
			if (now_ms() - heard > 5000) {
				SAY("encoder: NOTHING for 5 s, after %u of %u, %u given\n", taken, DRAWN, given);
				good = false;
			}
		} else {
			heard = now_ms();
			first = taken == 0 ? heard - start : first;
			first_bytes = taken == 0 ? coded.size : first_bytes;
			if (coded.time != 1000000 + taken * 33333ull || coded.size == 0) {
				SAY("encoder: H.264 %u has time %llu and %u bytes\n", taken, (unsigned long long)coded.time, coded.size);
				good = false;
			}
			all[taken++] = (struct coded){ into + used, coded.size, coded.flags, coded.time };
			used += coded.size;
		}
	}
	const double whole = heard - start;
	SAY("encoder %ux%u: %u of %u pictures, %u bytes (the first %u): %.0f thousand bits a second; %.0f ms: %.1f A SECOND with drawing; first "
	    "after %.1f ms, %u times full\n", width, height, taken, DRAWN, used, first_bytes, used * 8.0 * 30 / DRAWN / 1000, whole,
	    whole > 0 ? taken * 1e3 / whole : 0, first, full);
	if (taken != 0) {
		const uint8_t *b = all[0].data;
		SAY("encoder: it begins %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n", b[0], b[1], b[2], b[3],
		    b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
	}
	start = now_ms();
	close(device);
	SAY("encoder: closed in %.0f ms\n", now_ms() - start);
	return good;
}

/* What it made, through the chip's decoder: is it what was drawn? */
static bool
coder_checked(uint32_t width, uint32_t height, const struct target *t, const struct coded *all)
{
	struct poplar_video_open size = { .codec = POPLAR_VIDEO_H264, .width = width, .height = height };
	uint32_t given = 0, taken = 0, alike = 0;
	double worst = 0, sum = 0, heard = now_ms();
	int device = open(POPLAR_VIDEO_DEVICE, O_RDWR | O_CLOEXEC);
	bool good = device >= 0 && ioctl(device, POPLAR_VIDEO_OPEN, &size) == 0;

	while (good && taken < DRAWN) {
		while (given < DRAWN) {
			struct poplar_video_data data = { .at = (uintptr_t)all[given].data, .size = all[given].size, .time = given };
			if (ioctl(device, POPLAR_VIDEO_DECODE, &data) != 0) {
				good = errno == EAGAIN;
				break;
			}
			given++;
		}
		struct poplar_video_picture picture = {
			.luma = (uintptr_t)t->luma, .chroma = (uintptr_t)t->chroma, .luma_row = t->luma_row, .chroma_row = t->chroma_row,
			.room_width = t->width, .room_height = t->height, .wait = 20,
		};
		if (!good || ioctl(device, POPLAR_VIDEO_TAKE, &picture) != 0 || picture.state == POPLAR_VIDEO_END) {
			good = false;
		} else if (picture.state == POPLAR_VIDEO_NONE) {
			good = now_ms() - heard < 5000;
		} else {
			const double error = drawn_error(t, (uint32_t)picture.time);
			heard = now_ms();
			alike += error <= MOST_ERROR;
			worst = error > worst ? error : worst;
			sum += error;
			taken++;
		}
	}
	if (device >= 0) {
		close(device);
	}
	SAY("encoder: decoded again, %u OF %u PICTURES ARE WHAT WAS DRAWN; mean square error %.1f, the worst %.1f (at most %.1f)%s\n", alike, DRAWN,
	    taken != 0 ? sum / taken : 0, worst, MOST_ERROR, good ? "" : "; THE DECODER STOPPED");
	return good && alike == DRAWN;
}

static bool
coder_test(uint32_t width, uint32_t height)
{
	const uint32_t row = (width + 127) & ~127u, room = 16u << 20;
	uint8_t *picture = malloc((size_t)row * height * 3 / 2), *into = malloc(room);
	static struct coded all[DRAWN];
	bool good = false;

	if (picture != NULL && into != NULL) {
		const struct target t = { picture, picture + (size_t)row * height, row, row, width, height };
		good = coder_by_device(width, height, &t, all, into, room) && coder_checked(width, height, &t, all);
	}
	free(picture);
	free(into);
	return good;
}

#ifndef VIDEO_TEST
__asm__(".section __TEXT,__const\n"
	".globl _hevc_h265\n_hevc_h265:\n.incbin \"hevc.h265\"\n"
	".globl _big_h264\n_big_h264:\n.incbin \"big.h264\"\n"
	".text\n");
extern const uint8_t hevc_h265[], big_h264[];

static void
number_set(CFMutableDictionaryRef to, CFStringRef key, int value)
{
	CFNumberRef number = CFNumberCreate(NULL, kCFNumberIntType, &value);

	CFDictionarySetValue(to, key, number);
	CFRelease(number);
}

/* As VideoToolbox's decoders make theirs: '420v', rows of 128 bytes. */
static IOSurfaceRef
surface_make(int width, int height)
{
	const int row = (width + 127) & ~127, luma = (row * height + 4095) & ~4095, whole = luma + row * height / 2;
	CFMutableDictionaryRef made = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFMutableArrayRef planes = CFArrayCreateMutable(NULL, 2, &kCFTypeArrayCallBacks);

	for (int i = 0; i < 2; i++) {
		CFMutableDictionaryRef plane = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
		    &kCFTypeDictionaryValueCallBacks);
		number_set(plane, kIOSurfacePlaneWidth, width >> i);
		number_set(plane, kIOSurfacePlaneHeight, height >> i);
		number_set(plane, kIOSurfacePlaneBytesPerElement, 1 + i);
		number_set(plane, kIOSurfacePlaneBytesPerRow, row);
		number_set(plane, kIOSurfacePlaneOffset, i * luma);
		number_set(plane, kIOSurfacePlaneSize, row * (height >> i));
		CFArrayAppendValue(planes, plane);
		CFRelease(plane);
	}
	number_set(made, kIOSurfaceWidth, width);
	number_set(made, kIOSurfaceHeight, height);
	number_set(made, kIOSurfacePixelFormat, '420v');
	number_set(made, kIOSurfaceAllocSize, whole);
	CFDictionarySetValue(made, kIOSurfacePlaneInfo, planes);
	IOSurfaceRef surface = IOSurfaceCreate(made);
	CFRelease(planes);
	CFRelease(made);
	return surface;
}

static bool
film_in_surface(const struct film *f, uint32_t rounds)
{
	IOSurfaceRef surface = surface_make((int)f->width, (int)f->height);

	if (surface == NULL || IOSurfaceGetPlaneCount(surface) != 2 || IOSurfaceLock(surface, 0, NULL) != 0) {
		SAY("%s: no surface for it\n", f->name);
		return false;
	}
	struct target to = {
		.luma = IOSurfaceGetBaseAddressOfPlane(surface, 0), .chroma = IOSurfaceGetBaseAddressOfPlane(surface, 1),
		.luma_row = (uint32_t)IOSurfaceGetBytesPerRowOfPlane(surface, 0),
		.chroma_row = (uint32_t)IOSurfaceGetBytesPerRowOfPlane(surface, 1), .width = f->width, .height = f->height,
	};
	SAY("%s: surface %u, rows of %u and %u bytes\n", f->name, IOSurfaceGetID(surface), to.luma_row, to.chroma_row);
	bool good = film_test(f, &to, rounds);
	IOSurfaceUnlock(surface, 0, NULL);
	CFRelease(surface);
	return good;
}

/* ---- the way of any app: VideoToolbox, which hands it to mediaserverd ---- */

struct viewer {
	const struct film *film;
	pthread_mutex_t lock;
	uint32_t came, right, wrong, dropped, failed;
	bool check;
};

static void
viewed(void *to, void *number, OSStatus status, VTDecodeInfoFlags info, CVImageBufferRef picture, CMTime at, CMTime lasts)
{
	struct viewer *v = to;
	const struct film *f = v->film;
	const uint32_t i = (uint32_t)(uintptr_t)number % f->count;
	uint32_t luma = 0, chroma = 0;

	(void)at;
	(void)lasts;
	if (picture != NULL && v->check && CVPixelBufferLockBaseAddress(picture, kCVPixelBufferLock_ReadOnly) == 0) {
		luma = plane_sum(CVPixelBufferGetBaseAddressOfPlane(picture, 0), (uint32_t)CVPixelBufferGetBytesPerRowOfPlane(picture, 0),
		    f->width, f->height);
		chroma = plane_sum(CVPixelBufferGetBaseAddressOfPlane(picture, 1), (uint32_t)CVPixelBufferGetBytesPerRowOfPlane(picture, 1),
		    f->width, f->height / 2);
		(void)CVPixelBufferUnlockBaseAddress(picture, kCVPixelBufferLock_ReadOnly);
	}
	pthread_mutex_lock(&v->lock);
	v->came++;
	v->failed += status != 0;
	v->dropped += status == 0 && (picture == NULL || (info & kVTDecodeInfo_FrameDropped) != 0);
	if (picture != NULL && v->check) {
		if (luma == f->pictures[i].luma && chroma == f->pictures[i].chroma) {
			v->right++;
		} else if (v->wrong++ < 3) {
			SAY("%s by VideoToolbox: picture %u IS WRONG: brightness %#x (not %#x), colour %#x (not %#x)\n", f->name, i, luma,
			    f->pictures[i].luma, chroma, f->pictures[i].chroma);
		}
	}
	pthread_mutex_unlock(&v->lock);
}

/* The next piece between start codes. */
static bool
piece(const uint8_t *from, size_t size, size_t *at, const uint8_t **start, size_t *length)
{
	size_t i = *at;

	while (i + 3 <= size && !(from[i] == 0 && from[i + 1] == 0 && from[i + 2] == 1)) {
		i++;
	}
	if (i + 3 > size) {
		return false;
	}
	size_t end = i += 3;
	while (end < size && !(end + 3 <= size && from[end] == 0 && from[end + 1] == 0 && from[end + 2] <= 1)) {
		end++;
	}
	*start = from + i;
	*length = end - i;
	*at = end;
	return true;
}

static CMVideoFormatDescriptionRef
film_format(const struct film *f)
{
	const uint8_t *sets[8], *start;
	size_t sizes[8], length, count = 0, at = 0;
	CMVideoFormatDescriptionRef format = NULL;

	while (count < 8 && piece(f->h264, f->pictures[0].size, &at, &start, &length)) {
		uint32_t type = f->codec != 0 ? start[0] >> 1 & 0x3f : start[0] & 0x1f;
		if (f->codec != 0 ? type >= 32 && type <= 34 : type == 7 || type == 8) {
			sets[count] = start;
			sizes[count++] = length;
		}
	}
	if (f->codec != 0) {
		(void)CMVideoFormatDescriptionCreateFromHEVCParameterSets(NULL, count, sets, sizes, 4, NULL, &format);
	} else {
		(void)CMVideoFormatDescriptionCreateFromH264ParameterSets(NULL, count, sets, sizes, 4, &format);
	}
	return format;
}

/* A picture as files have it: each piece with its length before it, the parameter sets only in the format. */
static CMSampleBufferRef
film_sample(const struct film *f, CMVideoFormatDescriptionRef format, uint32_t number)
{
	const struct clip_picture *p = &f->pictures[number % f->count];
	const uint8_t *start;
	size_t length, at = 0, n = 0;
	uint8_t *data = malloc(p->size + 64);
	CMBlockBufferRef block = NULL;
	CMSampleBufferRef sample = NULL;
	CMSampleTimingInfo time = { CMTimeMake(1, 30), CMTimeMake(number, 30), kCMTimeInvalid };
	bool whole = false;

	while (data != NULL && piece(f->h264 + p->at, p->size, &at, &start, &length)) {
		uint32_t type = f->codec != 0 ? start[0] >> 1 & 0x3f : start[0] & 0x1f;
		if (f->codec != 0 ? type >= 32 && type <= 34 : type == 7 || type == 8) {
			continue;
		}
		whole = whole || (f->codec != 0 ? type >= 16 && type <= 23 : type == 5);
		data[n++] = (uint8_t)(length >> 24);
		data[n++] = (uint8_t)(length >> 16);
		data[n++] = (uint8_t)(length >> 8);
		data[n++] = (uint8_t)length;
		memcpy(data + n, start, length);
		n += length;
	}
	if (data == NULL || CMBlockBufferCreateWithMemoryBlock(NULL, NULL, n, NULL, NULL, 0, n, kCMBlockBufferAssureMemoryNowFlag, &block) != 0 ||
	    CMBlockBufferReplaceDataBytes(data, block, 0, n) != 0 ||
	    CMSampleBufferCreateReady(NULL, block, format, 1, 1, &time, 1, &n, &sample) != 0) {
		SAY("%s by VideoToolbox: picture %u cannot be handed over\n", f->name, number);
	} else if (!whole) {
		CFArrayRef notes = CMSampleBufferGetSampleAttachmentsArray(sample, true);
		if (notes != NULL && CFArrayGetCount(notes) > 0) {
			CFDictionarySetValue((CFMutableDictionaryRef)CFArrayGetValueAtIndex(notes, 0), kCMSampleAttachmentKey_NotSync, kCFBooleanTrue);
		}
	}
	if (block != NULL) {
		CFRelease(block);
	}
	free(data);
	return sample;
}

/* From picture `first' on, `rounds' times. */
static bool
film_view(const struct film *f, VTDecompressionSessionRef session, CMVideoFormatDescriptionRef format, struct viewer *v, uint32_t first,
    uint32_t rounds, bool check)
{
	const uint32_t all = f->count * rounds;
	const double start = now_ms();

	v->came = v->right = v->wrong = v->dropped = v->failed = 0;
	v->check = check;
	for (uint32_t i = first; i < all; i++) {
		CMSampleBufferRef sample = film_sample(f, format, i);
		if (sample == NULL) {
			return false;
		}
		OSStatus status = VTDecompressionSessionDecodeFrame(session, sample, kVTDecodeFrame_EnableAsynchronousDecompression,
		    (void *)(uintptr_t)i, NULL);
		CFRelease(sample);
		if (status != 0) {
			SAY("%s by VideoToolbox: picture %u is refused (%d)\n", f->name, i, (int)status);
			return false;
		}
	}
	(void)VTDecompressionSessionWaitForAsynchronousFrames(session);
	const double whole = now_ms() - start;
	SAY("%s by VideoToolbox, from picture %u: %u of %u came, %u RIGHT, %u wrong, %u dropped, %u failed, %.0f ms: %.1f a second\n", f->name,
	    first, v->came, all - first, v->right, v->wrong, v->dropped, v->failed, whole, whole > 0 ? v->came * 1e3 / whole : 0);
	return v->came == all - first && v->failed == 0 && v->wrong == 0 && (first != 0 || v->dropped == 0);
}

static bool
film_by_ios(const struct film *f, uint32_t entry)
{
	CMVideoFormatDescriptionRef format = film_format(f);
	VTDecompressionSessionRef session = NULL;
	struct viewer v = { .film = f };
	CFMutableDictionaryRef wanted = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	const VTDecompressionOutputCallbackRecord to = { viewed, &v };
	OSStatus status = -1;
	bool good = false;

	number_set(wanted, kCVPixelBufferPixelFormatTypeKey, '420v');
	pthread_mutex_init(&v.lock, NULL);
	if (format != NULL) {
		status = VTDecompressionSessionCreate(NULL, format, NULL, wanted, &to, &session);
	}
	SAY("%s by VideoToolbox: a session is %s (%d)\n", f->name, status == 0 ? "there" : "NOT there", (int)status);
	if (status == 0) {
		good = film_view(f, session, format, &v, 0, 1, true) && film_view(f, session, format, &v, 0, 5, false);
		VTDecompressionSessionInvalidate(session);
		CFRelease(session);
	}
	if (good && entry != 0) {
		/* begun in the middle: the leading pictures after that place are left out, and the rest is right */
		session = NULL;
		good = VTDecompressionSessionCreate(NULL, format, NULL, wanted, &to, &session) == 0 &&
		    film_view(f, session, format, &v, entry, 1, true) && v.right >= f->count - entry - 4;
		if (session != NULL) {
			VTDecompressionSessionInvalidate(session);
			CFRelease(session);
		}
	}
	if (format != NULL) {
		CFRelease(format);
	}
	CFRelease(wanted);
	SAY("%s by VideoToolbox: %s\n", f->name, good ? "PASSED" : "FAILED");
	return good;
}

/* ---- the encoder as any app has it ---- */

struct writer {
	pthread_mutex_t lock;
	CMSampleBufferRef samples[DRAWN];
	uint32_t came, failed, dropped, keys, disordered;
	size_t bytes;
};

static void
written(void *to, void *number, OSStatus status, VTEncodeInfoFlags info, CMSampleBufferRef sample)
{
	struct writer *w = to;
	const uint32_t i = (uint32_t)(uintptr_t)number;

	pthread_mutex_lock(&w->lock);
	w->failed += status != 0;
	w->dropped += status == 0 && (sample == NULL || (info & kVTEncodeInfo_FrameDropped) != 0);
	w->disordered += i != w->came++;
	if (sample != NULL && i < DRAWN && w->samples[i] == NULL) {
		CFArrayRef notes = CMSampleBufferGetSampleAttachmentsArray(sample, false);
		const bool other = notes != NULL && CFArrayGetCount(notes) > 0 &&
		    CFDictionaryGetValue(CFArrayGetValueAtIndex(notes, 0), kCMSampleAttachmentKey_NotSync) == kCFBooleanTrue;
		w->keys += !other;
		w->bytes += CMSampleBufferGetTotalSampleSize(sample);
		w->samples[i] = (CMSampleBufferRef)CFRetain(sample);
	}
	pthread_mutex_unlock(&w->lock);
}

struct reader {
	pthread_mutex_t lock;
	uint32_t came, alike, told;
	double worst;
	uint32_t width, height;
};

static void
read_again(void *to, void *number, OSStatus status, VTDecodeInfoFlags info, CVImageBufferRef picture, CMTime at, CMTime lasts)
{
	struct reader *r = to;
	double error = 1e9;

	(void)status;
	(void)info;
	(void)at;
	(void)lasts;
	if (picture != NULL && CVPixelBufferLockBaseAddress(picture, kCVPixelBufferLock_ReadOnly) == 0) {
		const struct target t = { CVPixelBufferGetBaseAddressOfPlane(picture, 0), CVPixelBufferGetBaseAddressOfPlane(picture, 1),
			(uint32_t)CVPixelBufferGetBytesPerRowOfPlane(picture, 0), (uint32_t)CVPixelBufferGetBytesPerRowOfPlane(picture, 1),
			r->width, r->height };
		error = drawn_error(&t, (uint32_t)(uintptr_t)number);
		(void)CVPixelBufferUnlockBaseAddress(picture, kCVPixelBufferLock_ReadOnly);
	}
	/*
	 * Stage 10C.63: a wrong one, is it another of the pictures? Later by as many as there are buffers: it was drawn over before it
	 * was looked at. And again a little later: if that changes, it is drawn over while it is looked at.
	 */
	if (error > MOST_ERROR && error < 1e9 && __atomic_fetch_add(&r->told, 1, __ATOMIC_RELAXED) < 6 &&
	    CVPixelBufferLockBaseAddress(picture, kCVPixelBufferLock_ReadOnly) == 0) {
		const struct target t = { CVPixelBufferGetBaseAddressOfPlane(picture, 0), CVPixelBufferGetBaseAddressOfPlane(picture, 1),
			(uint32_t)CVPixelBufferGetBytesPerRowOfPlane(picture, 0), (uint32_t)CVPixelBufferGetBytesPerRowOfPlane(picture, 1),
			r->width, r->height };
		const uint32_t wanted = (uint32_t)(uintptr_t)number;
		uint32_t like = wanted;
		double least = error;

		for (uint32_t i = wanted > 8 ? wanted - 8 : 0; i <= wanted + 8 && i < DRAWN; i++) {
			const double by = drawn_error(&t, i);
			if (by < least) {
				least = by;
				like = i;
			}
		}
		const double later = drawn_error(&t, like);
		SAY("picture %u: error %.1f; IT LOOKS LIKE %u (%.1f, a little later %.1f), surface %u\n", wanted, error, like, least, later,
		    IOSurfaceGetID(CVPixelBufferGetIOSurface(picture)));
		(void)CVPixelBufferUnlockBaseAddress(picture, kCVPixelBufferLock_ReadOnly);
	}
	pthread_mutex_lock(&r->lock);
	r->came++;
	r->alike += error <= MOST_ERROR;
	r->worst = error > r->worst ? error : r->worst;
	pthread_mutex_unlock(&r->lock);
}

static bool
written_read(struct writer *w, uint32_t width, uint32_t height)
{
	struct reader r = { .width = width, .height = height };
	const VTDecompressionOutputCallbackRecord to = { read_again, &r };
	CFMutableDictionaryRef wanted = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	VTDecompressionSessionRef session = NULL;
	CMVideoFormatDescriptionRef format = w->samples[0] != NULL ? CMSampleBufferGetFormatDescription(w->samples[0]) : NULL;

	number_set(wanted, kCVPixelBufferPixelFormatTypeKey, '420v');
	pthread_mutex_init(&r.lock, NULL);
	OSStatus status = format != NULL ? VTDecompressionSessionCreate(NULL, format, NULL, wanted, &to, &session) : -1;
	for (uint32_t i = 0; status == 0 && i < DRAWN && w->samples[i] != NULL; i++) {
		status = VTDecompressionSessionDecodeFrame(session, w->samples[i], kVTDecodeFrame_EnableAsynchronousDecompression,
		    (void *)(uintptr_t)i, NULL);
	}
	if (session != NULL) {
		(void)VTDecompressionSessionWaitForAsynchronousFrames(session);
		VTDecompressionSessionInvalidate(session);
		CFRelease(session);
	}
	CFRelease(wanted);
	SAY("encoder by VideoToolbox: decoded again (%d), %u came, %u OF %u ARE WHAT WAS DRAWN, the worst error %.1f\n", (int)status, r.came,
	    r.alike, DRAWN, r.worst);
	return status == 0 && r.alike == DRAWN;
}

static bool
coder_by_ios(uint32_t width, uint32_t height)
{
	struct writer w = { .came = 0 };
	VTCompressionSessionRef session = NULL;
	CFMutableDictionaryRef wanted = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	int bits = 8000000, rate = 30, every = 30;
	CFNumberRef numbers[] = { CFNumberCreate(NULL, kCFNumberIntType, &bits), CFNumberCreate(NULL, kCFNumberIntType, &rate),
		CFNumberCreate(NULL, kCFNumberIntType, &every) };
	CFTypeRef hardware = NULL;

	pthread_mutex_init(&w.lock, NULL);
	number_set(wanted, kCVPixelBufferPixelFormatTypeKey, '420v');
	number_set(wanted, kCVPixelBufferWidthKey, (int)width);
	number_set(wanted, kCVPixelBufferHeightKey, (int)height);
	OSStatus status = VTCompressionSessionCreate(NULL, (int32_t)width, (int32_t)height, kCMVideoCodecType_H264, NULL, wanted, NULL, written, &w,
	    &session);
	SAY("encoder by VideoToolbox: a session is %s (%d)\n", status == 0 ? "there" : "NOT there", (int)status);
	if (status == 0) {
		const OSStatus said[] = {
			VTSessionSetProperty(session, kVTCompressionPropertyKey_ProfileLevel, kVTProfileLevel_H264_High_AutoLevel),
			VTSessionSetProperty(session, kVTCompressionPropertyKey_AverageBitRate, numbers[0]),
			VTSessionSetProperty(session, kVTCompressionPropertyKey_ExpectedFrameRate, numbers[1]),
			VTSessionSetProperty(session, kVTCompressionPropertyKey_MaxKeyFrameInterval, numbers[2]),
			VTSessionSetProperty(session, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse),
			VTSessionCopyProperty(session, CFSTR("UsingHardwareAcceleratedVideoEncoder"), NULL, &hardware),
			VTCompressionSessionPrepareToEncodeFrames(session),
		};
		SAY("encoder by VideoToolbox: properties %d %d %d %d %d, by hardware %d (%s), prepared %d\n", (int)said[0], (int)said[1], (int)said[2],
		    (int)said[3], (int)said[4], (int)said[5], hardware == kCFBooleanTrue ? "yes" : "NO", (int)said[6]);
	}
	const double start = now_ms();
	uint32_t given = 0;
	for (; status == 0 && given < DRAWN; given++) {
		CVPixelBufferRef picture = NULL;
		CVPixelBufferPoolRef pool = VTCompressionSessionGetPixelBufferPool(session);
		status = pool != NULL ? CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &picture) : -1;
		if (status != 0 || CVPixelBufferLockBaseAddress(picture, 0) != 0) {
			SAY("encoder by VideoToolbox: no pixel buffer (%d)\n", (int)status);
			break;
		}
		const struct target t = { CVPixelBufferGetBaseAddressOfPlane(picture, 0), CVPixelBufferGetBaseAddressOfPlane(picture, 1),
			(uint32_t)CVPixelBufferGetBytesPerRowOfPlane(picture, 0), (uint32_t)CVPixelBufferGetBytesPerRowOfPlane(picture, 1),
			width, height };
		draw(&t, given);
		(void)CVPixelBufferUnlockBaseAddress(picture, 0);
		status = VTCompressionSessionEncodeFrame(session, picture, CMTimeMake(given, 30), CMTimeMake(1, 30), NULL,
		    (void *)(uintptr_t)given, NULL);
		CVPixelBufferRelease(picture);
	}
	if (session != NULL) {
		const OSStatus done = VTCompressionSessionCompleteFrames(session, kCMTimeInvalid);
		const double whole = now_ms() - start;
		SAY("encoder by VideoToolbox: %u of %u given (%d), %u came, %u out of order, %u failed, %u left out, %u need no other, %zu bytes, "
		    "complete %d, %.0f ms: %.1f a second with drawing\n", given, DRAWN, (int)status, w.came, w.disordered, w.failed, w.dropped,
		    w.keys, w.bytes, (int)done, whole, whole > 0 ? w.came * 1e3 / whole : 0);
		VTCompressionSessionInvalidate(session);
		CFRelease(session);
	}
	bool good = status == 0 && w.came == DRAWN && w.failed + w.dropped + w.disordered == 0 && w.keys >= 2 && written_read(&w, width, height);
	for (uint32_t i = 0; i < DRAWN; i++) {
		if (w.samples[i] != NULL) {
			CFRelease(w.samples[i]);
		}
	}
	for (uint32_t i = 0; i < 3; i++) {
		CFRelease(numbers[i]);
	}
	if (hardware != NULL) {
		CFRelease(hardware);
	}
	CFRelease(wanted);
	SAY("encoder by VideoToolbox: %s\n", good ? "PASSED" : "FAILED");
	return good;
}

int
video_test(void)
{
	const struct film hevc = { "HEVC", hevc_h265, hevc_pictures, sizeof(hevc_pictures) / sizeof(hevc_pictures[0]), 1920, 1080, POPLAR_VIDEO_HEVC };
	const struct film big = { "H.264", big_h264, big_pictures, sizeof(big_pictures) / sizeof(big_pictures[0]), 1920, 1080, 0 };

	SAY("start\n");
	bool chip = film_in_surface(&hevc, 10);
	SAY("STEP 5, the chip: %s\n", chip ? "PASSED" : "FAILED");
	bool ios = film_by_ios(&hevc, HEVC_ENTRY);
	ios = film_by_ios(&big, 0) && ios;
	SAY("STEP 5, by iOS: %s\n", ios ? "PASSED" : "FAILED");
	bool made = coder_test(1280, 720) && coder_test(1920, 1080);
	SAY("STEP 6, the chip makes H.264: %s\n", made ? "PASSED" : "FAILED");
	bool written = coder_by_ios(1920, 1080);
	SAY("STEP 6, by iOS: %s\n", written ? "PASSED" : "FAILED");
	return chip && ios && made && written ? 0 : 1;
}
#endif
