/*
 * gl_test --video: two known clips through /dev/poplar-video into an IOSurface, each picture compared with what it has to
 * be, and how fast it goes. Started once a boot by libpoplar-inject (boot argument vidtest=1); the log is all that comes of it.
 */
#ifndef VIDEO_TEST
#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurfaceRef.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>
#endif
#include "sweet_poplar_video.h"
#include "clips.h"

extern int video_test(void);

#define SAY(...) fprintf(stderr, "poplar-why: [10C.58] video: " __VA_ARGS__)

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
	struct poplar_video_open size = { .codec = POPLAR_VIDEO_H264, .width = f->width, .height = f->height };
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

#ifndef VIDEO_TEST
__asm__(".section __TEXT,__const\n"
	".globl _small_h264\n_small_h264:\n.incbin \"small.h264\"\n"
	".globl _big_h264\n_big_h264:\n.incbin \"big.h264\"\n"
	".text\n");
extern const uint8_t small_h264[], big_h264[];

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

int
video_test(void)
{
	const struct film small = { "small", small_h264, small_pictures, sizeof(small_pictures) / sizeof(small_pictures[0]), 320, 240 };
	const struct film big = { "big", big_h264, big_pictures, sizeof(big_pictures) / sizeof(big_pictures[0]), 1920, 1080 };

	SAY("start\n");
	bool good = film_in_surface(&small, 25) && film_in_surface(&big, 10);
	SAY("STEP 3 %s\n", good ? "PASSED" : "FAILED");
	return good ? 0 : 1;
}
#endif
