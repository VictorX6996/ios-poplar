/*
 * /dev/poplar-video: H.264 and HEVC decoded by the phone's video chip (bsd/dev/sweet_poplar_video.c). The same file is in the kernel's
 * patch and in userland/video. One program at a time has the device open. It says the size (OPEN), hands in the bytes of one
 * picture after another, with start codes (DECODE: EAGAIN while the chip has enough; no bytes are the end), and takes the
 * pictures in the order in which they were decoded (TAKE), as NV12 to its own memory. After a jump: FLUSH.
 *
 * The other way round, H.264 made of pictures: ENCODE_OPEN instead of OPEN, each picture handed in as NV12 (ENCODE: EAGAIN while
 * the chip has enough), and its H.264 taken with start codes (TAKE_CODED), in the same order. SPS and PPS are before each
 * picture that needs no other.
 */
#ifndef _SWEET_POPLAR_VIDEO_H_
#define _SWEET_POPLAR_VIDEO_H_

#include <stdint.h>
#include <sys/ioccom.h>

#define POPLAR_VIDEO_DEVICE     "/dev/poplar-video"
#define POPLAR_VIDEO_H264       0x61766331u     /* 'avc1' */
#define POPLAR_VIDEO_HEVC       0x68766331u     /* 'hvc1' */

struct poplar_video_open {
	uint32_t codec, width, height, reserved;
};

struct poplar_video_data {
	uint64_t at;
	uint64_t time;                  /* any number: its picture has it too */
	uint32_t size, reserved;
};

enum { POPLAR_VIDEO_NONE, POPLAR_VIDEO_PICTURE, POPLAR_VIDEO_END };

struct poplar_video_picture {
	uint64_t luma, chroma;          /* where to; 0: the picture is thrown away */
	uint32_t luma_row, chroma_row, room_width, room_height;
	uint32_t wait;                  /* so many ms at most, up to 1000 */
	uint32_t surface;               /* the IOSurface it goes into, locked for reading only; 0: any memory */
	uint32_t reserved;
	/* the answer (surface: 0 if it was taken for any memory: then its writing is still to be told) */
	uint32_t state, width, height, flags, copy_us;
	uint64_t time;
};

enum { POPLAR_VIDEO_BASELINE, POPLAR_VIDEO_MAIN, POPLAR_VIDEO_HIGH };

struct poplar_video_encode {
	uint32_t width, height;
	uint32_t bits;                  /* a second */
	uint32_t rate;                  /* pictures a second, times 65536 */
	uint32_t key_every;             /* one that needs no other every so many pictures; 1: all are such */
	uint32_t profile, cavlc, constant;      /* constant: the rate is kept to closely, for sending it at once */
};

struct poplar_video_source {
	uint64_t luma, chroma;
	uint64_t time;                  /* in microseconds, more than the one before had: its H.264 has it too */
	uint32_t luma_row, chroma_row;
	uint32_t key, reserved;         /* key: this one is to need no other */
};

struct poplar_video_coded {
	uint64_t at;
	uint32_t room, wait;
	/* the answer; no bytes: the chip left that picture out */
	uint32_t state, size, flags, copy_us;
	uint64_t time;
};

struct poplar_video_pace { uint32_t bits, rate; };      /* as above; 0: as it is */

#define POPLAR_VIDEO_OPEN       _IOW('v', 1, struct poplar_video_open)
#define POPLAR_VIDEO_DECODE     _IOW('v', 2, struct poplar_video_data)
#define POPLAR_VIDEO_TAKE       _IOWR('v', 3, struct poplar_video_picture)
#define POPLAR_VIDEO_FLUSH      _IO('v', 4)
#define POPLAR_VIDEO_ENCODE_OPEN        _IOW('v', 5, struct poplar_video_encode)
#define POPLAR_VIDEO_ENCODE     _IOW('v', 6, struct poplar_video_source)
#define POPLAR_VIDEO_TAKE_CODED _IOWR('v', 7, struct poplar_video_coded)
#define POPLAR_VIDEO_PACE       _IOW('v', 8, struct poplar_video_pace)
#define POPLAR_VIDEO_DARK       _IOR('v', 9, uint32_t)          /* 1: the screen is off */

#endif /* _SWEET_POPLAR_VIDEO_H_ */
