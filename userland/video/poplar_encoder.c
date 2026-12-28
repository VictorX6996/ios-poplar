/*
 * H.264 made by the phone's video chip for iOS: an encoder for VideoToolbox in mediaserverd, over /dev/poplar-video
 * (bsd/dev/sweet_poplar_video.c), registered for 'avc1'. iOS 16.7 has no other for this phone: Apple's need the iPhone's chip.
 *
 * A worker hands the pictures over ('420v'; VideoToolbox makes others such) and takes their H.264, in the same order. Without
 * pictures that are out of order there is no other order to tell of. The chip is asked for when an encoder is made, and
 * a decoder that has it goes on with Apple's (chip_claim()).
 *
 * The tables are those of iOS 16.7's VideoToolbox, as VCPHEVC's encoder has them.
 */
#ifndef ENCODER_TEST
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include "sweet_poplar_video.h"
#endif
#include "poplar_chip.h"

#define SAY(...) do { if (__atomic_fetch_add(&said, 1, __ATOMIC_RELAXED) < 300) { \
	fprintf(stderr, "poplar-why: [10C.63] encoder: " __VA_ARGS__); } } while (0)
static uint32_t said;

/* poplar_inject.c's: a session has begun, perhaps for screen recording. */
void (*poplar_encoder_began)(void);

#define IN_CHIP                 4u      /* pictures under way at most */
#define STALL_MS                3000u   /* one that takes longer does not come */
#define CLAIM_MS                3000u   /* a decoder has so long to leave the chip */
#define UNUSED_MS               5000u   /* asked for, and no picture for so long: given back */
#define FAILURES                3u      /* so many, and it is left alone until mediaserverd starts anew */
#define KEY_SECONDS             4       /* the longest time without a picture that needs no other, if nobody says */

enum { INFO_ASYNCHRONOUS = 1, INFO_DROPPED = 2 };
enum { NOT_SUPPORTED = -12900, READ_ONLY = -12901, BAD_PARAMETER = -12902, NO_MEMORY = -12904, BAD_PICTURE = -12905,
	NO_ENCODER = -12908, FAILED = -12912, NOT_NOW = -12915 };

typedef const void *object_ref;         /* a CMBaseObject: an encoder; or an encoder's session, or a frame of its */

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

struct encoder_class {
	uint64_t version;
	OSStatus (*start)(object_ref, object_ref session, CMVideoDimensions, CFDictionaryRef);
	OSStatus (*encode)(object_ref, object_ref frame, CVPixelBufferRef, CMTime at, CMTime lasts, CFDictionaryRef, uint32_t *info);
	OSStatus (*complete)(object_ref, CMTime until);
	OSStatus (*copy_supported)(object_ref, CFDictionaryRef *);
	const void *rest[8];
};

struct encoder_table {
	const void *protocols;
	const struct base_class *base;
	const struct encoder_class *encoder;
};

typedef OSStatus (*create_fn)(uint32_t codec, CFAllocatorRef, object_ref *);

/* What is not in the public headers. */
static struct {
	OSStatus (*enlist)(uint32_t codec, CFDictionaryRef, create_fn);
	size_t (*class_id)(void);
	OSStatus (*emit)(object_ref session, object_ref frame, OSStatus, uint32_t info, CMSampleBufferRef);
	OSStatus (*format)(object_ref session, uint32_t codec, uint32_t width, uint32_t height, CFDictionaryRef,
	    CMVideoFormatDescriptionRef *);
	OSStatus (*pictures)(object_ref session, CFDictionaryRef);
	OSStatus (*create)(CFAllocatorRef, const struct encoder_table *, size_t class_id, object_ref *);
	void *(*storage)(object_ref);
	int32_t (*lock)(CVPixelBufferRef, uint64_t);
	int32_t (*unlock)(CVPixelBufferRef, uint64_t);
	void *(*plane)(CVPixelBufferRef, size_t);
	size_t (*plane_row)(CVPixelBufferRef, size_t);
	size_t (*width)(CVPixelBufferRef);
	size_t (*height)(CVPixelBufferRef);
	uint32_t (*kind)(CVPixelBufferRef);
} vt;

struct job {
	object_ref frame;
	CVPixelBufferRef picture;
	CMTime at, lasts;
	uint64_t time, since;                   /* as the chip knows it; when it was handed over */
	bool key;
};

struct encoder {
	pthread_mutex_t lock;
	pthread_cond_t changed;
	pthread_t thread;
	object_ref session;
	CFMutableDictionaryRef values;          /* what it was told, by the properties' names */
	uint32_t width, height, failures;
	/* silent: the encoder is gone, and so is the session */
	bool worker, quit, gone, silent, paced;
	bool handing;                           /* one is in no queue any more, and VideoToolbox does not have it back yet */
	uint64_t last_time;
	struct job waiting[IN_CHIP], under_way[IN_CHIP];
	uint32_t waits, flies;
	/* the worker's own */
	int device;
	bool opened;
	uint64_t claimed, start, first_ms, copied_us, bytes, key_time;
	uint32_t made, keys, dropped;
	uint8_t *coded;
	uint32_t room;
	CMVideoFormatDescriptionRef format;
	uint8_t sets[2][256];                   /* SPS and PPS of `format' */
	uint32_t set_sizes[2];
};

static uint64_t
ms_now(void)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return (uint64_t)now.tv_sec * 1000 + (uint64_t)now.tv_nsec / 1000000;
}

/* ---- what it is told ---- */

enum kind { A_NUMBER, A_SWITCH, A_NAME, A_LIST };
static const struct {
	const char *name;
	enum kind kind;
	bool pace;                              /* one that the chip can be told of while it works */
} properties[] = {
	{ "AverageBitRate", A_NUMBER, true }, { "ConstantBitRate", A_NUMBER, true }, { "ExpectedFrameRate", A_NUMBER, true },
	{ "DataRateLimits", A_LIST, true }, { "Quality", A_NUMBER, true }, { "ProfileLevel", A_NAME, false },
	{ "H264EntropyMode", A_NAME, false }, { "MaxKeyFrameInterval", A_NUMBER, false },
	{ "MaxKeyFrameIntervalDuration", A_NUMBER, false }, { "AllowTemporalCompression", A_SWITCH, false },
	/* these change nothing here: no picture is out of order, and none is kept back */
	{ "AllowFrameReordering", A_SWITCH, false }, { "MaxFrameDelayCount", A_NUMBER, false }, { "RealTime", A_SWITCH, false },
	{ "MaximizePowerEfficiency", A_SWITCH, false }, { "PrioritizeEncodingSpeedOverQuality", A_SWITCH, false },
	{ "ExpectedDuration", A_NUMBER, false }, { "SourceFrameCount", A_NUMBER, false },
	{ "MoreFramesBeforeStart", A_SWITCH, false }, { "MoreFramesAfterEnd", A_SWITCH, false },
};
#define PROPERTIES      (sizeof(properties) / sizeof(properties[0]))
#define BY_HARDWARE     "UsingHardwareAcceleratedVideoEncoder"

static CFStringRef
name_make(const char *name)
{
	return CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);
}

static bool
is_named(CFStringRef key, const char *name)
{
	char text[64];

	return CFStringGetCString(key, text, sizeof(text), kCFStringEncodingUTF8) && strcmp(text, name) == 0;
}

/* Under the lock: its value, or what is given for one that it was not told. */
static double
value_number(struct encoder *e, const char *name, double otherwise)
{
	CFStringRef key = name_make(name);
	CFTypeRef value = CFDictionaryGetValue(e->values, key);
	double number = otherwise;

	CFRelease(key);
	if (value == NULL || CFGetTypeID(value) != CFNumberGetTypeID() || !CFNumberGetValue(value, kCFNumberDoubleType, &number)) {
		return otherwise;
	}
	return number;
}

static bool
value_switch(struct encoder *e, const char *name, bool otherwise)
{
	CFStringRef key = name_make(name);
	CFTypeRef value = CFDictionaryGetValue(e->values, key);

	CFRelease(key);
	return value == NULL ? otherwise : value == (CFTypeRef)kCFBooleanTrue;
}

static void
value_text(struct encoder *e, const char *name, char *to, size_t room)
{
	CFStringRef key = name_make(name);
	CFTypeRef value = CFDictionaryGetValue(e->values, key);

	to[0] = '\0';
	CFRelease(key);
	if (value != NULL && CFGetTypeID(value) == CFStringGetTypeID() && !CFStringGetCString(value, to, (CFIndex)room, kCFStringEncodingUTF8)) {
		to[0] = '\0';
	}
}

/* DataRateLimits: so many bytes in so many seconds, and again; the least of them, in bits a second. */
static double
value_limit(struct encoder *e, double bits)
{
	CFStringRef key = name_make("DataRateLimits");
	CFTypeRef list = CFDictionaryGetValue(e->values, key);

	CFRelease(key);
	if (list == NULL || CFGetTypeID(list) != CFArrayGetTypeID()) {
		return bits;
	}
	for (CFIndex i = 0; i + 1 < CFArrayGetCount(list); i += 2) {
		double bytes = 0, seconds = 0;
		if (CFNumberGetValue(CFArrayGetValueAtIndex(list, i), kCFNumberDoubleType, &bytes) &&
		    CFNumberGetValue(CFArrayGetValueAtIndex(list, i + 1), kCFNumberDoubleType, &seconds) && bytes > 0 && seconds > 0 &&
		    bytes * 8 / seconds < bits) {
			bits = bytes * 8 / seconds;
		}
	}
	return bits;
}

static double
between(double value, double least, double most)
{
	return value > least ? value < most ? value : most : least;     /* (what is no number is the least) */
}

/* Bits and pictures a second. Under the lock. */
static void
pace_of(struct encoder *e, struct poplar_video_pace *to)
{
	double rate = value_number(e, "ExpectedFrameRate", 0), bits = value_number(e, "ConstantBitRate", 0);

	rate = rate > 0 ? between(rate, 1, 240) : 30;
	if (bits <= 0) {
		bits = value_number(e, "AverageBitRate", 0);
	}
	if (bits <= 0) {
		/* (1080p at 30: 7.5 million, and up to 17 for the best quality) */
		bits = (double)e->width * e->height * rate * (0.04 + 0.24 * between(value_number(e, "Quality", 0.33), 0, 1));
	}
	to->bits = (uint32_t)between(value_limit(e, bits), 16000, 50000000);
	to->rate = (uint32_t)(rate * 65536);
}

static void
settings_of(struct encoder *e, struct poplar_video_encode *to)
{
	struct poplar_video_pace pace;
	char text[64];

	pace_of(e, &pace);
	memset(to, 0, sizeof(*to));
	to->width = e->width;
	to->height = e->height;
	to->bits = pace.bits;
	to->rate = pace.rate;
	double every = value_number(e, "MaxKeyFrameInterval", 0);
	to->key_every = (uint32_t)between(every > 0 ? every : KEY_SECONDS * (double)pace.rate / 65536, 1, 100000);
	if (!value_switch(e, "AllowTemporalCompression", true)) {
		to->key_every = 1;
	}
	value_text(e, "ProfileLevel", text, sizeof(text));
	to->profile = strstr(text, "Baseline") != NULL ? POPLAR_VIDEO_BASELINE :
	    strstr(text, "Main") != NULL || strstr(text, "Extended") != NULL ? POPLAR_VIDEO_MAIN : POPLAR_VIDEO_HIGH;
	value_text(e, "H264EntropyMode", text, sizeof(text));
	to->cavlc = strcmp(text, "CAVLC") == 0;
	to->constant = value_number(e, "ConstantBitRate", 0) > 0;
}

/* ---- frames ---- */

static void
job_drop(struct encoder *e, struct job *j, OSStatus status)
{
	e->dropped++;
	if (!e->silent) {
		(void)vt.emit(e->session, j->frame, status, INFO_ASYNCHRONOUS | (status == 0 ? INFO_DROPPED : 0), NULL);
	}
	CFRelease(j->picture);
}

/* The first of a queue, or false. Whoever waits is told once it is dealt with: jobs_told(). */
static bool
job_next(struct encoder *e, struct job *queue, uint32_t *count, struct job *to)
{
	pthread_mutex_lock(&e->lock);
	bool any = *count != 0;
	if (any) {
		*to = queue[0];
		memmove(&queue[0], &queue[1], (*count - 1) * sizeof(queue[0]));
		(*count)--;
		e->handing = true;
	}
	pthread_mutex_unlock(&e->lock);
	return any;
}

static void
jobs_told(struct encoder *e)
{
	pthread_mutex_lock(&e->lock);
	e->handing = false;
	pthread_cond_broadcast(&e->changed);
	pthread_mutex_unlock(&e->lock);
}

static void
chip_leave(struct encoder *e)
{
	if (e->device < 0) {
		return;
	}
	const uint64_t before = ms_now();
	chip_release(e->device);
	if (e->opened) {
		SAY("%ux%u: %u pictures by the chip, %u need no other, %u left out, %llu KB; the first after %llu ms, copying one %llu us; "
		    "closed in %llu ms\n", e->width, e->height, e->made, e->keys, e->dropped, (unsigned long long)(e->bytes >> 10),
		    (unsigned long long)e->first_ms, (unsigned long long)(e->made != 0 ? e->copied_us / e->made : 0),
		    (unsigned long long)(ms_now() - before));
	}
	e->device = -1;
	e->opened = false;
}

/* All that is there is given up; the next picture tries anew, a few times. */
static void
coder_failed(struct encoder *e, const char *why, int error, OSStatus status)
{
	struct job j;

	pthread_mutex_lock(&e->lock);
	e->failures++;
	pthread_mutex_unlock(&e->lock);
	SAY("%ux%u: THE CHIP FAILED: %s (errno %d), after %u pictures, %u under way\n", e->width, e->height, why, error, e->made, e->flies);
	chip_leave(e);
	while (job_next(e, e->under_way, &e->flies, &j) || job_next(e, e->waiting, &e->waits, &j)) {
		job_drop(e, &j, status);
	}
	jobs_told(e);
}

static bool
coder_open(struct encoder *e)
{
	struct poplar_video_encode settings;
	const uint64_t before = ms_now();

	if (e->device < 0) {
		e->device = chip_claim(CLAIM_MS);
		if (e->device < 0) {
			int error = errno;
			coder_failed(e, "it is not to be had", error, NOT_NOW);
			return false;
		}
	}
	pthread_mutex_lock(&e->lock);
	settings_of(e, &settings);
	e->paced = false;
	pthread_mutex_unlock(&e->lock);
	if (ioctl(e->device, POPLAR_VIDEO_ENCODE_OPEN, &settings) != 0) {
		int error = errno;
		coder_failed(e, "it does not start", error, FAILED);
		return false;
	}
	e->opened = true;
	e->made = e->keys = e->dropped = 0;
	e->copied_us = e->bytes = e->first_ms = 0;
	e->start = ms_now();
	SAY("%ux%u: BY THE CHIP, ready after %llu ms: %u bits and %.2f pictures a second, one that needs no other every %u, %s, %s\n",
	    e->width, e->height, (unsigned long long)(e->start - before), settings.bits, settings.rate / 65536.0, settings.key_every,
	    settings.profile == POPLAR_VIDEO_BASELINE ? "Baseline" : settings.profile == POPLAR_VIDEO_MAIN ? "Main" : "High",
	    settings.cavlc != 0 || settings.profile == POPLAR_VIDEO_BASELINE ? "CAVLC" : "CABAC");
	return true;
}

/* False: the chip has failed, and that is dealt with. */
static bool
picture_give(struct encoder *e, bool *full)
{
	struct job *j = &e->waiting[0];         /* (it is there, and only the worker takes it away) */
	struct poplar_video_source source = { .time = j->time };
	struct poplar_video_pace pace = { 0, 0 };
	int error = 0;

	*full = false;
	pthread_mutex_lock(&e->lock);
	const bool paced = e->paced;
	e->paced = false;
	if (paced) {
		pace_of(e, &pace);
	}
	double seconds = value_number(e, "MaxKeyFrameIntervalDuration", 0);
	pthread_mutex_unlock(&e->lock);
	if (paced && ioctl(e->device, POPLAR_VIDEO_PACE, &pace) != 0) {
		SAY("%u bits and %u/65536 pictures a second are refused (errno %d)\n", pace.bits, pace.rate, errno);
	}
	seconds = seconds > 0 ? seconds : KEY_SECONDS;
	const bool late = (double)(j->time - e->key_time) >= seconds * 1e6 - 1000;
	source.key = j->key || (late && e->key_time != 0);
	if (vt.lock(j->picture, 1) != 0) {
		coder_failed(e, "a picture is not to be read", 0, BAD_PICTURE);
		return false;
	}
	source.luma = (uintptr_t)vt.plane(j->picture, 0);
	source.chroma = (uintptr_t)vt.plane(j->picture, 1);
	source.luma_row = (uint32_t)vt.plane_row(j->picture, 0);
	source.chroma_row = (uint32_t)vt.plane_row(j->picture, 1);
	if (ioctl(e->device, POPLAR_VIDEO_ENCODE, &source) != 0) {
		error = errno;
	}
	(void)vt.unlock(j->picture, 1);
	if (error == EAGAIN && e->flies != 0) {
		*full = true;
		return true;
	}
	if (error != 0) {
		coder_failed(e, "a picture is refused", error, FAILED);
		return false;
	}
	chip_used();
	if (source.key != 0 || e->key_time == 0) {
		e->key_time = j->time;
	}
	pthread_mutex_lock(&e->lock);
	j->since = ms_now();
	e->under_way[e->flies++] = *j;
	e->waits--;
	memmove(&e->waiting[0], &e->waiting[1], e->waits * sizeof(e->waiting[0]));
	pthread_mutex_unlock(&e->lock);
	return true;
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

/* The format, as files have it ('avcC'), once SPS and PPS are there or others. */
static bool
format_make(struct encoder *e, const uint8_t *const sets[2], const size_t sizes[2])
{
	uint8_t atom[2 * 256 + 16];
	uint32_t n = 0;

	if (e->format != NULL && (sets[0] == NULL || (sizes[0] == e->set_sizes[0] && memcmp(sets[0], e->sets[0], sizes[0]) == 0)) &&
	    (sets[1] == NULL || (sizes[1] == e->set_sizes[1] && memcmp(sets[1], e->sets[1], sizes[1]) == 0))) {
		return true;
	}
	if (sets[0] == NULL || sets[1] == NULL || sizes[0] < 4 || sizes[0] > 256 || sizes[1] > 256) {
		return false;
	}
	const uint8_t *sps = sets[0];
	const uint8_t head[] = { 1, sps[1], sps[2], sps[3], 0xff, 0xe1 };
	memcpy(atom, head, sizeof(head));
	n = sizeof(head);
	for (uint32_t i = 0; i < 2; i++) {
		atom[n++] = (uint8_t)(sizes[i] >> 8);
		atom[n++] = (uint8_t)sizes[i];
		memcpy(atom + n, sets[i], sizes[i]);
		n += (uint32_t)sizes[i];
		if (i == 0) {
			atom[n++] = 1;          /* one PPS */
		}
		memcpy(e->sets[i], sets[i], sizes[i]);
		e->set_sizes[i] = (uint32_t)sizes[i];
	}
	if (sps[1] == 100) {                    /* High: 4:2:0, 8 bits, and no more of them */
		const uint8_t high[] = { 0xfd, 0xf8, 0xf8, 0 };
		memcpy(atom + n, high, sizeof(high));
		n += sizeof(high);
	}
	CFDataRef data = CFDataCreate(NULL, atom, n);
	const void *atom_key = CFSTR("avcC"), *atom_value = data;
	CFDictionaryRef atoms = CFDictionaryCreate(NULL, &atom_key, &atom_value, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	const void *key = CFSTR("SampleDescriptionExtensionAtoms"), *value = atoms;
	CFDictionaryRef extensions = CFDictionaryCreate(NULL, &key, &value, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CMVideoFormatDescriptionRef format = NULL;
	OSStatus status = vt.format(e->session, 'avc1', e->width, e->height, extensions, &format);
	CFRelease(extensions);
	CFRelease(atoms);
	CFRelease(data);
	SAY("%ux%u: format %02x%02x%02x, SPS of %zu and PPS of %zu bytes: %d\n", e->width, e->height, sps[1], sps[2], sps[3], sizes[0], sizes[1],
	    (int)status);
	if (status != 0 || format == NULL) {
		return false;
	}
	if (e->format != NULL) {
		CFRelease(e->format);
	}
	e->format = format;
	return true;
}

/* The chip's H.264 as files have it: each piece with its length before it. NULL if it makes no sense. */
static CMSampleBufferRef
sample_make(struct encoder *e, const struct job *j, const uint8_t *from, size_t size, bool *key)
{
	const uint8_t *start, *sets[2] = { NULL, NULL };
	size_t length, at = 0, set_sizes[2] = { 0, 0 }, whole = 0;
	CMBlockBufferRef block = NULL;
	CMSampleBufferRef sample = NULL;

	*key = false;
	while (piece(from, size, &at, &start, &length)) {
		uint32_t type = length != 0 ? start[0] & 0x1f : 0;
		if (type == 7 || type == 8) {
			sets[type - 7] = start;
			set_sizes[type - 7] = length;
		} else if (type != 0 && type != 9) {
			whole += 4 + length;
			*key = *key || type == 5;
		}
	}
	if (whole == 0 || !format_make(e, sets, set_sizes)) {
		return NULL;
	}
	if (CMBlockBufferCreateWithMemoryBlock(NULL, NULL, whole, NULL, NULL, 0, whole, kCMBlockBufferAssureMemoryNowFlag, &block) != 0) {
		return NULL;
	}
	size_t to = 0;
	OSStatus status = 0;
	at = 0;
	while (status == 0 && piece(from, size, &at, &start, &length)) {
		uint32_t type = length != 0 ? start[0] & 0x1f : 0;
		if (type == 0 || type == 7 || type == 8 || type == 9) {
			continue;
		}
		const uint8_t head[4] = { (uint8_t)(length >> 24), (uint8_t)(length >> 16), (uint8_t)(length >> 8), (uint8_t)length };
		status = CMBlockBufferReplaceDataBytes(head, block, to, 4);
		status = status != 0 ? status : CMBlockBufferReplaceDataBytes(start, block, to + 4, length);
		to += 4 + length;
	}
	const CMSampleTimingInfo time = { .duration = j->lasts, .presentationTimeStamp = j->at, .decodeTimeStamp = kCMTimeInvalid };
	if (status == 0) {
		status = CMSampleBufferCreateReady(NULL, block, e->format, 1, 1, &time, 1, &whole, &sample);
	}
	CFRelease(block);
	if (status != 0 || sample == NULL) {
		return NULL;
	}
	CFArrayRef notes = CMSampleBufferGetSampleAttachmentsArray(sample, true);
	if (notes != NULL && CFArrayGetCount(notes) > 0) {
		CFMutableDictionaryRef note = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(notes, 0);
		if (!*key) {
			CFDictionarySetValue(note, kCMSampleAttachmentKey_NotSync, kCFBooleanTrue);
		}
		CFDictionarySetValue(note, kCMSampleAttachmentKey_DependsOnOthers, *key ? kCFBooleanFalse : kCFBooleanTrue);
	}
	return sample;
}

/* H.264 for its frame. False: the chip has failed, and that is dealt with. */
static bool
coded_take(struct encoder *e, uint32_t wait)
{
	struct poplar_video_coded coded = { .at = (uintptr_t)e->coded, .room = e->room, .wait = wait };

	while (ioctl(e->device, POPLAR_VIDEO_TAKE_CODED, &coded) != 0) {
		int error = errno;
		/* (what the device says beside an error does not reach us: twice the room, until it is enough) */
		uint8_t *more = error == EMSGSIZE && e->room < (32u << 20) ? realloc(e->coded, e->room * 2) : NULL;
		if (more == NULL) {
			coder_failed(e, "no H.264", error, FAILED);
			return false;
		}
		e->coded = more;
		e->room *= 2;
		coded = (struct poplar_video_coded){ .at = (uintptr_t)e->coded, .room = e->room, .wait = wait };
	}
	if (coded.state == POPLAR_VIDEO_NONE) {
		if (e->flies != 0 && ms_now() - e->under_way[0].since > STALL_MS) {
			coder_failed(e, "a picture does not come", 0, FAILED);
			return false;
		}
		return true;
	}
	/* (those before it do not come any more) */
	while (e->flies != 0 && e->under_way[0].time <= coded.time) {
		struct job j;
		bool key = false;

		(void)job_next(e, e->under_way, &e->flies, &j);
		CMSampleBufferRef sample = j.time == coded.time && coded.size != 0 ? sample_make(e, &j, e->coded, coded.size, &key) : NULL;
		if (sample == NULL) {
			if (e->dropped < 4) {
				SAY("picture %u is LEFT OUT: %u bytes, flags %#x\n", e->made, coded.size, coded.flags);
			}
			job_drop(e, &j, 0);
		} else {
			if (e->made++ == 0) {
				e->first_ms = ms_now() - e->start;
			}
			e->keys += key;
			e->bytes += coded.size;
			e->copied_us += coded.copy_us;
			if (key) {
				e->key_time = j.time;
			}
			(void)vt.emit(e->session, j.frame, 0, INFO_ASYNCHRONOUS, sample);
			CFRelease(sample);
			CFRelease(j.picture);
		}
		jobs_told(e);
	}
	for (uint32_t i = 0; i < e->flies; i++) {
		e->under_way[i].since = ms_now();       /* their time begins now */
	}
	return true;
}

static void *
worker_main(void *argument)
{
	struct encoder *e = argument;
	struct job j;

#ifndef ENCODER_TEST
	pthread_setname_np("poplar encoder");
	(void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
	/* only if it is free: what is made now may never be used, and a decoder that has the chip goes on until a picture comes */
	e->device = chip_claim(0);
	e->claimed = ms_now();
	for (;;) {
		pthread_mutex_lock(&e->lock);
		while (!e->quit && e->waits == 0 && e->flies == 0) {
			struct timespec until;
			if (e->device >= 0 && !e->opened && ms_now() - e->claimed >= UNUSED_MS) {
				break;
			}
			clock_gettime(CLOCK_REALTIME, &until);
			until.tv_sec += 1;
			if (e->device >= 0 && !e->opened) {
				(void)pthread_cond_timedwait(&e->changed, &e->lock, &until);
			} else {
				pthread_cond_wait(&e->changed, &e->lock);
			}
		}
		const bool quit = e->quit;
		const uint32_t waits = e->waits;
		pthread_mutex_unlock(&e->lock);
		bool full = false;
		if (quit) {
			break;
		}
		if (waits == 0 && e->flies == 0) {
			chip_leave(e);
			continue;
		}
		if (!e->opened && !coder_open(e)) {
			continue;
		}
		if (waits != 0 && !picture_give(e, &full)) {
			continue;
		}
		if (e->flies != 0) {
			(void)coded_take(e, waits > 1 && !full ? 0 : 4);
		}
	}
	chip_leave(e);
	while (job_next(e, e->under_way, &e->flies, &j) || job_next(e, e->waiting, &e->waits, &j)) {
		job_drop(e, &j, 0);
	}
	pthread_mutex_lock(&e->lock);
	e->gone = true;
	pthread_cond_broadcast(&e->changed);
	while (!e->silent) {
		pthread_cond_wait(&e->changed, &e->lock);       /* the encoder is still there: encoder_finalize() */
	}
	pthread_mutex_unlock(&e->lock);
	pthread_mutex_destroy(&e->lock);
	pthread_cond_destroy(&e->changed);
	free(e->coded);
	free(e);
	return NULL;
}

/* ---- what VideoToolbox calls ---- */

static struct encoder *
encoder_of(object_ref self)
{
	return *(struct encoder **)vt.storage(self);
}

static OSStatus
encoder_invalidate(object_ref self)
{
	struct encoder *e = encoder_of(self);

	if (e == NULL) {
		return 0;
	}
	pthread_mutex_lock(&e->lock);
	e->quit = true;
	pthread_cond_broadcast(&e->changed);
	/* (it may be the worker itself, with a session that ends as it gets a picture: then it stops when it is back) */
	while (e->worker && !e->gone && !pthread_equal(e->thread, pthread_self())) {
		pthread_cond_wait(&e->changed, &e->lock);
	}
	pthread_mutex_unlock(&e->lock);
	return 0;
}

static void
encoder_finalize(object_ref self)
{
	struct encoder *e = encoder_of(self);

	if (e == NULL) {
		return;
	}
	(void)encoder_invalidate(self);
	*(struct encoder **)vt.storage(self) = NULL;
	if (e->format != NULL) {
		CFRelease(e->format);
		e->format = NULL;
	}
	CFRelease(e->values);
	pthread_mutex_lock(&e->lock);
	const bool worker = e->worker;
	e->silent = true;
	pthread_cond_broadcast(&e->changed);
	pthread_mutex_unlock(&e->lock);
	if (!worker) {
		pthread_mutex_destroy(&e->lock);
		pthread_cond_destroy(&e->changed);
		free(e->coded);
		free(e);
	}                                       /* (or the worker does that) */
}

static CFStringRef
encoder_describe(object_ref self)
{
	return CFStringCreateWithFormat(NULL, NULL, CFSTR("<poplar video chip encoder %p>"), self);
}

/* Stage 10C.63: every setting that is asked for, once with each answer: screen recording gives no picture, and does not say why. */
static void
setting_say(const char *what, CFStringRef key, CFTypeRef value, OSStatus status)
{
	static uint32_t seen[96];
	static uint32_t count;
	char name[80] = "?", as[100] = "nothing";
	uint32_t hash = 2166136261u ^ (uint32_t)status ^ (uint32_t)what[0];

	(void)CFStringGetCString(key, name, sizeof(name), kCFStringEncodingUTF8);
	for (const char *c = name; *c != 0; c++) {
		hash = (hash ^ (uint8_t)*c) * 16777619u;
	}
	const uint32_t have = __atomic_load_n(&count, __ATOMIC_ACQUIRE);
	for (uint32_t i = 0; i < have && i < 96; i++) {
		if (seen[i] == hash) {
			return;
		}
	}
	const uint32_t place = __atomic_fetch_add(&count, 1, __ATOMIC_ACQ_REL);
	if (place >= 96) {
		return;
	}
	seen[place] = hash;
	if (value != NULL) {
		CFStringRef text = CFCopyDescription(value);
		if (text != NULL) {
			if (!CFStringGetCString(text, as, sizeof(as), kCFStringEncodingUTF8)) {
				strcpy(as, "(long)");
			}
			CFRelease(text);
		}
	}
	SAY("%s %s: %s: %s (%d)\n", what, name, as, status == 0 ? "taken" : "REFUSED", (int)status);
}

static OSStatus
encoder_copy_property(object_ref self, CFStringRef key, CFAllocatorRef allocator, void *to)
{
	struct encoder *e = encoder_of(self);
	CFTypeRef value = NULL;
	OSStatus status = NOT_SUPPORTED;

	(void)allocator;
	if (key == NULL || to == NULL) {
		return BAD_PARAMETER;
	}
	if (is_named(key, BY_HARDWARE)) {
		value = kCFBooleanTrue;
		status = 0;
	}
	pthread_mutex_lock(&e->lock);
	for (size_t i = 0; i < PROPERTIES && status != 0; i++) {
		if (is_named(key, properties[i].name)) {
			value = CFDictionaryGetValue(e->values, key);
			status = 0;
		}
	}
	*(CFTypeRef *)to = value != NULL ? CFRetain(value) : NULL;
	pthread_mutex_unlock(&e->lock);
	if (status != 0) {
		setting_say("asked for", key, NULL, status);
	}
	return status;
}

static OSStatus
encoder_set_property(object_ref self, CFStringRef key, CFTypeRef value)
{
	struct encoder *e = encoder_of(self);

	if (key == NULL) {
		return BAD_PARAMETER;
	}
	if (is_named(key, BY_HARDWARE)) {
		setting_say("set", key, value, READ_ONLY);
		return READ_ONLY;
	}
	for (size_t i = 0; i < PROPERTIES; i++) {
		if (!is_named(key, properties[i].name)) {
			continue;
		}
		const enum kind kind = properties[i].kind;
		if (value != NULL && CFGetTypeID(value) != (kind == A_NUMBER ? CFNumberGetTypeID() : kind == A_SWITCH ? CFBooleanGetTypeID() :
		    kind == A_NAME ? CFStringGetTypeID() : CFArrayGetTypeID())) {
			setting_say("set", key, value, BAD_PARAMETER);
			return BAD_PARAMETER;
		}
		pthread_mutex_lock(&e->lock);
		if (value != NULL) {
			CFDictionarySetValue(e->values, key, value);
		} else {
			CFDictionaryRemoveValue(e->values, key);
		}
		e->paced = e->paced || properties[i].pace;
		pthread_mutex_unlock(&e->lock);
		setting_say("set", key, value, 0);
		return 0;
	}
	setting_say("set", key, value, NOT_SUPPORTED);
	return NOT_SUPPORTED;
}

static OSStatus
encoder_copy_supported(object_ref self, CFDictionaryRef *to)
{
	static const char *const kinds[] = { [A_NUMBER] = "Number", [A_SWITCH] = "Boolean", [A_NAME] = "Enumeration", [A_LIST] = NULL };
	CFMutableDictionaryRef all = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

	(void)self;
	if (to == NULL || all == NULL) {
		return BAD_PARAMETER;
	}
	for (size_t i = 0; i <= PROPERTIES; i++) {
		const bool ours = i < PROPERTIES;
		const char *kind = kinds[ours ? properties[i].kind : A_SWITCH];
		CFMutableDictionaryRef about = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		CFStringRef name = name_make(ours ? properties[i].name : BY_HARDWARE);

		CFDictionarySetValue(about, CFSTR("ReadWriteStatus"), ours ? CFSTR("ReadWrite") : CFSTR("ReadOnly"));
		if (kind != NULL) {
			CFStringRef type = name_make(kind);
			CFDictionarySetValue(about, CFSTR("PropertyType"), type);
			CFRelease(type);
		}
		CFDictionarySetValue(all, name, about);
		CFRelease(name);
		CFRelease(about);
	}
	*to = all;
	return 0;
}

static void
number_set(CFMutableDictionaryRef to, CFStringRef key, int value)
{
	CFNumberRef number = CFNumberCreate(NULL, kCFNumberIntType, &value);

	CFDictionarySetValue(to, key, number);
	CFRelease(number);
}

static OSStatus
encoder_start(object_ref self, object_ref session, CMVideoDimensions size, CFDictionaryRef about)
{
	struct encoder *e = encoder_of(self);
	pthread_t thread;

	(void)about;
	/* (as the device has it) */
	if (size.width < 96 || size.height < 96 || size.width > 2304 || size.height > 2304 || ((size.width | size.height) & 1) != 0 ||
	    size.width * size.height > 2400000) {
		SAY("%dx%d: not a size for the chip\n", size.width, size.height);
		return BAD_PARAMETER;
	}
	e->session = session;
	e->width = (uint32_t)size.width;
	e->height = (uint32_t)size.height;
	e->room = e->width * e->height * 3 / 4 + 0x10000u;
	free(e->coded);
	e->coded = malloc(e->room);
	CFMutableDictionaryRef wanted = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFDictionaryRef surface = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	number_set(wanted, CFSTR("PixelFormatType"), '420v');
	number_set(wanted, CFSTR("Width"), size.width);
	number_set(wanted, CFSTR("Height"), size.height);
	CFDictionarySetValue(wanted, CFSTR("IOSurfaceProperties"), surface);
	OSStatus status = vt.pictures(session, wanted);
	CFRelease(surface);
	CFRelease(wanted);
	if (status != 0 || e->coded == NULL) {
		SAY("%dx%d: its pictures' kind is refused (%d)\n", size.width, size.height, (int)status);
		return status != 0 ? status : NO_MEMORY;
	}
	pthread_mutex_lock(&e->lock);
	if (!e->worker && pthread_create(&thread, NULL, worker_main, e) == 0) {
		pthread_detach(thread);
		e->thread = thread;
		e->worker = true;
	}
	const bool good = e->worker;
	pthread_mutex_unlock(&e->lock);
	SAY("%dx%d: a session%s\n", size.width, size.height, good ? "" : " WITHOUT A WORKER");
	if (poplar_encoder_began != NULL) {
		poplar_encoder_began();
	}
	return good ? 0 : NO_MEMORY;
}

static OSStatus
encoder_encode(object_ref self, object_ref frame, CVPixelBufferRef picture, CMTime at, CMTime lasts, CFDictionaryRef options, uint32_t *info)
{
	struct encoder *e = encoder_of(self);
	struct job j = { .frame = frame, .picture = picture, .at = at, .lasts = lasts };

	if (picture == NULL || vt.kind(picture) != '420v' || vt.width(picture) != e->width || vt.height(picture) != e->height) {
		SAY("a picture of another kind: %#x, %zux%zu\n", picture != NULL ? vt.kind(picture) : 0, picture != NULL ? vt.width(picture) : 0,
		    picture != NULL ? vt.height(picture) : 0);
		return BAD_PICTURE;
	}
	j.key = options != NULL && CFDictionaryGetValue(options, CFSTR("ForceKeyFrame")) == (CFTypeRef)kCFBooleanTrue;
	const double seconds = (at.flags & kCMTimeFlags_Valid) != 0 && at.timescale != 0 ? (double)at.value / at.timescale : 0;

	pthread_mutex_lock(&e->lock);
	while (!e->quit && e->waits + e->flies >= IN_CHIP) {
		pthread_cond_wait(&e->changed, &e->lock);
	}
	if (e->quit || !e->worker || e->failures >= FAILURES) {
		const bool failed = e->failures >= FAILURES;
		pthread_mutex_unlock(&e->lock);
		return failed ? FAILED : BAD_PARAMETER;
	}
	/* the chip counts bits by these times: they go up, and none is 0 */
	j.time = seconds > 0 && seconds < 1e9 ? (uint64_t)(seconds * 1e6) + 1000000 : 1000000;
	j.time = j.time > e->last_time ? j.time : e->last_time + 1000;
	e->last_time = j.time;
	CFRetain(picture);
	e->waiting[e->waits++] = j;
	pthread_cond_broadcast(&e->changed);
	pthread_mutex_unlock(&e->lock);
	if (info != NULL) {
		*info |= INFO_ASYNCHRONOUS;
	}
	return 0;
}

/* None is kept for later: they come by themselves, or are given up after STALL_MS. */
static OSStatus
encoder_complete(object_ref self, CMTime until)
{
	struct encoder *e = encoder_of(self);

	(void)until;
	pthread_mutex_lock(&e->lock);
	while (e->worker && !e->gone && (e->waits + e->flies != 0 || e->handing) && !pthread_equal(e->thread, pthread_self())) {
		pthread_cond_wait(&e->changed, &e->lock);
	}
	pthread_mutex_unlock(&e->lock);
	return 0;
}

static const struct base_class base_table = {
	.version = 1, .storage = sizeof(struct encoder *), .invalidate = encoder_invalidate, .finalize = encoder_finalize,
	.describe = encoder_describe, .copy_property = encoder_copy_property, .set_property = encoder_set_property,
};
static const struct encoder_class class_table = {
	.version = 3, .start = encoder_start, .encode = encoder_encode, .complete = encoder_complete, .copy_supported = encoder_copy_supported,
};
static const struct encoder_table our_table = { .base = &base_table, .encoder = &class_table };

static OSStatus
encoder_create(uint32_t codec, CFAllocatorRef allocator, object_ref *to)
{
	object_ref self = NULL;
	struct encoder *e = calloc(1, sizeof(*e));

	*to = NULL;
	if (codec != 'avc1') {
		free(e);
		return NO_ENCODER;
	}
	if (e == NULL || vt.create(allocator, &our_table, vt.class_id(), &self) != 0 || self == NULL) {
		free(e);
		return NO_MEMORY;
	}
	pthread_mutex_init(&e->lock, NULL);
	pthread_cond_init(&e->changed, NULL);
	e->values = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	e->device = -1;
	*(struct encoder **)vt.storage(self) = e;
	*to = self;
	return 0;
}

static OSStatus
encoder_enlist(create_fn create)
{
	int rating = 1000;
	CFNumberRef number = CFNumberCreate(NULL, kCFNumberIntType, &rating);
	CFStringRef name = CFSTR("com.apple.videotoolbox.videoencoder.h264.poplar");
	const void *keys[] = { CFSTR("CMClassImplementationID"), CFSTR("EncoderID"), CFSTR("EncoderName"), CFSTR("VTIsHardwareAccelerated"),
		CFSTR("IsHardwareAccelerated"), CFSTR("VTRating") };
	const void *values[] = { name, name, CFSTR("H.264 (the phone's video chip)"), kCFBooleanTrue, kCFBooleanTrue, number };
	CFDictionaryRef info = CFDictionaryCreate(NULL, keys, values, 6, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	OSStatus status = vt.enlist('avc1', info, create);

	CFRelease(info);
	CFRelease(number);
	return status;
}

static OSStatus
encoder_elsewhere(uint32_t codec, CFAllocatorRef allocator, object_ref *to)
{
	(void)codec;
	(void)allocator;
	*to = NULL;
	SAY("asked for in a program that has it in its list only: NO\n");
	return NO_ENCODER;
}

/*
 * For a program that writes films: AVFoundation looks for 'avc1' in the program's own list of encoders (VTCopyVideoEncoderList()) before
 * it asks mediaserverd to write, and says -11834 without it. Encoding stays mediaserverd's: nothing is made here.
 */
void
poplar_encoder_list(void)
{
	vt.enlist = (OSStatus (*)(uint32_t, CFDictionaryRef, create_fn))dlsym(RTLD_DEFAULT, "VTRegisterVideoEncoderWithInfo");
	const OSStatus status = vt.enlist != NULL ? encoder_enlist(encoder_elsewhere) : NO_ENCODER;
	SAY("[10C.66] H.264 is %s in this program's own list (%d)\n", status == 0 ? "PUT" : "NOT put", (int)status);
}

/* (the device is there: poplar_decoder_register() has looked) */
void
poplar_encoder_register(void)
{
	static const struct {
		const char *name;
		void **to;
	} wanted[] = {
		{ "VTRegisterVideoEncoderWithInfo", (void **)&vt.enlist },
		{ "VTVideoEncoderGetClassID", (void **)&vt.class_id },
		{ "VTEncoderSessionEmitEncodedFrame", (void **)&vt.emit },
		{ "VTEncoderSessionCreateVideoFormatDescription", (void **)&vt.format },
		{ "VTEncoderSessionSetPixelBufferAttributes", (void **)&vt.pictures },
		{ "CMDerivedObjectCreate", (void **)&vt.create },
		{ "CMBaseObjectGetDerivedStorage", (void **)&vt.storage },
		{ "CVPixelBufferLockBaseAddress", (void **)&vt.lock },
		{ "CVPixelBufferUnlockBaseAddress", (void **)&vt.unlock },
		{ "CVPixelBufferGetBaseAddressOfPlane", (void **)&vt.plane },
		{ "CVPixelBufferGetBytesPerRowOfPlane", (void **)&vt.plane_row },
		{ "CVPixelBufferGetWidth", (void **)&vt.width },
		{ "CVPixelBufferGetHeight", (void **)&vt.height },
		{ "CVPixelBufferGetPixelFormatType", (void **)&vt.kind },
	};

	for (size_t i = 0; i < sizeof(wanted) / sizeof(wanted[0]); i++) {
		*wanted[i].to = dlsym(RTLD_DEFAULT, wanted[i].name);
		if (*wanted[i].to == NULL) {
			SAY("%s is not there: NO ENCODER\n", wanted[i].name);
			return;
		}
	}
	const OSStatus status = encoder_enlist(encoder_create);
	SAY("the chip's encoder is %s for H.264 (%d)\n", status == 0 ? "REGISTERED" : "NOT registered", (int)status);
}
