/*
 * /dev/poplar-audio: userland-kernel audio ABI for Sony Xperia XZ1 (poplar).
 * Adapted from HackiOS / ios-topaz redwood_audio.h (MIT License).
 */
#ifndef _POPLAR_AUDIO_H_
#define _POPLAR_AUDIO_H_

#include <stdint.h>
#include <sys/ioccom.h>

#define POPLAR_AUDIO_DEVICE     "/dev/poplar-audio"
#define POPLAR_AUDIO_RATE       48000
#define POPLAR_AUDIO_CHANNELS   2
#define POPLAR_AUDIO_FRAME      4       /* 16-bit signed LE stereo */

struct poplar_audio_volume {
	uint32_t below;                 /* eighths of a dB below max */
	uint32_t muted;
};

#define POPLAR_AUDIO_SET_VOLUME _IOW('r', 1, struct poplar_audio_volume)

#endif /* _POPLAR_AUDIO_H_ */
