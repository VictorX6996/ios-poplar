/* The phone's video chip as its decoder (poplar_decoder.c) and its encoder (poplar_encoder.c) share it in mediaserverd. */
#ifndef POPLAR_CHIP_H
#define POPLAR_CHIP_H

#include <stdint.h>

/* The device for an encoder, which keeps it until chip_release(). -1 after `wait' milliseconds, and errno. */
extern int chip_claim(uint32_t wait);
extern void chip_release(int device);
/* Whoever has it says so with each picture. */
extern void chip_used(void);

extern void poplar_encoder_register(void);
extern void poplar_encoder_list(void);
#endif
