/*
 * Two clips of a test picture of ffmpeg's (testsrc2) as H.264, High profile, CABAC: small.h264 (320x240, 4 pictures) and
 * big.h264 (1920x1080, 30 pictures, with B pictures). Of each picture, in the order of decoding: where its H.264 is, how long
 * that is, and the CRC-32 of its brightness and its colour (NV12), as ffmpeg has them. For video_test.c.
 */
struct clip_picture { uint32_t at, size, luma, chroma; };

static const struct clip_picture small_pictures[] = {
	{ 0, 2893, 0x1e63333b, 0xd6f50670 },
	{ 2893, 995, 0xbe6c2def, 0xdbd2d332 },
	{ 3888, 929, 0xe09129e8, 0x7bde68f1 },
	{ 4817, 965, 0x94203c59, 0xc342b5c3 },
};

static const struct clip_picture big_pictures[] = {
	{ 0, 12923, 0x3469fb0a, 0xc798fa76 },
	{ 12923, 3852, 0xe2f56ec5, 0x14d75304 },
	{ 16775, 4062, 0x2d7d6592, 0xa179aa85 },
	{ 20837, 3674, 0x3802ced4, 0x5aea7948 },
	{ 24511, 3510, 0x3a8d8968, 0x8ab736c7 },
	{ 28021, 3320, 0x99176523, 0xd7df2b45 },
	{ 31341, 4004, 0x03887026, 0x701ad3da },
	{ 35345, 4030, 0x735b93a1, 0xb57e2514 },
	{ 39375, 4374, 0xa4c8330b, 0x5d805613 },
	{ 43749, 3062, 0xcfb800a8, 0x79e87199 },
	{ 46811, 2427, 0xfd9f7af8, 0x7745bfa2 },
	{ 49238, 4602, 0xa28bd771, 0x7f231eab },
	{ 53840, 3358, 0x67b7f994, 0x13018e30 },
	{ 57198, 2573, 0x2aeac19f, 0xa6bb194a },
	{ 59771, 4492, 0x6ccec6ed, 0x319ac4c3 },
	{ 64263, 4339, 0x2ef1c2a1, 0xfa74d143 },
	{ 68602, 3495, 0x8e429727, 0x2449e015 },
	{ 72097, 2924, 0x9e8ed696, 0x66b4b389 },
	{ 75021, 4860, 0xe832a9ed, 0xfffd2ea4 },
	{ 79881, 3866, 0x4366c25d, 0xaae6254c },
	{ 83747, 3238, 0x7b7c96a3, 0x5e439ad2 },
	{ 86985, 2900, 0x5fde9577, 0x7d51327e },
	{ 89885, 3711, 0xd5d7e99f, 0xb6ae59b6 },
	{ 93596, 4220, 0xcbdcaf3d, 0x92073110 },
	{ 97816, 3976, 0xcf2e352d, 0x4d091264 },
	{ 101792, 3159, 0x2bda841a, 0x4a86cd73 },
	{ 104951, 3086, 0xa60a765d, 0x15ea55b1 },
	{ 108037, 3347, 0x1370b1b3, 0x9bb6bdc6 },
	{ 111384, 3283, 0x7b3db4c2, 0x47c19462 },
	{ 114667, 2914, 0xab6ffe51, 0x0ff68838 },
};

/* The same as HEVC, Main profile: hevc.h265 (1920x1080, 30 pictures; the 12th in the order of decoding is an open place to begin). */
static const struct clip_picture hevc_pictures[] = {
	{ 0, 32584, 0xa1988645, 0x00777b41 },
	{ 32584, 7242, 0xcb135c88, 0x001399f4 },
	{ 39826, 3459, 0xe082fd0f, 0x2c4c7759 },
	{ 43285, 2285, 0x4837bc2f, 0x83f31d13 },
	{ 45570, 633, 0xf2209637, 0xa569fa04 },
	{ 46203, 456, 0x8f9b67c4, 0x99a806ae },
	{ 46659, 1826, 0x106d3c8d, 0xb816c830 },
	{ 48485, 377, 0xf0b90bfd, 0x89393f3b },
	{ 48862, 1849, 0x9120e2d7, 0xa5f861c2 },
	{ 50711, 543, 0xf276f141, 0x2b5dc335 },
	{ 51254, 369, 0xf0a97a60, 0x0a772370 },
	{ 51623, 15117, 0x41459896, 0x88daa5d2 },
	{ 66740, 333, 0x01fd9d41, 0x40028c00 },
	{ 67073, 4954, 0x118cfe36, 0x35ce9c31 },
	{ 72027, 427, 0xde3cc5ec, 0x72bff264 },
	{ 72454, 282, 0x29d8c33e, 0x547f4284 },
	{ 72736, 4139, 0x11ec0fec, 0x73664091 },
	{ 76875, 1108, 0x7145ea89, 0xc206b710 },
	{ 77983, 388, 0xd181766d, 0x5b2f989c },
	{ 78371, 535, 0x5b2da4be, 0xb5b2e707 },
	{ 78906, 571, 0xa3ec170f, 0x2b0ec0e6 },
	{ 79477, 3792, 0xf8875cbe, 0x845c8c25 },
	{ 83269, 784, 0x9a4726aa, 0xdecd86bb },
	{ 84053, 473, 0x75bf61a0, 0x53e0dc35 },
	{ 84526, 12926, 0x051a7242, 0x6dda1200 },
	{ 97452, 4255, 0xc8f1258d, 0x76e7c982 },
	{ 101707, 534, 0xb6701d29, 0xa3d978e7 },
	{ 102241, 2773, 0x8728c2e4, 0x88133a41 },
	{ 105014, 741, 0x22305ab0, 0xda822dcb },
	{ 105755, 470, 0x076cb3f3, 0xee64e8f2 },
};
