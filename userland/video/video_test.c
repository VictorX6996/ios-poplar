/*
 * gl_test --video: a known clip through /dev/poplar-video into an IOSurface, then two as any app has them decoded, by
 * VideoToolbox: each picture compared with what it has to be, and how fast it goes. Started once a boot by libpoplar-inject (boot argument vidtest=1); the log is all that comes of it.
 */
#ifndef VIDEO_TEST
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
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

#define SAY(...) fprintf(stderr, "poplar-why: [10C.61] video test: " __VA_ARGS__)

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
	return chip && ios ? 0 : 1;
}
#endif
