/*
 * Backend interface between userland/gpu/eagl.c and userland/gpu/gl_osmesa.c
 * for Sony Xperia XZ1 (poplar / Adreno 540).
 */
#ifndef POPLAR_GL_H
#define POPLAR_GL_H

#include <stdint.h>

struct poplar_gl;

struct poplar_gl *poplar_gl_create(int version);
int poplar_gl_make_current(struct poplar_gl *gl);
void poplar_gl_destroy(struct poplar_gl *gl);
const char *poplar_gl_library(void);
int poplar_gl_surface_texture(struct poplar_gl *gl, uint32_t surface);

/*
 * Two numbers for an IOSurface; as long as both stay the same, nobody has written to its memory
 * (Stage 10C.22; the kernel's sweet_surface_written()). 0: the kernel cannot tell.
 */
int poplar_gl_surface_written(uint32_t surface, uint32_t stamp[2]);

/* eagl.c: another context than CoreAnimation's was this thread's; its own is to be made so again before it is used. */
void poplar_eagl_left(void);

#define POPLAR_CA_FUNCTIONS \
	"clr img ida cim cid mua m1a lrp lrc lra add spl s1a cma bds bco bim c33 c3b c4b c4p c3a c3x c4x bia grl ds4 ds6 " \
	"ds8 ups db2 db4 nb7 n11 n15 n19 n23 n27 vrd vrb sb3 axl rad rac con vcm vdk vlt map mpc crv hue clm hom opa met " \
	"srl ega sdr alt p3c edr hrm lut ovr ovl lub aup alm stl pc0 pc1 prc psl ps0 ps1 psm psr pcr pbl peo bib asg a75 " \
	"a50 atc ipc apl 3dl cst "

#endif
