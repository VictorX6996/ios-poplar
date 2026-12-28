/*
 * /dev/poplar-video: H.264 and HEVC decoded by the phone's video chip (bsd/dev/sweet_poplar_video.c). The same file is in the kernel's
 * patch and in userland/video. One program at a time has the device open. It says the size (OPEN), hands in the bytes of one
 * picture after another, with start codes (DECODE: EAGAIN while the chip has enough; no bytes are the end), and takes the
 * pictures in the order in which they were decoded (TAKE), as NV12 to its own memory. After a jump: FLUSH.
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
	/* the answer: */
	uint32_t state, width, height, flags, copy_us;
	uint64_t time;
};

#define POPLAR_VIDEO_OPEN       _IOW('v', 1, struct poplar_video_open)
#define POPLAR_VIDEO_DECODE     _IOW('v', 2, struct poplar_video_data)
#define POPLAR_VIDEO_TAKE       _IOWR('v', 3, struct poplar_video_picture)
#define POPLAR_VIDEO_FLUSH      _IO('v', 4)

#endif /* _SWEET_POPLAR_VIDEO_H_ */
