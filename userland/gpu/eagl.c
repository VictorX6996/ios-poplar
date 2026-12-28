/*
 * libredwood-gl.dylib: an OpenGL ES implementation behind iOS's EAGLContext, inside the window
 * server (backboardd; libredwood.dylib loads this when the image has it: build.sh GL=1).
 *
 * CoreAnimation's render server draws with Metal, or else with OpenGL ES, or else with its own
 * software rasterizer (CA::WindowServer::EAGLServer::renderer()). For OpenGL ES it makes an
 * EAGLContext of API 3 and asks six things of it, all of which are replaced here:
 *
 *   -initWithAPI:properties:   ours makes a context of the OpenGL ES library behind us
 *   -API                       3
 *   -setParameter:to:          noted
 *   -getMacroContextPrivate    a table of functions, called as entry(table[0], arguments...) at
 *                              the offsets of iOS's own OpenGLES (src/eagl_slots.txt); ours is
 *                              made by mkeagl.py: each entry counts the call and passes it on,
 *                              except the ones written by hand below (my_gl...)
 *   -texImageIOSurface:target:internalFormat:width:height:format:type:plane:invert:
 *                              the texture bound to `target` is to show what the IOSurface holds
 *   -attachImage:toCoreSurface:invertedRender:
 *                              the texture bound to the target ("image") is to BE the IOSurface:
 *                              what is drawn into it (it becomes a framebuffer's colour
 *                              attachment) is the screen; or it is a picture to be shown
 *
 * A GPU's driver does the last two by using the IOSurface's memory as the texture's, and so it
 * is done here where the library can (poplar_gl_surface_texture(); surface_shared()): nothing
 * is copied, and a frame's end waits for the GPU. Where it cannot (a software driver, a surface
 * the GPU cannot address, a picture to be turned over) the texture is an ordinary one, filled
 * from the IOSurface when that has changed (its seed) and read back into it when a frame ends
 * (glFlush, glFinish), with nothing but OpenGL ES calls. Either way this file does not know
 * what draws: the library is reached through its gl* functions and the functions of poplar_gl.h.
 *
 * Where CoreAnimation relies on iOS's library being what it is, this stands in between:
 * blue-first pixels into a texture called GL_RGBA (internal_format()), shaders that read
 * textures at coordinates in pixels (my_glShaderSource()), and draws made with no program
 * (plain_draw_begin()).
 *
 * What CoreAnimation asks of OpenGL ES is written down as it goes (the log lines "poplar-gl:"):
 * strings and limits it reads, texture formats and sizes, calls and triangles per frame. More
 * with the kernel's boot-args: gltrace=FIRST-LAST writes down every call of those frames (lines
 * "gl:"; with each draw what it is made of -- the texture, the first corners -- and after it a
 * pixel or two of the framebuffer; gltrace_lit=1: and how much of the framebuffer is not black);
 * gltrace_at=SECONDS does so for the first frame that long after the window server started,
 * gltrace_draws=N for the first frame after one of N draws, gltrace_function=N[,K] for the frame
 * after the Kth draw CoreAnimation makes of its function N with no program, gltrace_frames=N for
 * N frames from any of them on; gltrace_place=X0,Y0,X1,Y1 writes down, of those frames, only the draws whose corners
 * reach into that rectangle, a line each (lines "gl-at:"; writing everything down is slow, and a
 * window server that is slow draws other frames), gltrace_look=1 adds the pixel each of them
 * left in the middle of itself; glcensus=1 keeps count of the draws CoreAnimation makes with no
 * program and of the functions it asks for in vain (see census_draw()); glshaders=1 writes down
 * the text of every shader, glshow=TEXTURE puts that texture over the corner of the picture, glplain=0 leaves the
 * draws without a program alone, glcopy=1 copies every IOSurface as if the library could not
 * share one, glwait=1 waits for the GPU at the end of every frame and glwait=0 never (see
 * wait_for_frames), glfetch=0 keeps EXT_shader_framebuffer_fetch from CoreAnimation (see
 * fetch_offered), glgroup=0 leaves vibrant layers inside groups as they were (see group_draw_begin()), glprecision=0 leaves the shaders' "lowp" and "mediump" as they are (see all_highp), glenv=NAME=VALUE puts that into the environment for the library to find
 * (its own switches: FD_MESA_DEBUG=sysmem, say), vblur=0 blurs nothing whose radius varies and
 * vblur=2 paints such blurs by their masks instead (see vblur_on), glsamples=0 notes nothing of where the time goes in Mesa (see sampler()), glframes=1 writes a line for
 * every frame (see frame_end()).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOSurface/IOSurfaceRef.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/semaphore.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#include "poplar_gl.h"

/* ---- OpenGL ES: the types, the few names used here, the library's functions --------------------- */

typedef unsigned int GLenum, GLbitfield, GLuint;
typedef int GLint, GLsizei, GLfixed, GLclampx;
typedef unsigned char GLboolean, GLubyte;
typedef signed char GLbyte;
typedef short GLshort;
typedef unsigned short GLushort, GLhalf;
typedef float GLfloat, GLclampf;
typedef double GLdouble, GLclampd;
typedef char GLchar;
typedef void GLvoid;
typedef long GLintptr, GLsizeiptr;
typedef int64_t GLint64;
typedef uint64_t GLuint64;
typedef struct __GLsync *GLsync;
typedef void *GLeglImageOES;
typedef void (*GLDEBUGPROC)(GLenum, GLenum, GLuint, GLenum, GLsizei, const GLchar *, const void *);
typedef GLDEBUGPROC GLDEBUGPROCKHR;

#define GL_TRIANGLES                    0x0004
#define GL_TRIANGLE_STRIP               0x0005
#define GL_TRIANGLE_FAN                 0x0006
#define GL_UNPACK_ROW_LENGTH            0x0cf2
#define GL_UNPACK_ALIGNMENT             0x0cf5
#define GL_PACK_ROW_LENGTH              0x0d02
#define GL_PACK_ALIGNMENT               0x0d05
#define GL_TEXTURE_2D                   0x0de1
#define GL_TEXTURE_MAG_FILTER           0x2800
#define GL_TEXTURE_MIN_FILTER           0x2801
#define GL_TEXTURE_WRAP_S               0x2802
#define GL_TEXTURE_WRAP_T               0x2803
#define GL_VIEWPORT                     0x0ba2
#define GL_FLOAT                        0x1406
#define GL_UNSIGNED_SHORT               0x1403
#define GL_ACTIVE_UNIFORMS              0x8b86
#define GL_UNSIGNED_BYTE                0x1401
#define GL_RGBA                         0x1908
#define GL_VENDOR                       0x1f00
#define GL_RENDERER                     0x1f01
#define GL_VERSION                      0x1f02
#define GL_EXTENSIONS                   0x1f03
#define GL_TEXTURE_BINDING_2D           0x8069
#define GL_BGRA                         0x80e1
#define GL_INFO_LOG_LENGTH              0x8b84
#define GL_COMPILE_STATUS               0x8b81
#define GL_LINK_STATUS                  0x8b82
#define GL_SHADING_LANGUAGE_VERSION     0x8b8c
#define GL_FRAGMENT_SHADER              0x8b30
#define GL_TEXTURE                      0x1702
#define GL_READ_FRAMEBUFFER             0x8ca8
#define GL_DRAW_FRAMEBUFFER             0x8ca9
#define GL_READ_FRAMEBUFFER_BINDING     0x8caa
#define GL_DRAW_FRAMEBUFFER_BINDING     0x8ca6
#define GL_COLOR_BUFFER_BIT             0x4000
#define GL_ARRAY_BUFFER_BINDING         0x8894
#define GL_ELEMENT_ARRAY_BUFFER_BINDING 0x8895
#define GL_NEAREST                      0x2600
#define GL_LINES                        0x0001
#define GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE 0x8cd0
#define GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME 0x8cd1
#define GL_COLOR_ATTACHMENT0            0x8ce0
#define GL_FRAMEBUFFER_COMPLETE         0x8cd5
#define GL_FRAMEBUFFER                  0x8d40
#define GL_SYNC_GPU_COMMANDS_COMPLETE   0x9117
#define GL_SYNC_FLUSH_COMMANDS_BIT      0x00000001

#define ASKED_KINDS     32              /* kinds of frames told apart by who asked for them (asked_for()) */
#define ASKED_FROM      16              /* ... the callers kept of each */

#define TOUCHED         6               /* targets whose drawn boxes are kept between flushes (read_flush()) */
#define TOUCHED_BOXES   48
#define READ_BOXES      8               /* ... boxes a single draw is taken apart into */
#define PLACINGS        128             /* ... programs whose matrix is known */

#define VBLUR_LEVELS    8               /* levels of a blur whose radius varies, the picture itself included */
#define VBLUR_CHAINS    6               /* ... such blurs kept track of at a time */

struct eagl;
static int eagl_tracing;                /* this frame's calls are written down (boot-arg gltrace=FIRST-LAST) */
static int frame_lines;                 /* boot-arg glframes=1: a line for every frame (see frame_end()) */
static int latency_lines;               /* boot-arg touch_lat=1: when every frame began and ended (see frame_end()) */
static uint64_t slow_calls_us;          /* boot-arg glslow=US: a line for every call that takes longer (eagl_leave()) */
static uint64_t call_began_us;          /* (when the call in progress began) */
static uint64_t now_us(void);
static void eagl_trace(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void eagl_trace_floats(const float *values, int count);
static void eagl_enter(struct eagl *e, unsigned offset);
static void eagl_leave(struct eagl *e, unsigned offset);
static long eagl_missing(void *context, unsigned offset);
#define EAGL_ENTER(context, offset)     eagl_enter(context, offset)
#define EAGL_LEAVE(context, offset)     eagl_leave(context, offset)

#define EAGL_GEN_DECLARATIONS
#include "eagl_gen.h"
#undef EAGL_GEN_DECLARATIONS

static void
say(const char *format, ...)
{
	char line[1024];
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 1) {
		n = sizeof(line) - 1;
	}
	write(2, line, (size_t)n);
}

static void
eagl_trace(const char *format, ...)
{
	char line[512] = "gl: ";
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line + 4, sizeof(line) - 4, format, ap) + 4;
	va_end(ap);
	write(2, line, n > (int)sizeof(line) - 1 ? sizeof(line) - 1 : (size_t)n);
}

static void
eagl_trace_floats(const float *values, int count)
{
	char line[512] = "gl:    ";
	int n = 7;

	for (int i = 0; i < count && i < 16 && n < 480; i++) {
		n += snprintf(line + n, sizeof(line) - (size_t)n, " %g", (double)values[i]);
	}
	line[n++] = '\n';
	write(2, line, (size_t)n);
}

static uint64_t
now_us(void)
{
	static mach_timebase_info_data_t base;

	if (base.denom == 0) {
		mach_timebase_info(&base);
	}
	return mach_absolute_time() * base.numer / base.denom / 1000;
}

/* ---- a context -------------------------------------------------------------------------------- */

#define SLOTS           0x440           /* entries of the table: more than iOS's has (checked below) */

/* (a vibrant layer inside a group: see group_draw_begin()) */
#define GROUP_TEXTURES  8192
enum { GROUP_NONE, GROUP_FRESH, GROUP_VIBRANT };
struct group_texture {
	uint8_t state;                  /* GROUP_FRESH: cleared, nothing drawn in it since; GROUP_VIBRANT: a vibrant layer's coverage */
	GLfloat colours[20];            /* ... and that layer's colour matrix */
	bool nothing;                   /* what it was cleared to is see-through: what is behind it counts */
	bool boxed;                     /* only a part of it was cleared, this one; the rest holds what was drawn before */
	GLint box[4];
};
#define VEILS           4
struct veil {                           /* what vibrant layers in a group cover (veil_for()) */
	GLuint of;                      /* the group (0: unused) */
	GLuint texture, framebuffer;    /* ours, as large as the group */
	GLsizei width, height;
	GLfloat colours[20];            /* the layers' colour matrix */
	unsigned used;                  /* the frame it was last used in */
};
static unsigned veil_covered, veil_taken, veil_short; /* layers so kept; draws that took away from them; laid in one draw */
static int group_vibrant_on = 1;        /* boot-arg glgroup=0 */
static unsigned group_covered, group_laid, group_flattened;    /* (glframes=1) this frame's */

/* A texture that stands for an IOSurface. */
struct image {
	unsigned alpha_samples, opaque_samples;
	bool sampled_alpha;
	uint8_t grid[256][4];
	GLuint texture;
	IOSurfaceRef surface;
	bool target;                    /* drawn into (attachImage) rather than shown (texImageIOSurface) */
	bool invert, drawn;
	bool shared;                    /* the texture is the surface's memory: nothing to copy */
	GLuint mirror;                  /* a texture that is the surface's memory, which the GPU copies the frame into (blit_targets) */
	bool wrapped;                   /* the surface is memory of somebody's with a surface made around it */
	bool alpha_first;               /* its pixels are opacity, blue, green, red in memory: see my_attachImage() */
	bool painted;                   /* something has been drawn into it (it is a target in fact, not only in name) */
	unsigned begun;                 /* the frame of the last draw into it, and one (covering_draw()) */
	unsigned looked;                /* ... the frame in which that memory was last looked at, */
	uint64_t sum;                   /* ... and what it added up to */
	unsigned quiet;                 /* ... how many sums in a row came out the same */
	uint32_t stamp[2];              /* ... and the kernel's numbers from before that sum (poplar_gl_surface_written()) */
	bool stamped, unsure;           /* ... which there are; ... which have been wrong once */
	unsigned trusted;               /* ... looks in a row that were spared because of them */
	bool sub_ok;                    /* ... refilled with glTexSubImage2D (until that fails) */
	GLenum to, internal, format, type;
	uint32_t plane, seed;
	GLsizei width, height;
};

struct eagl {
	void *table[SLOTS];             /* [0] is the context itself: what every entry gets as its first argument */
	id object;                      /* the EAGLContext */
	struct poplar_gl *gl;
	unsigned long api;
	struct image *images;           /* the textures with an IOSurface; it grows, so no pointer into it outlives image_new() */
	GLuint *image_names;            /* ... and their names alone, which are looked through at every bind */
	unsigned image_count, image_room, image_most;
	GLuint framebuffer;             /* the one bound */
	GLuint colour;                  /* ... and the texture that is its colour attachment (0: none, or no texture) */
	GLuint reader;                  /* a framebuffer of ours, to read a texture back */
	GLuint writer;                  /* ... and one to copy a frame into its surface with (blit_targets) */
	GLuint panels[2];               /* textures that are the panel's buffers (panel_draw()) */
	IOSurfaceRef panel_of[2];       /* ... and the display's surface each goes with (held) */
	unsigned shrunk, unshrunk;
	GLuint program;                 /* the one in use, as CoreAnimation has it */
	GLuint plain, lookup;           /* programs of ours for when that is none (plain_draw_begin()) */
	GLint plain_matrix, plain_textured, lookup_matrix;
	GLuint vibrant, masking;        /* two more: what a colour matrix does to what is behind, and to the layer */
	bool no_vibrant;                /* the first of the two could not be made */
	GLint vibrant_matrix, vibrant_colours, masking_matrix, masking_colours;
	GLbitfield unclear;             /* a glClear put off until the next draw (clear_now()), and what it was to be made with */
	GLint unclear_box[4];
	GLfloat unclear_colour[4];
	GLboolean unclear_boxed;
	GLboolean unclear_mask[4];
	struct group_texture *groups;   /* CoreAnimation's textures: which are groups with a vibrant layer in them (group_draw_begin()) */
	GLuint group_cover, group_over, group_flat;     /* ... and our programs for them */
	bool group_failed;
	GLint group_cover_matrix, group_cover_texmat, group_over_matrix, group_over_texmat, group_over_colours;
	GLint group_flat_matrix, group_flat_colour;
	GLboolean group_blend;          /* the blending a draw of those had, to be put back after it */
	GLint group_blend_func[4];
	struct veil veils[VEILS], veil_screen;  /* and the one that is being laid, as it is on the screen */
	GLuint veil_over, veil_put, veil_tint;
	bool veil_failed;
	GLint veil_over_matrix, veil_over_colours, veil_put_matrix, veil_tint_matrix, veil_tint_texmat, veil_tint_colours;
	GLuint box;                     /* and one that makes a picture eight times smaller */
	GLint box_matrix, box_places;
	GLuint halve, vblur;            /* and two for the blur whose radius varies (vblur_level(), vblur_draw_begin()) */
	GLint halve_texel, vblur_matrix, vblur_radius, vblur_levels, vblur_normalize, vblur_paint;
	struct vblur_chain {
		GLuint picture;         /* CoreAnimation's texture, the first level (0: unused) */
		GLsizei width, height;
		GLuint level[VBLUR_LEVELS], framebuffer[VBLUR_LEVELS];  /* ours, from the second on (index 1 up) */
		GLsizei level_width[VBLUR_LEVELS], level_height[VBLUR_LEVELS];
		int made;               /* how many levels are made of the present picture, the first included */
		unsigned used;          /* the frame it was last used in */
	} chains[VBLUR_CHAINS];
	struct {                        /* what is behind a vibrant layer, copied (under_ready()) */
		GLuint texture, of;     /* ours, as large as the largest target; the target the copy is of */
		GLsizei width, height;
		GLint box[4];           /* what of it was copied, left, bottom, right, top */
		unsigned frame, draws, clears;  /* when: anything drawn since spoils it, but for */
		int count;              /* ... draws of this kind elsewhere, */
		GLint drawn[READ_BOXES][4];     /* ... here */
		bool bound, failed;
	} under;
	struct {                        /* the draw that is being made, as CoreAnimation gave it */
		GLenum mode, type;
		const void *indices;
		GLint first;
		GLsizei count;
	} given;
	bool vblur_bound;               /* a draw of ours has textures of its own on units 2 to 5 */
	unsigned unit;                  /* the texture unit being spoken of */
	GLuint bound[8];                /* the 2D texture bound to each of the first units */
	const GLfloat *matrix;          /* where CoreAnimation keeps the matrix it gives its programs */
	struct {
		const void *pointer;
		GLsizei stride;
		GLint size;
		GLenum type;
	} arrays[8];                    /* the vertex arrays, as given */
	bool in_frame;
	struct {                        /* what the line a frame gets with glframes=1 says (frame_end()) */
		bool taken, boxed;      /* the first draw or clear into the display's picture seen; scissored */
		GLint box[4];
		uint32_t surface;       /* that picture's IOSurface */
		unsigned vrd, vrb, into_display;
		unsigned solid_spans, blended_spans;    /* line draws into it with blending off and on (glyphs' spans) */
		unsigned solid_ends, blended_ends;      /* ... and their lines' ends */
		unsigned other_spans, other_ends;       /* line draws into other targets */
	} line;
	/* a frame's worth */
	unsigned calls, draws, triangles, uploads, clears, last_draws;
	uint64_t upload_bytes, began, attaching, flushing, finishing, tail_flush, tail_finish, last_end;
	/* everything so far */
	unsigned frames, shaders, programs, errors, shared, refused;
	uint64_t all_calls, all_draws, all_triangles, readback_us, wait_us, attach_us, flush_us, frame_us;
	uint64_t gl_us, gl_t0;                               /* time inside GL calls */
	unsigned most_calls, most_triangles;
	struct asked {                  /* a kind of frame: into what, how much, and who asked (asked_for()) */
		void *from[ASKED_FROM];
		int depth;
		uint32_t surface;       /* the last of them */
		unsigned surfaces;      /* how often that was another than before */
		GLsizei width, height;
		unsigned size;          /* 0: up to 5 draws, 1: up to 20, 2: more */
		unsigned count;         /* since the last lines about them, as are the times */
		uint64_t wall_us, cpu_us;
	} asked[ASKED_KINDS];
	unsigned asked_count, asked_lost, asked_told;
	struct touched {                /* what was drawn into a texture since the last flush (read_flush()) */
		GLuint texture;
		unsigned count;
		bool all;               /* anywhere */
		GLint box[TOUCHED_BOXES][4];
	} touched[TOUCHED];
	unsigned touched_count;
	bool touched_lost;              /* no room for a target: everything counts as drawn */
	bool read_wanted;               /* a flush is held back for the next draw */
	GLuint nothing;                 /* a texture with nothing in it (nothing_read()) */
	unsigned nothing_units;         /* ... and the units it is bound to for this draw */
	unsigned nothing_reads, renewed;
	GLint array_buffer;             /* the buffer the first vertex array is in (0: memory) */
	unsigned reads, reads_flushed, reads_blind, reads_other;
	struct placing {                /* the matrix each program was last given */
		GLuint program;
		GLint location;
		bool known;
		bool own_place;         /* it reads the picture where it draws, by its own position (texcoordD) */
		GLfloat matrix[16];
	} placings[PLACINGS];
	uint64_t asked_cpu;             /* this thread's time at the last frame's end */
	const char *sources[64];        /* the text of the shaders being made, by name modulo this */
	bool fragment[64];              /* ... and which of the two kinds each is */
	unsigned plain_said;
};

static unsigned trace_first, trace_last;        /* the frames whose calls are written down */
static uint64_t trace_at;                       /* ... or the first frame from this time on (now_us()) */
static unsigned trace_draws;                    /* ... or the first frame after one of so many draws */
static unsigned trace_frames = 1, trace_left;   /* ... and how many frames from there on */
static int trace_lit;                           /* boot-arg gltrace_lit=1: count the lit pixels after every traced draw (slow) */
static int trace_function = -1, trace_function_after = 1;       /* boot-arg gltrace_function=N[,K]: the frames after the Kth draw ... */
static int trace_function_met;                                  /* ... CoreAnimation makes of its function N with no program */
static float trace_place[4];                    /* boot-arg gltrace_place=X0,Y0,X1,Y1: of those frames, only the draws that touch this */
static int trace_placed, trace_placing;         /* ... is set; ... and this frame is one of them */
static int trace_look;                          /* boot-arg gltrace_look=1: ... and what each of them left in the middle of itself */
static float trace_middle[2];                   /* ... which is here, as CoreAnimation counts */
static int layer_probe;
static unsigned layer_samples, layer_epoch, layer_begin, layer_counts[5];
static unsigned layer_seen[64];
static int trace_listed;                        /* the draw at hand is one of them */
static int all_shaders;                         /* boot-arg glshaders=1: the text of every shader, not of the first two */
static struct group_texture *group_of(struct eagl *e, GLuint texture);
static void veil_clear(struct eagl *e);
static __thread struct eagl *current;
static struct eagl *contexts[8];
static uint32_t slot_calls[SLOTS];
static uint64_t slot_us[SLOTS];         /* topaz: time spent in each entry */

/*
 * Where a draw's time goes (Stage 10C.19): in Mesa for the first draw into a target, the first with a program, and
 * the others; and around Mesa, in here. Of every 8th frame's draws also the processor's time: less than that is waiting.
 */
struct eagl;
static void cost_say(const struct eagl *e);
static struct cost {
	uint64_t us[3], sampled[3], processor[3], around;
	unsigned draws[3], slow[3];
	GLuint target, program;
	uint64_t looked_us, looked_bytes, filled_us;
	unsigned looks, changed;
	unsigned spared, untold, missed;        /* looks the kernel's word was enough for; it had none; it was wrong */
	uint64_t asked_us, flushed_us, cleared_us;
	unsigned flushes;
} cost;
static int check_errors = 1;            /* ask the library for an error after every call (the first frames) */
static int share_surfaces = 1;          /* boot-arg glcopy=1: 0 */
/*
 * A frame is not drawn into its surface's memory but into a texture of the library's own, and the
 * GPU copies it into the surface at the frame's end (one blit; the display's driver waits for that
 * submission, as it waited for the frame's last draw). Drawn into the surface's memory directly,
 * frames came out with parts of them missing, every other frame for a while -- Control Center's
 * modules, the home screen's icons -- where CoreAnimation reads the picture it is drawing to draw
 * over it (EXT_shader_framebuffer_fetch, the colour matrix over what is behind: our vibrant program);
 * a texture of the library's own does not show that, as a copy by the processor did not (glcopy=1).
 * Boot-arg glblit=0: the surface's memory, as before.
 */
static int blit_targets = 1;
static int fresh_pictures = 1;          /* a label's picture is new each time it is cleared (nothing_read(), clear_now()) */
static int trials;                      /* backboardd: fresh_pictures as asked for, plus 1 (trial_choose()) */
extern unsigned poplar_trial;           /* Mesa's, a5xx/fd5_gmem.c */
static int shrink_targets;              /* backboardd: the kernel has buffers of the panel's size for the display's surfaces (panel_draw()) */
static uint32_t panel_ids[2];
static int target_rgba = 1;             /* boot-arg gltarget_bgra=1: 0 (keep GL_RGBA so a5xx 2D BLIT2D handles glCopyTexSubImage2D) */
/*
 * A frame that is handed to the display must have been drawn. The display's driver waits for
 * the GPU itself before it puts a surface on the panel, on a thread of its own, and says so in
 * the registry ("RedwoodWaitsForGPU"); the window server is then at its next frame meanwhile.
 * With a driver that does not, the frame is waited for here (glFinish). Boot-arg glwait=1:
 * here in any case; glwait=0: nowhere, to see what the waiting costs (and frames half drawn).
 */
static int wait_for_frames = 1;
static int sync_frames = 1;             /* boot-arg glsync=0 (a test): a frame's end does not push what Mesa holds back (frame_end()) */
/*
 * EXT_shader_framebuffer_fetch -- a fragment shader reads the pixel it is about to write -- is
 * what CoreAnimation draws a number of things with where the library offers it: the shadows
 * under the home screen's labels, when they are of the kind that darkens only what is light,
 * are quads that read the picture and write it back, and a colour matrix over what is there
 * (the Search field's text) is one draw instead of a copy and a draw. Without the extension
 * CoreAnimation does the same with what OpenGL ES always has, at four times the submissions
 * for a home screen. (Mesa's driver for this GPU drew the first triangle of each such quad
 * with pixels of another tile, fragments of other icons under the labels, until it was given a
 * flush before the first draw that reads the picture after one that does not:
 * tools/mesa/freedreno-darwin.patch, fd6_draw.cc.) Boot-arg glfetch=0 keeps the extension from
 * CoreAnimation, to see the difference.
 */
static int fetch_offered = 1;
static int under_copies = 1;            /* boot-arg glunder=0: without the fetch, vibrant layers are left out, as before 10C.34 */
static int picture_reads = 2;           /* boot-arg glreads=0: a flush before a draw that reads the picture ends it; 1: it is only a flush (read_flush()) */
static int tight_draws = 1;             /* boot-arg gltight=0: draws are not kept to the box they cover (keep_begin()) */
static struct {
	unsigned kept, blind, left_out;
} tight;                                /* draws kept to their box, those of which none is known, "lub" left out with a picture bound */

#define GL_SCISSOR_TEST                 0x0c11
#define GL_SCISSOR_BOX                  0x0c10
#define GL_COLOR_CLEAR_VALUE            0x0c22

static const char *eagl_slot_name(unsigned offset);
static void census_report(void);
static void clear_now(struct eagl *e);
static void badge_flushed(struct eagl *e);
static const GLfloat *badge_numbers(unsigned function);

/*
 * Where the processor is in Mesa (Stage 10C.20): in a busy picture, one of 8, a thread stops the drawing one each
 * millisecond, notes its program counter and callers, and lets it go. The log gets offsets, "m" in Mesa and "g"
 * in here; the names are in osmesa-raw-syms.txt of the same build. In front: T the first draw into a target, P the
 * first with a program, D another, or the slot of another call.
 */
#define SAMPLES_MOST    2400
#define SAMPLES_FROM    1000            /* the pictures before belong to the start */
#define SAMPLE_DEEP     9
static struct {
	semaphore_t wake;
	thread_act_t thread;
	uintptr_t low, high, mesa, mesa_end, here, here_end;
	volatile unsigned frame, inside;
	unsigned targets;
	volatile unsigned told;
	bool off, on;
} samples;

static unsigned
sample_take(uintptr_t *at, unsigned *inside)
{
	arm_thread_state64_t state;
	mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
	unsigned n = 0;

	/* (nothing here may need a lock: the thread that is stopped may hold it) */
	if (thread_suspend(samples.thread) != KERN_SUCCESS) {
		return 0;
	}
	*inside = samples.inside;
	if (*inside != 0 && thread_get_state(samples.thread, ARM_THREAD_STATE64, (thread_state_t)&state, &count) == KERN_SUCCESS) {
		uintptr_t from = arm_thread_state64_get_sp(state), frame = arm_thread_state64_get_fp(state);
		at[n++] = arm_thread_state64_get_pc(state);
		at[n++] = arm_thread_state64_get_lr(state);
		while (n < SAMPLE_DEEP && from >= samples.low && frame >= from && frame % 8 == 0 && frame <= samples.high - 16) {
			at[n++] = ((const uintptr_t *)frame)[1];
			from = frame + 16;
			frame = ((const uintptr_t *)frame)[0];
		}
	}
	thread_resume(samples.thread);
	return n;
}

static int
sample_text(char *line, size_t room, const uintptr_t *at, unsigned n, unsigned inside)
{
	int length = inside < 256 ? snprintf(line, room, " %x", inside) : snprintf(line, room, " %c", (char)(inside >> 8));

	for (unsigned k = 0; k < n && length < (int)room; k++) {
		uintptr_t a = at[k];
		bool mesa = a >= samples.mesa && a < samples.mesa_end, here = a >= samples.here && a < samples.here_end;
		length += mesa || here ? snprintf(line + length, room - (size_t)length, "%c%lx", mesa ? 'm' : 'g',
		    (unsigned long)(a - (mesa ? samples.mesa : samples.here))) : snprintf(line + length, room - (size_t)length, "-");
	}
	return length < (int)room ? length : (int)room - 1;
}

static void *
sampler(void *unused)
{
	mach_timebase_info_data_t base;

	(void)unused;
	mach_timebase_info(&base);
	uint64_t between = 1000000ull * base.denom / base.numer;
	for (;;) {
		char line[170];
		int length = 0;
		unsigned held = 0;

		semaphore_wait(samples.wake);
		unsigned frame = samples.frame;
		for (unsigned look = 0; look < 80 && samples.frame == frame && samples.told < SAMPLES_MOST; look++) {
			uintptr_t at[SAMPLE_DEEP];
			unsigned inside = 0, n;

			mach_wait_until(mach_absolute_time() + between);
			if (samples.inside == 0 || (n = sample_take(at, &inside)) == 0) {
				continue;
			}
			samples.told++;
			length += sample_text(line + length, 80, at, n, inside);
			if (++held == 2) {
				say("poplar-gl: [10C.20] at%s\n", line);
				length = 0;
				held = 0;
			}
		}
		if (held != 0) {
			say("poplar-gl: [10C.20] at%s\n", line);
		}
	}
	return NULL;
}

/* The end of the text of the library that `address' is in, and its beginning. */
static bool
sample_library(const void *address, uintptr_t *begins, uintptr_t *ends)
{
	Dl_info info;

	if (address == NULL || dladdr(address, &info) == 0 || info.dli_fbase == NULL) {
		return false;
	}
	const struct mach_header_64 *header = info.dli_fbase;
	const uint8_t *command = (const uint8_t *)(header + 1);
	for (uint32_t i = 0; i < header->ncmds; i++, command += ((const struct load_command *)command)->cmdsize) {
		const struct segment_command_64 *segment = (const struct segment_command_64 *)command;
		if (segment->cmd == LC_SEGMENT_64 && strcmp(segment->segname, "__TEXT") == 0) {
			*begins = (uintptr_t)header;
			*ends = *begins + segment->vmsize;
			return true;
		}
	}
	return false;
}

static void
samples_begin(void)
{
	pthread_attr_t attributes;
	pthread_t thread;

	samples.off = true;
	samples.high = (uintptr_t)pthread_get_stackaddr_np(pthread_self());
	samples.low = samples.high - pthread_get_stacksize_np(pthread_self());
	samples.thread = pthread_mach_thread_np(pthread_self());
	if (!sample_library(dlsym(RTLD_DEFAULT, "OSMesaCreateContextAttribs"), &samples.mesa, &samples.mesa_end) ||
	    !sample_library((const void *)&samples_begin, &samples.here, &samples.here_end) ||
	    semaphore_create(mach_task_self(), &samples.wake, SYNC_POLICY_FIFO, 0) != KERN_SUCCESS) {
		say("poplar-gl: [10C.20] no samples: a library or the semaphore is missing\n");
		return;
	}
	pthread_attr_init(&attributes);
	pthread_attr_set_qos_class_np(&attributes, QOS_CLASS_USER_INTERACTIVE, 0);
	pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
	samples.on = pthread_create(&thread, &attributes, sampler, NULL) == 0;
	samples.off = !samples.on;
	pthread_attr_destroy(&attributes);
	say("poplar-gl: [10C.20] samples of the drawing thread: %s\n", samples.on ? "on" : "no thread for them");
}

/* A draw, of `kind' (struct draw_cost); the 10th target of a picture makes it a busy one. */
static void
sample_draw(unsigned frame, unsigned kind)
{
	if (samples.off) {
		return;
	}
	samples.inside = (unsigned)"TPD"[kind] << 8;
	if (samples.frame != frame) {
		samples.frame = frame;
		samples.targets = 0;
	}
	if (frame % 8 != 4 || frame < SAMPLES_FROM || kind != 0 || samples.told >= SAMPLES_MOST || ++samples.targets != 10) {
		return;
	}
	if (!samples.on) {
		samples_begin();
	}
	if (samples.on && samples.thread == pthread_mach_thread_np(pthread_self())) {
		semaphore_signal(samples.wake);
	}
}

void
poplar_eagl_left(void)
{
	current = NULL;
}

static void
eagl_enter(struct eagl *e, unsigned offset)
{
	if (current != e) {
		if (!poplar_gl_make_current(e->gl)) {
			say("poplar-gl: the context cannot be made this thread's\n");
		}
		current = e;
	}
	slot_calls[offset / 8]++;
	e->calls++;
	samples.inside = offset / 8;
	e->gl_t0 = now_us();
	if (slow_calls_us != 0) {
		call_began_us = e->gl_t0;
	}
}

static void
eagl_leave(struct eagl *e, unsigned offset)
{
	GLenum error;

	if (check_errors && offset != 0x338 && (error = glGetError()) != 0) {
		if (e->errors++ < 60) {
			say("poplar-gl: %s: error %#x\n", eagl_slot_name(offset), error);
		}
	}
	{
		uint64_t dt = now_us() - e->gl_t0;
		if (e->in_frame) {
			e->gl_us += dt;
		}
		slot_us[offset / 8] += dt;
	}
	samples.inside = 0;
	if (slow_calls_us != 0) {
		uint64_t now = now_us();

		/* "tl: slow NAME US at US, frame N": a call that took long, and when it ended (tools/frames.py) */
		if (now - call_began_us >= slow_calls_us) {
			say("tl: slow %s %llu at %llu, frame %u%s\n", eagl_slot_name(offset), now - call_began_us, now, e->frames + 1,
			    e->in_frame ? "" : " (before its first draw)");
		}
	}
}

/* An entry the library has no function for: say so, once an entry. */
static long
eagl_missing(void *context, unsigned offset)
{
	struct eagl *e = context;

	eagl_enter(e, offset);
	if (slot_calls[offset / 8] == 1) {
		say("poplar-gl: CALLED AND NOT THERE: entry %#x, %s\n", offset, eagl_slot_name(offset));
	}
	return 0;
}

static struct eagl *
context_of(id object)
{
	for (unsigned i = 0; i < sizeof(contexts) / sizeof(contexts[0]); i++) {
		if (contexts[i] != NULL && contexts[i]->object == object) {
			return contexts[i];
		}
	}
	return NULL;
}

/* ---- what CoreAnimation asks for: kept for the summary ------------------------------------------- */

struct format_use {
	GLenum internal, format, type;
	unsigned count, widest, tallest;
	const char *how;
};
static struct format_use formats[48];
static unsigned widest_texture, tallest_texture;

static void
note_format(const char *how, GLenum internal, GLenum format, GLenum type, GLsizei width, GLsizei height)
{
	struct format_use *use = NULL;

	for (unsigned i = 0; i < sizeof(formats) / sizeof(formats[0]); i++) {
		if (formats[i].count == 0 || (formats[i].how == how && formats[i].internal == internal &&
		    formats[i].format == format && formats[i].type == type)) {
			use = &formats[i];
			break;
		}
	}
	if ((unsigned)width > widest_texture) {
		widest_texture = (unsigned)width;
	}
	if ((unsigned)height > tallest_texture) {
		tallest_texture = (unsigned)height;
	}
	if (use == NULL) {
		return;
	}
	if (use->count++ == 0) {
		use->how = how;
		use->internal = internal;
		use->format = format;
		use->type = type;
		say("poplar-gl: a new kind of texture: %s, internal format %#x, format %#x, type %#x, %d x %d\n", how, internal,
		    format, type, width, height);
	}
	if ((unsigned)width > use->widest) {
		use->widest = (unsigned)width;
	}
	if ((unsigned)height > use->tallest) {
		use->tallest = (unsigned)height;
	}
}

/*
 * Who asks for frames: at the home screen there are a dozen for each picture shown, most of them small
 * (Stage 10C.16). A kind is a target's size, an amount and a chain of callers. The time of the processor is all of
 * this thread's since the frame before, so it includes what CoreAnimation does between them.
 */
static void
asked_for(struct eagl *e, const struct image *target, uint64_t wall_us)
{
	void *from[ASKED_FROM];
	int depth = backtrace(from, ASKED_FROM);
	unsigned size = e->draws <= 5 ? 0 : e->draws <= 20 ? 1 : 2, i;
	uint32_t surface = target != NULL ? IOSurfaceGetID(target->surface) : 0;
	GLsizei width = target != NULL ? target->width : 0, height = target != NULL ? target->height : 0;
	uint64_t cpu = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) / 1000;

	depth = depth < 0 ? 0 : depth;
	for (i = 0; i < e->asked_count; i++) {
		const struct asked *a = &e->asked[i];
		if (a->width == width && a->height == height && a->size == size && a->depth == depth &&
		    memcmp(a->from, from, (size_t)depth * sizeof(from[0])) == 0) {
			break;
		}
	}
	bool fresh = i == e->asked_count;
	if (i == ASKED_KINDS) {
		/* full: in place of one that there were none of lately */
		for (i = 0; i < ASKED_KINDS && e->asked[i].count != 0; i++) {
		}
	}
	if (i == ASKED_KINDS) {
		e->asked_lost++;
	} else {
		struct asked *a = &e->asked[i];
		if (fresh) {
			char line[200];         /* (a longer one is cut on its way to the log) */
			int n = 0;

			e->asked_count += i == e->asked_count;
			memcpy(a->from, from, (size_t)depth * sizeof(from[0]));
			a->depth = depth;
			a->size = size;
			a->width = width;
			a->height = height;
			a->surface = surface;
			a->surfaces = 0;
			for (int k = 0; k < depth && e->asked_told < 96; k++) {     /* (the log has room for so many) */
				Dl_info info;
				const char *name = dladdr(from[k], &info) && info.dli_fname != NULL ? strrchr(info.dli_fname, '/') : NULL;
				n += snprintf(line + n, sizeof(line) - (size_t)n, " %.10s+%#lx", name != NULL ? name + 1 : "?",
				    (unsigned long)((char *)from[k] - (name != NULL ? (char *)info.dli_fbase : (char *)0)));
				if (k % 6 == 5 || k == depth - 1) {
					say("poplar-gl: [10C.17] kind %u, asked for by%s\n", i, line);
					n = 0;
				}
			}
			e->asked_told++;
		}
		a->surfaces += a->surface != surface;
		a->surface = surface;
		a->count++;
		a->wall_us += wall_us;
		a->cpu_us += cpu > e->asked_cpu && e->asked_cpu != 0 ? cpu - e->asked_cpu : 0;
	}
	e->asked_cpu = cpu;
}

/* The six kinds there were most of since the last time, and the counts from nothing again. */
static void
asked_say(struct eagl *e)
{
	static const char *const sizes[] = { "up to 5", "up to 20", "more" };

	for (unsigned line = 0; line < 6; line++) {
		struct asked *most = NULL;
		for (unsigned i = 0; i < e->asked_count; i++) {
			if (e->asked[i].count != 0 && (most == NULL || e->asked[i].count > most->count)) {
				most = &e->asked[i];
			}
		}
		if (most == NULL) {
			break;
		}
		say("poplar-gl: [10C.17] to frame %u: %u of kind %u, surface %u (%u changes), %d x %d, %s draws; %llu us each, processor %llu us\n",
		    e->frames, most->count, (unsigned)(most - e->asked), most->surface, most->surfaces, most->width, most->height,
		    sizes[most->size], most->wall_us / most->count, most->cpu_us / most->count);
		most->count = most->surfaces = 0;
		most->wall_us = most->cpu_us = 0;
	}
	for (unsigned i = 0; i < e->asked_count; i++) {
		e->asked[i].count = e->asked[i].surfaces = 0;
		e->asked[i].wall_us = e->asked[i].cpu_us = 0;
	}
	if (e->asked_lost != 0) {
		say("poplar-gl: [10C.17] and %u of kinds there was no room for\n", e->asked_lost);
		e->asked_lost = 0;
	}
}

static void
summary(struct eagl *e)
{
	unsigned frames = e->frames ? e->frames : 1;

	say("poplar-gl: after %u frames: %llu calls, %llu draws and %llu triangles a frame on average; the most in one: "
	    "%u calls, %u triangles; %llu us a frame, of which %llu handing the commands on, %llu waiting for the picture "
	    "to be drawn and %llu copying it out, and before each %llu making textures of IOSurfaces; %u IOSurfaces were "
	    "the textures' memory, %u had to be copied; %u shaders, %u programs; biggest texture %u x %u; %u errors\n",
	    e->frames, e->all_calls / frames, e->all_draws / frames, e->all_triangles / frames, e->most_calls,
	    e->most_triangles, e->frame_us / frames, e->flush_us / frames, e->wait_us / frames, e->readback_us / frames,
	    e->attach_us / frames, e->shared, e->refused, e->shaders, e->programs, widest_texture, tallest_texture, e->errors);
	say("poplar-gl: [10C.8] textures with IOSurfaces: %u now, %u at most, room for %u\n", e->image_count, e->image_most,
	    e->image_room);
	{
		/* topaz profile: inside GL calls (Mesa) vs. the rest of the frame (CoreAnimation), cores, top entries */
		unsigned top[5] = { 0, 0, 0, 0, 0 };
		for (unsigned i = 0; i < SLOTS; i++) {
			for (unsigned k = 0; k < 5; k++) {
				if (slot_us[i] > slot_us[top[k]]) {
					memmove(top + k + 1, top + k, (4 - k) * sizeof(top[0]));
					top[k] = i;
					break;
				}
			}
		}
		say("poplar-gl: profile: %llu us a frame in GL calls, %llu outside them; "
		    "most time: %s %llu, %s %llu, %s %llu, %s %llu, %s %llu us\n", e->gl_us / frames, (e->frame_us - e->gl_us) / frames,
		    eagl_slot_name(top[0] * 8), slot_us[top[0]], eagl_slot_name(top[1] * 8),
		    slot_us[top[1]], eagl_slot_name(top[2] * 8), slot_us[top[2]], eagl_slot_name(top[3] * 8), slot_us[top[3]],
		    eagl_slot_name(top[4] * 8), slot_us[top[4]]);
	}
	if (e->reads + e->reads_other != 0) {
		say("poplar-gl: [10C.18] to frame %u: %u reads of the picture, %u flushed for, %u of them not known where; %u of another texture\n",
		    e->frames, e->reads, e->reads_flushed, e->reads_blind, e->reads_other);
	}
	say("poplar-gl: [10C.28] to frame %u: %u draws kept to their box, %u whose box is not known; %u of function 66 not drawn\n",
	    e->frames, tight.kept, tight.blind, tight.left_out);
	cost_say(e);
	asked_say(e);
	if (e->frames != 30 && e->frames % 2000 != 0) {
		return;                         /* a process may write 1800 lines, and these are sixty */
	}
	for (unsigned i = 0; i < sizeof(formats) / sizeof(formats[0]) && formats[i].count; i++) {
		say("poplar-gl:   textures: %s %#x/%#x/%#x: %u times, up to %u x %u\n", formats[i].how, formats[i].internal,
		    formats[i].format, formats[i].type, formats[i].count, formats[i].widest, formats[i].tallest);
	}
	for (unsigned offset = 8; offset < SLOTS * 8; offset += 8) {
		if (slot_calls[offset / 8]) {
			say("poplar-gl:   %-28s %u\n", eagl_slot_name(offset), slot_calls[offset / 8]);
		}
	}
}

/* ---- IOSurfaces ----------------------------------------------------------------------------------- */

static struct image *
image_of(struct eagl *e, GLuint texture)
{
	for (unsigned i = 0; i < e->image_count; i++) {
		if (e->image_names[i] == texture) {
			return &e->images[i];
		}
	}
	return NULL;
}

/*
 * Room for more. A texture that finds none stays empty, and that is seen: 256 were too few for
 * a video with its controls (a picture without its colours is green, a sign without its mask a box).
 */
static bool
images_grow(struct eagl *e)
{
	unsigned room = e->image_room != 0 ? 2 * e->image_room : 256;
	struct image *images = realloc(e->images, room * sizeof(*images));
	GLuint *names;

	if (images == NULL) {
		return false;
	}
	e->images = images;
	if ((names = realloc(e->image_names, room * sizeof(*names))) == NULL) {
		return false;
	}
	e->image_names = names;
	e->image_room = room;
	if (room > 256) {
		say("poplar-gl: [10C.8] room for %u textures with IOSurfaces\n", room);
	}
	return true;
}

static struct image *
image_new(struct eagl *e, GLuint texture, IOSurfaceRef surface)
{
	struct image *image = image_of(e, texture);

	if (image == NULL) {
		if (e->image_count == e->image_room && !images_grow(e)) {
			say("poplar-gl: more textures with IOSurfaces than there is room for\n");
			return NULL;
		}
		e->image_names[e->image_count] = texture;
		image = &e->images[e->image_count++];
		if (e->image_count > e->image_most) {
			e->image_most = e->image_count;
		}
	} else {
		if (image->mirror != 0) {
			glDeleteTextures(1, &image->mirror);
		}
		CFRelease(image->surface);
	}
	memset(image, 0, sizeof(*image));
	image->texture = texture;
	image->sub_ok = true;
	image->surface = (IOSurfaceRef)CFRetain(surface);
	return image;
}

static void
image_forget(struct eagl *e, GLuint texture)
{
	struct image *image = image_of(e, texture);

	if (image != NULL) {
		if (image->mirror != 0) {
			glDeleteTextures(1, &image->mirror);
		}
		CFRelease(image->surface);
		e->image_count--;
		e->image_names[image - e->images] = e->image_names[e->image_count];
		*image = e->images[e->image_count];
	}
}

/* Apple's OpenGL ES takes blue-first pixels into a texture called GL_RGBA; everybody else's calls the texture so too. */
static GLenum
internal_format(GLenum internal, GLenum format)
{
	return format == GL_BGRA && internal == GL_RGBA ? GL_BGRA : internal;
}

static unsigned
bytes_a_pixel(GLenum format, GLenum type)
{
	unsigned parts = format == GL_RGBA || format == GL_BGRA ? 4 : format == 0x1907 ? 3 :        /* RGB */
	    format == 0x8227 || format == 0x190a ? 2 : 1;                                           /* RG, luminance + alpha */

	switch (type) {
	case GL_UNSIGNED_BYTE:
		return parts;
	case 0x140b: case 0x8d61: case 0x1403:          /* half floats, 16 bits */
		return 2 * parts;
	case 0x1406:                                    /* floats */
		return 4 * parts;
	case 0x8368:                                    /* 2:10:10:10 in a word */
		return 4;
	default:
		return 2;                               /* the packed 16-bit kinds */
	}
}

/*
 * For a surface drawn into (blit_targets): a second texture that is the surface's memory, for the
 * frame to be copied into by the GPU; the texture CoreAnimation draws into stays the library's own.
 * The texture that is bound is bound again after.
 */
static bool
surface_mirrored(struct eagl *e, struct image *image)
{
	IOSurfaceRef surface = image->surface;
	GLint bound = 0;

	if (!blit_targets || !share_surfaces || !image->target || image->alpha_first ||
	    image->format != GL_BGRA || image->type != GL_UNSIGNED_BYTE || image->plane != 0 ||
	    (size_t)image->width != IOSurfaceGetWidth(surface) || (size_t)image->height != IOSurfaceGetHeight(surface)) {
		return false;
	}
	glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
	glGenTextures(1, &image->mirror);
	glBindTexture(GL_TEXTURE_2D, image->mirror);
	if (!poplar_gl_surface_texture(e->gl, IOSurfaceGetID(surface))) {
		static __thread unsigned rejected;
		if (image->width >= 700 && image->height >= 700 && rejected++ < 24)
			say("poplar-gl: [d14g18] IOSurface mirror rejected sid=%u tex=%u size=%dx%d pitch=%zu invert=%d\n",
			    IOSurfaceGetID(surface), image->texture, image->width, image->height,
			    IOSurfaceGetBytesPerRow(surface), image->invert);
		glBindTexture(GL_TEXTURE_2D, (GLuint)bound);
		glDeleteTextures(1, &image->mirror);
		image->mirror = 0;
		return false;
	}
	glBindTexture(GL_TEXTURE_2D, (GLuint)bound);
	e->shared++;
	return true;
}

/*
 * Make a texture, which is bound, of its IOSurface's own memory, if that is what is asked for
 * (the whole of a surface of blue-first pixels, the same way up) and the library can do it.
 */
static bool
surface_shared(struct eagl *e, struct image *image)
{
	IOSurfaceRef surface = image->surface;

	if (!share_surfaces || image->invert || image->alpha_first || image->format != GL_BGRA || image->type != GL_UNSIGNED_BYTE ||
	    image->plane != 0 || (size_t)image->width != IOSurfaceGetWidth(surface) ||
	    (size_t)image->height != IOSurfaceGetHeight(surface) ||
	    !poplar_gl_surface_texture(e->gl, IOSurfaceGetID(surface))) {
		e->refused++;
		return false;
	}
	image->shared = true;
	e->shared++;
	return true;
}

/*
 * A surface that is shown goes on being drawn into after the texture has been made of it -- a
 * sign an application draws for one of its layers, a picture CoreAnimation has made a surface
 * around -- and not everybody who draws says so: often no seed moves, and the texture is not
 * made again. A GPU that has the memory itself shows what is there. A copy has to notice: once
 * a frame, when the texture is about to be drawn with, the memory is added up, and copied again
 * if the sum has changed.
 */
/* A small per-plane fingerprint, without printing image data. Compare
 * a later bind with the last upload even when the seed hasn't moved. */
static void
trace_plane(struct eagl *e, struct image *image, bool upload)
{
	IOSurfaceRef s = image->surface;
	if (!layer_probe || !s || IOSurfaceGetPixelFormat(s) != 0x34323076u ||
	    image->plane >= IOSurfaceGetPlaneCount(s)) return;
	static __thread unsigned counts[2][2];
	unsigned plane = image->plane;
	if (plane > 1) return;
	unsigned n = counts[upload][plane]++;
	if (n >= 16 && (n >= 2400 || n % 120)) return;
	if (!upload && IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL)) return;
	const uint8_t *base = IOSurfaceGetBaseAddressOfPlane(s, plane);
	size_t row = IOSurfaceGetBytesPerRowOfPlane(s, plane);
	size_t w = IOSurfaceGetWidthOfPlane(s, plane), h = IOSurfaceGetHeightOfPlane(s, plane);
	uint32_t hash = 2166136261u;
	if (base && w && h && w <= 8192 && h <= 8192 && row >= w * (plane + 1) && row <= 65536) {
		for (size_t y = 0; y < 8; y++) {
			for (size_t x = 0; x < 8; x++) {
				const uint8_t *v = base + (y*h/8)*row + (x*w/8)*(plane+1);
				for (unsigned c = 0; c <= plane; c++) hash = (hash ^ v[c]) * 16777619u;
			}
		}
	} else hash = 0;
	uint32_t seed = IOSurfaceGetSeed(s);
	if (!upload) IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
	say("poplar-gl: [d14g14] YUV frame=%u sid=%u plane=%u tex=%u upload=%d seed=%u->%u hash=%08x row=%zu fmt=%x\n",
	    e->frames+1, IOSurfaceGetID(s), plane, image->texture, upload, image->seed, seed, hash, row, image->format);
	say("poplar-gl: [d14g15] YUV ticks=%llu frame=%u sid=%u plane=%u upload=%d seed=%u hash=%08x\n",
	    (unsigned long long)mach_absolute_time(), e->frames+1, IOSurfaceGetID(s), plane, upload, seed, hash);
}

static void trace_mutation(struct eagl *e, const char *op);

static uint64_t
thread_us(void)
{
	return clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) / 1000;
}

struct draw_cost {
	unsigned kind;
	bool sampled;
	uint64_t wall, processor;
};

static struct draw_cost
draw_begins(const struct eagl *e)
{
	struct draw_cost c = { .kind = cost.target != e->colour ? 0 : cost.program != e->program ? 1 : 2, .sampled = e->frames % 8 == 0 };

	cost.target = e->colour;
	cost.program = e->program;
	sample_draw(e->frames, c.kind);
	c.wall = now_us();
	cost.around += c.wall - e->gl_t0;
	c.processor = c.sampled ? thread_us() : 0;
	return c;
}

static void
draw_ends(const struct draw_cost *c)
{
	uint64_t took = now_us() - c->wall;

	samples.inside = 0x220 / 8;             /* the call around it again */
	cost.us[c->kind] += took;
	cost.draws[c->kind]++;
	cost.slow[c->kind] += took >= 1000;
	if (c->sampled) {
		cost.processor[c->kind] += thread_us() - c->processor;
		cost.sampled[c->kind] += took;
	}
}

static void
cost_say(const struct eagl *e)
{
	static const char *const kinds[3] = { "first into a target", "first with a program", "others" };

	for (unsigned k = 0; k < 3; k++) {
		say("poplar-gl: [10C.19] to frame %u: draws, %s: %u in %llu us, %u of them 1 ms or more; sampled: %llu us, the processor's %llu\n",
		    e->frames, kinds[k], cost.draws[k], cost.us[k], cost.slow[k], cost.sampled[k], cost.processor[k]);
	}
	say("poplar-gl: [10C.19] to frame %u: %llu us before the draws in here; surfaces looked at %u times, %llu KB in %llu us, %u had "
	    "changed; filling textures %llu us\n", e->frames, cost.around, cost.looks, cost.looked_bytes / 1024, cost.looked_us,
	    cost.changed, cost.filled_us);
	say("poplar-gl: [10C.22] to frame %u: %u looks spared as not written to, %u of the others not known to the kernel, %u changes "
	    "missed; asked for %llu us; %llu ms after boot\n", e->frames, cost.spared, cost.untold, cost.missed, cost.asked_us,
	    now_us() / 1000);
	memset(cost.us, 0, sizeof(cost.us));
	memset(cost.sampled, 0, sizeof(cost.sampled));
	memset(cost.processor, 0, sizeof(cost.processor));
	memset(cost.draws, 0, sizeof(cost.draws));
	memset(cost.slow, 0, sizeof(cost.slow));
	cost.around = cost.looked_us = cost.looked_bytes = cost.filled_us = 0;
	cost.looks = cost.changed = cost.spared = cost.untold = cost.missed = 0;
	cost.asked_us = 0;
}

/*
 * Stage 10C.29: a line for every picture that took the processor more than 20 ms, with what it went to. The
 * thread's own time beside it: what is missing of that was waiting. (The kernel says it of the GPU.)
 */
#define SLOW_PICTURE_US 20000

static __thread struct {
	struct cost cost;
	uint64_t processor;
} at_begin;

static void
picture_begins(void)
{
	at_begin.cost = cost;
	at_begin.processor = thread_us();
}

static void
picture_ends(const struct eagl *e, uint64_t after, uint64_t finishing)
{
	static __thread unsigned slow;
	const struct cost *was = &at_begin.cost;
	uint64_t took = after - e->began;

	if (took <= SLOW_PICTURE_US || (++slow > 240 && slow % 32 != 0)) {
		return;
	}
	/* (two lines: the kernel's log takes 256 bytes of each) */
	say("poplar-gl: [10C.29] slow picture %u, frame %u at %llu ms: %llu us, processor %llu, idle before %llu; draws: %u with a new "
	    "target %llu us, %u with a new program %llu, %u others %llu\n", slow, e->frames, after / 1000, took,
	    thread_us() - at_begin.processor, e->last_end != 0 && e->began > e->last_end ? e->began - e->last_end : 0,
	    cost.draws[0] - was->draws[0], cost.us[0] - was->us[0], cost.draws[1] - was->draws[1], cost.us[1] - was->us[1],
	    cost.draws[2] - was->draws[2], cost.us[2] - was->us[2]);
	say("poplar-gl: [10C.29] ... frame %u: %llu us before draws; %u surfaces added up %llu us, %llu KB; asked %llu; filled %llu; "
	    "end %llu; %u clears %llu us; %u flushes %llu\n", e->frames, cost.around - was->around, cost.looks - was->looks,
	    cost.looked_us - was->looked_us, (cost.looked_bytes - was->looked_bytes) / 1024, cost.asked_us - was->asked_us,
	    cost.filled_us - was->filled_us, finishing, e->clears, cost.cleared_us - was->cleared_us, cost.flushes - was->flushes,
	    cost.flushed_us - was->flushed_us);
}

/*
 * A sum of a memory: 64 bytes at a time in 16 lanes, which NEON does several times as fast as 8 bytes one after the
 * other (Stage 10C.20). Each step can be undone, so one changed word always changes the sum; the totals are there
 * because a change of a high bit can be taken back by another 64 bytes on.
 */
static uint64_t
added_up(const uint8_t *base, size_t size)
{
	typedef uint32_t lanes __attribute__((vector_size(16)));
	lanes sum[8], data[4];                  /* 4 sums, and the totals of all that each of them has been */
	uint64_t all = size, word;
	size_t at = 0;

	for (unsigned i = 0; i < 4; i++) {
		sum[i] = sum[i + 4] = (lanes){ 4 * i + 1, 4 * i + 2, 4 * i + 3, 4 * i + 4 };
	}
	for (; at + sizeof(data) <= size; at += sizeof(data)) {
		__builtin_prefetch(base + at + 640);
		memcpy(data, base + at, sizeof(data));
		for (unsigned i = 0; i < 4; i++) {
			sum[i] = (sum[i] ^ data[i]) * 0x9e3779b1u;
			sum[i] ^= sum[i] >> 15;
			sum[i + 4] += sum[i];
		}
	}
	for (size_t i = 0; i < sizeof(sum) || at < size;) {
		if (i < sizeof(sum)) {
			memcpy(&word, (const uint8_t *)sum + i, 8);
			i += 8;
		} else {
			/* (the last pixel of a picture may be only half of these 8) */
			size_t left = size - at < 8 ? size - at : 8;

			word = 0;
			memcpy(&word, base + at, left);
			at += left;
		}
		all = (all ^ word) * 0x9e3779b97f4a7c15ull;
		all ^= all >> 29;
	}
	return all;
}

/* Stage 10C.22: an unwritten memory needs no adding up; every so often it is done all the same, to check that. */
#define TRUSTED_LOOKS   120

static bool
surface_changed(struct eagl *e, struct image *image)
{
	IOSurfaceRef surface = image->surface;
	size_t size = IOSurfaceGetBytesPerRow(surface) * (size_t)(image->height - 1) +
	    (size_t)image->width * bytes_a_pixel(image->format, image->type);
	const uint8_t *base = IOSurfaceGetBaseAddress(surface);
	uint64_t sum;
	uint32_t stamp[2], after[2];
	bool stamped = false, same = false;

	if (IOSurfaceGetPlaneCount(surface) > 0) {
		trace_plane(e, image, false);
		return false;
	}
	if (image->looked == e->frames + 1 || base == NULL) {
		return false;
	}
	/*
	 * Adding up 11 MB was 3-4 ms a frame (glBindTexture). A memory whose sum has stayed the
	 * same for 30 looks in a row is added up every 2nd frame only, until it changes again (8 made app launches lag).
	 */
	if (image->quiet >= 30 && image->looked != 0 &&
	    e->frames + 1 - image->looked < (image->wrapped ? 4u : 2u)) {
		return false;
	}
	image->looked = e->frames + 1;
	uint64_t began = now_us();
	if (!image->unsure) {
		/* (asked before the memory is read: what is written meanwhile shows the next time) */
		stamped = poplar_gl_surface_written(IOSurfaceGetID(surface), stamp);
		same = stamped && image->stamped && memcmp(stamp, image->stamp, sizeof(stamp)) == 0;
		cost.asked_us += now_us() - began;
		cost.untold += !stamped;
		if (same && image->trusted < TRUSTED_LOOKS) {
			image->trusted++;
			image->quiet++;
			cost.spared++;
			return false;
		}
		began = now_us();
	}
	image->trusted = 0;
	image->stamped = stamped;
	if (stamped) {
		memcpy(image->stamp, stamp, sizeof(stamp));
	}
	sum = added_up(base, size);
	cost.looked_us += now_us() - began;
	cost.looked_bytes += size;
	cost.looks++;
	if (sum == image->sum) {
		image->quiet++;
		return false;
	}
	cost.changed++;
	if (same && poplar_gl_surface_written(IOSurfaceGetID(surface), after) && memcmp(stamp, after, sizeof(stamp)) == 0) {
		image->unsure = true;
		cost.missed++;
		say("poplar-gl: [10C.22] surface %u (%d x %d%s) changed and the kernel did not see it\n", IOSurfaceGetID(surface),
		    image->width, image->height, image->wrapped ? ", wrapped" : "");
	}
	image->sum = sum;
	image->quiet = 0;
	return true;
}

static void
sample_grid(struct image *image, const uint8_t *base, size_t row, unsigned pixel, bool planar)
{
	IOSurfaceRef surface = image->surface;
	image->sampled_alpha = false;
	if (layer_probe && !planar && base != NULL && image->width > 0 && image->width <= 800 &&
	    image->height > 0 && image->height <= 180 && image->type == GL_UNSIGNED_BYTE &&
	    (image->format == 0x1906 || image->format == 0x190a || image->format == GL_BGRA || image->format == GL_RGBA) &&
	    (size_t)image->height <= IOSurfaceGetHeight(surface) && row >= (size_t)image->width * pixel) {
		unsigned nonzero = 0, opaque = 0;
		for (unsigned y = 0; y < 16; y++) {
			const uint8_t *line = base + (y * (unsigned)image->height / 16u) * row;
			for (unsigned x = 0; x < 16; x++) {
				uint8_t alpha = line[(x * (unsigned)image->width / 16u + 1u) * pixel - 1u];
				const uint8_t *src = line + (x * (unsigned)image->width / 16u) * pixel;
				uint8_t *rgba = image->grid[y * 16 + x];
				if (pixel == 4) {
					rgba[0] = src[image->format == GL_BGRA ? 2 : 0];
					rgba[1] = src[1];
					rgba[2] = src[image->format == GL_BGRA ? 0 : 2];
				} else {
					rgba[0] = rgba[1] = rgba[2] = pixel == 2 ? src[0] : 255;
				}
				rgba[3] = alpha;
				nonzero += alpha != 0;
				opaque += alpha == 255;
			}
		}
		image->sampled_alpha = true;
		image->alpha_samples = nonzero;
		image->opaque_samples = opaque;
	}
}

/* Fill a texture, which is bound, from its IOSurface, unless it is the surface. */
static void
surface_to_texture(struct eagl *e, struct image *image)
{
	IOSurfaceRef surface = image->surface;
	bool planar = IOSurfaceGetPlaneCount(surface) > 0;
	size_t row = planar ? IOSurfaceGetBytesPerRowOfPlane(surface, image->plane) : IOSurfaceGetBytesPerRow(surface);
	unsigned pixel = bytes_a_pixel(image->format, image->type);
	GLint row_length = 0, alignment = 4;
	uint8_t *base, *flipped = NULL;
	bool alpha_first = image->alpha_first && !planar && pixel == 4;

	if (image->shared) {
		return;
	}
	if (IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL) != 0) {
		say("poplar-gl: an IOSurface cannot be locked\n");
		return;
	}
	base = planar ? IOSurfaceGetBaseAddressOfPlane(surface, image->plane) : IOSurfaceGetBaseAddress(surface);
	if (planar) trace_plane(e, image, true);
	if ((image->invert || alpha_first) && (flipped = calloc(row, (size_t)image->height)) != NULL) {
		for (GLsizei y = 0; y < image->height; y++) {
			const uint8_t *from = base + row * (size_t)(image->invert ? image->height - 1 - y : y);
			uint8_t *to = flipped + row * (size_t)y;
			size_t used = (size_t)image->width * pixel;     /* (the last row may end where its pixels do) */

			if (!alpha_first) {
				memcpy(to, from, used < row ? used : row);
				continue;
			}
			/* opacity, blue, green, red in memory: into the order OpenGL ES was told */
			for (size_t at = 0; at + 4 <= used && at + 4 <= row; at += 4) {
				to[at] = from[at + (image->format == GL_BGRA ? 1 : 3)];
				to[at + 1] = from[at + 2];
				to[at + 2] = from[at + (image->format == GL_BGRA ? 3 : 1)];
				to[at + 3] = from[at];
			}
		}
		base = flipped;
	}
	if (layer_probe) sample_grid(image, base, row, pixel, planar);
	glGetIntegerv(GL_UNPACK_ROW_LENGTH, &row_length);
	glGetIntegerv(GL_UNPACK_ALIGNMENT, &alignment);
	glPixelStorei(GL_UNPACK_ROW_LENGTH, (GLint)(row / pixel));
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	/*
	 * Filled again at the same size (BGRA bytes, one plane): into the storage the texture has.
	 * glTexImage2D gave it new storage every time, an 11 MB buffer of the GPU's: 120-145 ms.
	 * (The first try did it for every kind and screens came out green.)
	 */
	GLint had_width = 0, had_height = 0, had_format = 0;
	bool simple = !planar && image->format == GL_BGRA && image->type == GL_UNSIGNED_BYTE && image->to == GL_TEXTURE_2D &&
	    image->sub_ok;
	if (simple) {
		glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, 0x1000, &had_width);
		glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, 0x1001, &had_height);
		glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, 0x1003, &had_format);
	}
	if (simple && had_width == image->width && had_height == image->height &&
	    had_format == (GLint)internal_format(image->internal, image->format)) {
		static unsigned sub_told;
		while (glGetError() != 0) {
		}
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, image->width, image->height, image->format, image->type, base);
		GLenum error = glGetError();
		if (sub_told++ < 8) {
			say("poplar-gl: refill %dx%d into its storage (internal %#x): error %#x\n", image->width, image->height,
			    had_format, error);
		}
		if (error != 0) {
			image->sub_ok = false;
			glTexImage2D(image->to, 0, (GLint)internal_format(image->internal, image->format), image->width,
			    image->height, 0, image->format, image->type, base);
		}
	} else {
		glTexImage2D(image->to, 0, (GLint)internal_format(image->internal, image->format), image->width, image->height,
		    0, image->format, image->type, base);
	}
	glPixelStorei(GL_UNPACK_ROW_LENGTH, row_length);
	glPixelStorei(GL_UNPACK_ALIGNMENT, alignment);
	if (trace_placing) {
		size_t set[4] = { 0, 0, 0, 0 }, size = row * (size_t)(image->height - 1) + (size_t)image->width * pixel;

		for (size_t at = 0; at < size; at++) {
			set[at & 3] += base[at] != 0;
		}
		say("gl-at: frame %u: texture %u filled from surface %u (pixel format %#x, %d x %d, %zu bytes a row, %zu a pixel by the "
		    "surface, %u by the texture: internal format %#x, format %#x, type %#x): of %zu bytes as they go to the texture, "
		    "not zero: %zu %zu %zu %zu (first, second, third, fourth of every four)\n", e->frames + 1, image->texture,
		    IOSurfaceGetID(surface),
		    (unsigned)IOSurfaceGetPixelFormat(surface), image->width, image->height, row,
		    IOSurfaceGetBytesPerElement(surface), pixel, image->internal, image->format, image->type, size, set[0], set[1],
		    set[2], set[3]);
		if (image->height == 1 && pixel == 2 && image->width >= 16) {
			char entries[200] = "";
			size_t used = 0;

			for (int i = 0; i < 16; i++) {
				size_t at = (size_t)(i * (image->width - 1) / 15) * 2;

				used += (size_t)snprintf(entries + used, sizeof(entries) - used, " %u/%u", base[at], base[at + 1]);
			}
			say("gl-at:     a table; sixteen of its entries, first to last:%s\n", entries);
		}
	}
	IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
	free(flipped);
	image->seed = IOSurfaceGetSeed(surface);
	e->uploads++;
	e->upload_bytes += row * (size_t)image->height;
}

/*
 * Populate a newly attached target texture (currently bound to GL_TEXTURE_2D) from its
 * GPU-backed IOSurface mirror without a non-coherent CPU read of IOSurfaceGetBaseAddress().
 */
static void
mirror_to_target(struct eagl *e, struct image *image)
{
	GLint had_width = 0, had_height = 0, had_format = 0;
	GLenum tex_format = target_rgba ? GL_RGBA : image->format;
	GLint want_format = (GLint)(target_rgba ? GL_RGBA : internal_format(image->internal, image->format));
	GLint read = 0, draw = 0;
	GLboolean scissored = glIsEnabled(GL_SCISSOR_TEST);

	glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, 0x1000, &had_width);
	glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, 0x1001, &had_height);
	glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, 0x1003, &had_format);
	if (had_width != image->width || had_height != image->height || had_format != want_format) {
		glTexImage2D(image->to, 0, want_format, image->width, image->height, 0,
		    tex_format, image->type, NULL);
	}
	glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read);
	glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw);
	if (e->reader == 0) {
		glGenFramebuffers(1, &e->reader);
	}
	if (e->writer == 0) {
		glGenFramebuffers(1, &e->writer);
	}
	glBindFramebuffer(GL_READ_FRAMEBUFFER, e->reader);
	glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, image->mirror, 0);
	glBindFramebuffer(GL_DRAW_FRAMEBUFFER, e->writer);
	glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, image->texture, 0);
	if (scissored) {
		glDisable(GL_SCISSOR_TEST);
	}
	glBlitFramebuffer(0, 0, image->width, image->height, 0, image->invert ? image->height : 0, image->width,
	    image->invert ? 0 : image->height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
	glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
	glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
	if (scissored) {
		glEnable(GL_SCISSOR_TEST);
	}
	glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)read);
	glBindFramebuffer(GL_DRAW_FRAMEBUFFER, (GLuint)draw);
	image->seed = IOSurfaceGetSeed(image->surface);
	if (image->texture == e->colour) trace_mutation(e, "mirror-in");
}

static void trace_blit(struct eagl *e, struct image *image);

/*
 * A screen-sized picture for the log, small: 18 x 39 points of it (the panel's shape), RRGGBB each,
 * the top row first. For the wallpaper, whose lower part comes wrong: is it so when it gets here?
 */
#define PICTURE_ACROSS          18
#define PICTURE_DOWN            39

static bool
picture_wanted(GLsizei width, GLsizei height)
{
	static unsigned said;

	return width >= 1000 && height >= 2000 && __atomic_fetch_add(&said, 1, __ATOMIC_RELAXED) < 6;
}

static void
say_picture(const char *what, unsigned id, const uint8_t (*points)[4], bool blue_first)
{
	for (unsigned y = 0; y < PICTURE_DOWN; y++) {
		char row[PICTURE_ACROSS * 7 + 1];

		for (unsigned x = 0; x < PICTURE_ACROSS; x++) {
			const uint8_t *c = points[y * PICTURE_ACROSS + x];

			snprintf(row + 7 * x, 8, " %02x%02x%02x", c[blue_first ? 2 : 0], c[1], c[blue_first ? 0 : 2]);
		}
		say("poplar-gl: [10C.5] picture %s %u row %02u%s\n", what, id, y, row);
	}
}

#define SCREEN_WIDTH            1125
#define SCREEN_HEIGHT           2001
#define PANEL_WIDTH             1080
#define PANEL_HEIGHT            1920
#ifndef GL_LINEAR
#define GL_LINEAR               0x2601
#endif

/* The kernel is told (SweetSurface.cpp) which of the panel's buffers holds a surface's picture; 0: none does. */
static void
panel_tell(IOSurfaceRef surface, int panel)
{
	CFNumberRef number = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &panel);

	if (number != NULL) {
		IOSurfaceSetValue(surface, CFSTR("PoplarPanel"), number);
		CFRelease(number);
	}
}

/*
 * Which of the panel's buffers goes with this surface: the first two of the screen's size have one, and
 * keep it for as long as they are drawn into. -1: none.
 */
static int
panel_for(struct eagl *e, struct image *image)
{
	static struct eagl *owner;
	int unused = -1;

	if (!shrink_targets || image->width != SCREEN_WIDTH || image->height != SCREEN_HEIGHT || (owner != NULL && owner != e)) {
		return -1;
	}
	for (int i = 0; i < 2; i++) {
		bool there = false;

		if (e->panel_of[i] != NULL && IOSurfaceGetID(e->panel_of[i]) == IOSurfaceGetID(image->surface)) {
			return i;
		}
		for (unsigned n = 0; n < e->image_count && e->panel_of[i] != NULL && !there; n++) {
			there = e->images[n].target && IOSurfaceGetID(e->images[n].surface) == IOSurfaceGetID(e->panel_of[i]);
		}
		if (!there && unused < 0) {
			unused = i;
		}
	}
	if (unused < 0) {
		return -1;
	}
	if (e->panels[unused] == 0) {
		GLint bound = 0;
		bool good;

		glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
		glGenTextures(1, &e->panels[unused]);
		glBindTexture(GL_TEXTURE_2D, e->panels[unused]);
		good = poplar_gl_surface_texture(e->gl, panel_ids[unused]);
		glBindTexture(GL_TEXTURE_2D, (GLuint)bound);
		if (!good) {
			say("poplar-gl: [10C.15] the panel's buffer %u is no texture: the CPU shrinks the picture\n", panel_ids[unused]);
			glDeleteTextures(1, &e->panels[unused]);
			e->panels[unused] = 0;
			shrink_targets = 0;
			return -1;
		}
	}
	owner = e;
	if (e->panel_of[unused] != NULL) {
		panel_tell(e->panel_of[unused], 0);
		CFRelease(e->panel_of[unused]);
	}
	e->panel_of[unused] = (IOSurfaceRef)CFRetain(image->surface);
	panel_tell(image->surface, unused + 1);
	say("poplar-gl: [10C.15] surface %u is shrunk into buffer %u\n", IOSurfaceGetID(image->surface), panel_ids[unused]);
	return unused;
}

/*
 * The finished picture, shrunk by the GPU to the panel's size into memory the display can show as it
 * is; without it the kernel does that, on the CPU, after cleaning 9 MB out of its caches. Not while the
 * display still shows that buffer: such a frame is left to the kernel. It is read from the surface, so
 * that it comes after the copy into that; the framebuffers are bound, and put back, by the caller.
 */
static void
panel_draw(struct eagl *e, struct image *image)
{
	int panel = panel_for(e, image);
	unsigned unused = 0;
	size_t length = sizeof(unused);

	if (panel < 0) {
		return;
	}
	if (sysctlbyname("kern.poplar_panels_free", &unused, &length, NULL, 0) != 0 || (unused & 1u << panel) == 0) {
		e->unshrunk++;
	} else {
		/*
		 * (Stage 10C.46) from what was drawn, in the GPU's own order, not from the copy in rows: that is slower to
		 * read. The copy itself stays: the kernel reads it when more than one layer shows.
		 */
		bool drawn = fresh_pictures && image->width == SCREEN_WIDTH && image->height == SCREEN_HEIGHT, over = drawn && image->invert;

		glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, drawn ? image->texture : image->mirror, 0);
		glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, e->panels[panel], 0);
		glBlitFramebuffer(0, over ? SCREEN_HEIGHT : 0, SCREEN_WIDTH, over ? 0 : SCREEN_HEIGHT, 0, 0, PANEL_WIDTH, PANEL_HEIGHT,
		    GL_COLOR_BUFFER_BIT, GL_LINEAR);
		e->shrunk++;
	}
	if ((e->shrunk + e->unshrunk) % 480 == 1) {
		say("poplar-gl: [10C.15] %u pictures shrunk here, %u left to the kernel, the buffer being shown\n", e->shrunk, e->unshrunk);
	}
}

/* What has been drawn into a texture, into its IOSurface, unless it is there (frame_end() waits for it). */
static void
target_to_surface(struct eagl *e, struct image *image)
{
	IOSurfaceRef surface = image->surface;
	size_t row = IOSurfaceGetBytesPerRow(surface);
	uint8_t *base;
	uint64_t lock_start, lock_end, read_end, unlock_end;

	image->drawn = false;
	if (image->mirror != 0) {
		GLint read = 0, draw = 0;
		GLboolean scissored = glIsEnabled(GL_SCISSOR_TEST);

		/* the frame into the surface's memory, by the GPU (blit_targets); upside down if it is drawn so */
		glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read);
		glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw);
		if (e->reader == 0) {
			glGenFramebuffers(1, &e->reader);
		}
		if (e->writer == 0) {
			glGenFramebuffers(1, &e->writer);
		}
		glBindFramebuffer(GL_READ_FRAMEBUFFER, e->reader);
		glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, image->texture, 0);
		glBindFramebuffer(GL_DRAW_FRAMEBUFFER, e->writer);
		glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, image->mirror, 0);
		if (scissored) {
			glDisable(GL_SCISSOR_TEST);
		}
		glBlitFramebuffer(0, 0, image->width, image->height, 0, image->invert ? image->height : 0, image->width,
		    image->invert ? 0 : image->height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
		if (layer_probe) trace_blit(e, image);
		if (IOSurfaceLock(surface, 0, NULL) == 0) {     /* (its seed: before anything reads it) */
			IOSurfaceUnlock(surface, 0, NULL);
		}
		panel_draw(e, image);
		glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
		glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
		if (scissored) {
			glEnable(GL_SCISSOR_TEST);
		}
		glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)read);
		glBindFramebuffer(GL_DRAW_FRAMEBUFFER, (GLuint)draw);
		return;
	}
	if (image->shared) {
		/* whoever looks at the surface's seed is to see that it has changed */
		if (IOSurfaceLock(surface, 0, NULL) == 0) {
			IOSurfaceUnlock(surface, 0, NULL);
		}
		return;
	}
	if (e->reader == 0) {
		glGenFramebuffers(1, &e->reader);
	}
	glBindFramebuffer(GL_FRAMEBUFFER, e->reader);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, image->texture, 0);
	lock_start = now_us();
	if (IOSurfaceLock(surface, 0, NULL) == 0) {
		lock_end = now_us();
		base = IOSurfaceGetBaseAddress(surface);
		glPixelStorei(GL_PACK_ROW_LENGTH, (GLint)(row / 4));
		glPixelStorei(GL_PACK_ALIGNMENT, 4);
		if (!image->invert) {
			glReadPixels(0, 0, image->width, image->height, GL_BGRA, GL_UNSIGNED_BYTE, base);
		} else {
			for (GLsizei y = 0; y < image->height; y++) {
				glReadPixels(0, y, image->width, 1, GL_BGRA, GL_UNSIGNED_BYTE, base + row * (size_t)(image->height - 1 - y));
			}
		}
		read_end = now_us();
		if (picture_wanted(image->width, image->height)) {
			uint8_t points[PICTURE_DOWN * PICTURE_ACROSS][4];

			for (unsigned i = 0; i < PICTURE_DOWN * PICTURE_ACROSS; i++) {
				size_t x = (size_t)image->width * (2 * (i % PICTURE_ACROSS) + 1) / (2 * PICTURE_ACROSS);
				size_t y = (size_t)image->height * (2 * (i / PICTURE_ACROSS) + 1) / (2 * PICTURE_DOWN);

				memcpy(points[i], base + y * row + x * 4, 4);
			}
			say_picture("drawn for surface", IOSurfaceGetID(surface), points, true);
		}
		glPixelStorei(GL_PACK_ROW_LENGTH, 0);
		IOSurfaceUnlock(surface, 0, NULL);
		unlock_end = now_us();
		if (unlock_end - lock_start > 10000) {
			say("poplar-gl: [d14g17] readback sid=%u size=%dx%d row=%zu invert=%d lock_us=%llu read_us=%llu unlock_us=%llu\n",
			    IOSurfaceGetID(surface), image->width, image->height, row, image->invert,
			    (unsigned long long)(lock_end-lock_start), (unsigned long long)(read_end-lock_end),
			    (unsigned long long)(unlock_end-read_end));
		}
	}
	glBindFramebuffer(GL_FRAMEBUFFER, e->framebuffer);
}

/*
 * For looking at what is drawn on the way to the picture (boot-arg glshow=TEXTURE): that texture's
 * pixels are put over the top left corner of the picture as it goes out.
 */
#define GL_TEXTURE_WIDTH        0x1000
#define GL_TEXTURE_HEIGHT       0x1001

static GLuint shown_texture;

static void
show_texture(struct eagl *e, struct image *image)
{
	GLint width = 0, height = 0, bound = 0;
	size_t row = IOSurfaceGetBytesPerRow(image->surface);
	uint8_t *pixels, *base;

	glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
	glBindTexture(GL_TEXTURE_2D, shown_texture);
	glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &width);
	glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &height);
	glBindTexture(GL_TEXTURE_2D, (GLuint)bound);
	if (width <= 0 || height <= 0 || (pixels = malloc((size_t)width * (size_t)height * 4)) == NULL) {
		return;
	}
	glBindFramebuffer(GL_FRAMEBUFFER, e->reader);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, shown_texture, 0);
	glPixelStorei(GL_PACK_ALIGNMENT, 1);
	glReadPixels(0, 0, width, height, GL_BGRA, GL_UNSIGNED_BYTE, pixels);
	glPixelStorei(GL_PACK_ALIGNMENT, 4);
	glBindFramebuffer(GL_FRAMEBUFFER, e->framebuffer);
	if (glGetError() == 0 && IOSurfaceLock(image->surface, 0, NULL) == 0) {
		base = IOSurfaceGetBaseAddress(image->surface);
		for (GLint y = 0; y < height && y < image->height; y++) {
			memcpy(base + row * (size_t)y, pixels + (size_t)y * (size_t)width * 4,
			    (size_t)(width < image->width ? width : image->width) * 4);
		}
		IOSurfaceUnlock(image->surface, 0, NULL);
	}
	free(pixels);
}

/* Before the first drawing of a frame: the textures whose IOSurfaces somebody has written to since. */
static void
frame_begin(struct eagl *e)
{
	GLint bound = 0;
	bool rebound = false;

	if (e->in_frame) {
		return;
	}
	e->in_frame = true;
	if (layer_probe && (e->frames % 16u) == 0) {
		unsigned epoch = 0;
		size_t length = sizeof(epoch);
		int rc = sysctlbyname("kern.poplar_settings_epoch", &epoch, &length, NULL, 0);
		if (rc && !layer_epoch && e->frames >= 1600) epoch = ~0u;
		if (epoch && epoch != layer_epoch) {
			layer_epoch = epoch;
			layer_begin = e->frames;
			layer_samples = 0;
			memset(layer_counts, 0, sizeof(layer_counts));
			memset(layer_seen, 0, sizeof(layer_seen));
			say("gl-at: [d14g14] Settings epoch=%u frame=%u sysctl=%d\n", epoch, e->frames + 1, rc);
		}
	}
	e->began = now_us();
	picture_begins();
	eagl_tracing = e->frames + 1 >= trace_first && e->frames + 1 <= trace_last;
	if ((trace_at != 0 && e->began >= trace_at) || (trace_draws != 0 && e->last_draws == trace_draws) || trace_function_met) {
		trace_left = trace_frames;      /* (once) */
		trace_at = 0;
		trace_draws = 0;
		trace_function_met = 0;
		trace_function = -1;
	}
	trace_placing = 0;
	if (trace_left != 0) {
		trace_left--;
		eagl_tracing = !trace_placed;
		trace_placing = trace_placed;
	} else if (eagl_tracing && trace_placed) {
		/* (gltrace=FIRST-LAST with gltrace_place: a line a draw for those frames too) */
		eagl_tracing = 0;
		trace_placing = 1;
	}
	if (eagl_tracing) {
		eagl_trace("---- frame %u (framebuffer %u)\n", e->frames + 1, e->framebuffer);
	}
	for (unsigned i = 0; i < e->image_count; i++) {
		struct image *image = &e->images[i];

		if (image->target || image->shared || IOSurfaceGetSeed(image->surface) == image->seed) {
			continue;
		}
		if (!rebound) {
			glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
			rebound = true;
		}
		glBindTexture(image->to, image->texture);
		surface_to_texture(e, image);
	}
	if (rebound) {
		glBindTexture(GL_TEXTURE_2D, (GLuint)bound);
	}
}

/*
 * Stage 10C.57: Maps' panels vanish for a picture, and three things may do it. With the boot argument
 * gltrial=1 the way to draw is chosen between two pictures by the minute the status bar shows, so that a video of the
 * screen tells which of them was tried: the minute modulo 4 is 0: as before; 1: the GPU is waited for before its read cache is emptied; 2: no visibility streams;
 * 3: without the savings of 10C.46 and 10C.47.
 */
static void
trial_choose(void)
{
	static const char *const names[] = { "as before", "waits around the read cache", "no visibility streams", "no savings of 10C.46/47" };
	static time_t said;
	time_t minute = time(NULL) / 60;

	if (trials == 0 || minute == said) {
		return;
	}
	said = minute;
	poplar_trial = (unsigned)(minute % 4);
	fresh_pictures = poplar_trial != 3 && trials == 2;
	say("poplar-gl: [10C.57] minute %u: %s\n", (unsigned)(minute % 60), names[poplar_trial]);
}

/*
 * glFlush, glFinish: what was drawn must be where the display takes it from. `finished`: the
 * library has been waited for already.
 */
static void frame_functions(struct eagl *e);
static void badge_picture_ends(struct eagl *e);
static void folder_frame(const struct eagl *e);
static void
frame_end(struct eagl *e, bool finished)
{
	static unsigned unfollowed;
	uint64_t before, waited, after;
	unsigned copied = 0, in_place = 0;
	const struct image *target = NULL;

	clear_now(e);
	before = now_us();
	for (unsigned i = 0; i < e->image_count; i++) {
		if (e->images[i].target && e->images[i].drawn && (target == NULL || e->images[i].width > target->width)) {
			target = &e->images[i];
		}
		if (e->images[i].target && e->images[i].drawn && e->images[i].mirror != 0) {
			static __thread unsigned mirrors, full;
			if (e->images[i].width >= 700 && e->images[i].height >= 1200) full++;
			if (++mirrors % 240 == 0 && layer_probe)
				say("poplar-gl: [d14g14] mirrors=%u full=%u frame=%u\n", mirrors, full, e->frames+1);
			target_to_surface(e, &e->images[i]);    /* (the GPU's copy: before what follows sends it out) */
			in_place++;
			uint64_t start = now_us();
			glFlush();
			e->tail_flush += now_us() - start;
		}
		if (e->images[i].target && e->images[i].drawn && e->images[i].shared) {
			in_place++;
		}
	}
	if (in_place != 0 && !finished && wait_for_frames) {
		uint64_t start = now_us();
		glFinish();
		e->tail_finish += now_us() - start; /* the display's driver reads the surface as soon as it is told of it */
	} else if (in_place != 0 && !finished && sync_frames) {
		/*
		 * The display's driver waits for the last submission that named the surface -- and Mesa's
		 * freedreno may still hold a batch back after glFlush, to merge it with the next (submit
		 * merging, for small submissions). A fence that is asked to flush and waited for not at all
		 * sends everything held back to the kernel now; the GPU is not waited for. (Taken once for
		 * the cause of frames with parts missing; that was drawing into the surface itself, see
		 * blit_targets.)
		 */
		GLsync sync = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);

		if (sync != NULL) {
			(void)glClientWaitSync(sync, GL_SYNC_FLUSH_COMMANDS_BIT, 0);
			glDeleteSync(sync);
		}
	}
	waited = now_us();
	for (unsigned i = 0; i < e->image_count; i++) {
		if (e->images[i].target && e->images[i].drawn) {
			copied += !e->images[i].shared;
			target_to_surface(e, &e->images[i]);
			if (shown_texture != 0) {
				show_texture(e, &e->images[i]);
			}
		}
	}
	if (!e->in_frame) {
		return;
	}
	after = now_us();
	e->in_frame = false;
	e->frames++;
	trial_choose();
	badge_picture_ends(e);
	folder_frame(e);
	picture_ends(e, after, after - before);
	asked_for(e, target, after - e->began);
	static __thread unsigned slow_reports;
	if (layer_probe && (e->frames <= 16 || e->frames % 120 == 0 ||
	    (after - e->began > 25000 && slow_reports++ < 32))) {
		say("poplar-gl: [d14g16] sync frame=%u gap_us=%llu flush_us=%llu finish_call_us=%llu mirror_flush_us=%llu tail_finish_us=%llu wait_stage_us=%llu\n",
		    e->frames, e->last_end && e->began >= e->last_end ? e->began - e->last_end : 0,
		    e->flushing, e->finishing, e->tail_flush, e->tail_finish, waited - before);
		say("poplar-gl: [d14g16] frame=%u began_us=%llu ended_us=%llu work_us=%llu finish_us=%llu draws=%u targets=%u copied=%u\n",
		    e->frames, e->began, after, after >= e->began ? after - e->began : 0,
		    after >= before ? after - before : 0, e->draws, in_place, copied);
	}
	if (latency_lines) {
		/* "tl: g FRAME began US ended US DRAWS": microseconds of mach_absolute_time (tools/latency.py) */
		say("tl: g %u began %llu ended %llu %u\n", e->frames, e->began, after, e->draws);
	}
	if (frame_lines) {
		/*
		 * One line a frame, for matching with a screen recording (the kernel's rec_ring, whose log
		 * says when it began in the same time): when the frame ended, in the kernel's time; what was
		 * drawn; into which of the display's surfaces and, of the first draw or clear into it, the
		 * scissor box -- CoreAnimation draws only what has changed, inside that box, and leaves the
		 * rest of the surface as it was --; and the draws of the blur whose radius varies.
		 */
		say("poplar-gl: f %u at %llu.%03llu s: %u draws, %u clears; display surface %u, %u draws into it, box %s %d,%d %dx%d; "
		    "vrd %u vrb %u; %u in place, %u copied; spans %u solid %u blended, ends %u %u; other %u %u\n", e->frames,
		    after / 1000000, after / 1000 % 1000, e->draws, e->clears, e->line.surface, e->line.into_display, e->line.boxed ? "on" : "off", e->line.box[0], e->line.box[1],
		    e->line.box[2], e->line.box[3], e->line.vrd, e->line.vrb, in_place, copied, e->line.solid_spans, e->line.blended_spans,
		    e->line.solid_ends, e->line.blended_ends, e->line.other_spans, e->line.other_ends);
		bzero(&e->line, sizeof(e->line));
		frame_functions(e);
	}
	if (in_place == 0 && copied == 0 && e->draws != 0 && unfollowed < 8) {
		/* (whatever it was drawn into is shown as it is, drawn or not: this is to be seen in the log) */
		unfollowed++;
		say("poplar-gl: frame %u: %u draws, and none into an IOSurface that is known here (framebuffer %u, texture %u)\n",
		    e->frames, e->draws, e->framebuffer, e->colour);
	}
	e->all_calls += e->calls;
	e->all_draws += e->draws;
	e->all_triangles += e->triangles;
	e->wait_us += waited - before;
	e->readback_us += after - waited;
	e->attach_us += e->attaching;
	e->flush_us += e->flushing;
	e->frame_us += after - e->began;
	if (e->calls > e->most_calls) {
		e->most_calls = e->calls;
	}
	if (e->triangles > e->most_triangles) {
		e->most_triangles = e->triangles;
	}
	if (e->frames <= 40 || e->frames % 20 == 0) {
		say("poplar-gl: frame %u: %u GL calls, %u draws, %u triangles, %u clears; %u textures refilled from IOSurfaces "
		    "(%llu KB); %u picture%s copied out, %u drawn in place; %llu us (%llu handing on, %llu waiting, %llu copying "
		    "out), %llu before it for the IOSurfaces\n", e->frames, e->calls, e->draws, e->triangles, e->clears, e->uploads,
		    e->upload_bytes >> 10, copied, copied == 1 ? "" : "s", in_place, after - e->began, e->flushing, waited - before,
		    after - waited, e->attaching);
	}
	if (e->frames == 30 || e->frames % 200 == 0) {
		summary(e);
	}
	census_report();
	if (e->frames == 120 && e->errors == 0) {
		check_errors = 0;
	}
	e->last_draws = e->draws;
	e->calls = e->draws = e->triangles = e->uploads = e->clears = 0;
	e->last_end = after;
	e->finishing = e->tail_flush = e->tail_finish = 0;
	e->upload_bytes = e->attaching = e->flushing = 0;
}

#ifndef GL_BLEND
#define GL_BLEND                        0x0be2
#endif
/* (glframes=1) a draw of lines, into the display's picture or another: CoreAnimation fills glyphs span by span */
static void
count_spans(struct eagl *e, GLenum mode, GLsizei count)
{
	struct image *image;

	if (!frame_lines || mode != GL_LINES) {
		return;
	}
	if (e->framebuffer == 0 || e->colour == 0 || (image = image_of(e, e->colour)) == NULL || !image->target ||
	    image->width < 1000 || image->height < 2000) {
		e->line.other_spans++;
		e->line.other_ends += (unsigned)count;
		return;
	}
	if (glIsEnabled(GL_BLEND)) {
		e->line.blended_spans++;
		e->line.blended_ends += (unsigned)count;
	} else {
		e->line.solid_spans++;
		e->line.solid_ends += (unsigned)count;
	}
}

/* Something is about to be drawn into the framebuffer that is bound. */
/*
 * CoreAnimation's flushes in the middle of a picture. A program that reads what is under it samples the
 * very texture it draws into, and before each such draw CoreAnimation calls glFlush, for what was drawn
 * to be there: fifteen times a picture at the home screen (Stage 10C.17). That is not a picture's end,
 * and nothing is copied or handed on for it. Nor does it have to be flushed if nothing was drawn, since
 * the last flush, where the draw reads: so the flush waits for the draw, and what is drawn is kept
 * account of, as boxes in the target's pixels. Whatever is not known counts as drawn everywhere.
 */
static bool driver_has_fb_fetch(void);

static bool
reads_picture(const void *caller)
{
	static const void *known;       /* (QuartzCore's place that readies a draw; there are two of them) */
	const uint32_t *code = caller;

	if (caller == known) {
		return true;
	}
	/* ldr x8, [x8, #0x440]; mov x0, x24; blr x8: that entry of its context's is this flush */
	if (caller == NULL || ((uintptr_t)caller & 3) != 0 || code[-3] != 0xf9422108 || code[-1] != 0xd63f0100) {
		return false;
	}
	known = caller;
	return true;
}

/* Everything is with the GPU: what is read from here on finds what was drawn. */
static void
read_pushed(struct eagl *e)
{
	e->touched_count = 0;
	e->touched_lost = false;
	e->read_wanted = false;
}

/* A flush held back is made after all. */
static void
read_settle(struct eagl *e)
{
	if (e->read_wanted) {
		clear_now(e);
		badge_flushed(e);
		uint64_t began = now_us();
		glFlush();
		cost.flushed_us += now_us() - began;
		cost.flushes++;
		read_pushed(e);
	}
}

/* glFlush by CoreAnimation; true: it was for a draw that reads the picture, and is held back until that. */
static bool
read_flush(struct eagl *e, const void *caller)
{
	bool own = false;

	if (!picture_reads || driver_has_fb_fetch() || !reads_picture(caller)) {
		return false;
	}
	for (unsigned unit = 0; unit < 8; unit++) {
		own |= e->colour != 0 && e->bound[unit] == e->colour;
	}
	if (!own) {
		e->reads_other++;               /* another name of the picture, perhaps: all of it, as before */
		return false;
	}
	if (e->reads++ == 0) {
		e->touched_lost = true;         /* (no account was kept until now) */
	}
	e->read_wanted = true;
	if (picture_reads == 1) {
		read_settle(e);
	}
	return true;
}

/* A program made anew or gone: its matrix is not known. */
static void
read_forget(struct eagl *e, GLuint program)
{
	e->placings[program % PLACINGS].program = 0;
}

static void
read_matrix(struct eagl *e, GLint location, GLsizei count, GLboolean transpose, const GLfloat *value)
{
	struct placing *p = &e->placings[e->program % PLACINGS];

	if (e->program == 0) {
		return;
	}
	if (p->program != e->program) {
		p->program = e->program;
		p->known = false;
		p->location = glGetUniformLocation(e->program, "vertex_matrix");
		p->own_place = glGetUniformLocation(e->program, "texmatD") >= 0;
	}
	if (p->location >= 0 && location == p->location) {
		p->known = count == 1 && !transpose && value != NULL;
		if (p->known) {
			memcpy(p->matrix, value, sizeof(p->matrix));
		}
	}
}

/*
 * Where a draw lands: up to READ_BOXES boxes (left, bottom, right, top) in the target's pixels, never
 * outside the scissor's. 0: nowhere. -1: not known.
 */
static int
draw_boxes_by(struct eagl *e, const GLfloat *matrix, GLenum mode, GLenum type, const void *indices, GLint first, GLsizei count,
    GLint boxes[READ_BOXES][4])
{
	const uint8_t *points = e->arrays[0].pointer;
	size_t stride = e->arrays[0].stride != 0 ? (size_t)e->arrays[0].stride : (size_t)e->arrays[0].size * sizeof(GLfloat);
	GLint view[4] = { 0 }, clip[4] = { 0 }, elements = 0;
	bool scissored = glIsEnabled(GL_SCISSOR_TEST);
	GLsizei each = mode == GL_TRIANGLES && count % 6 == 0 && count <= 6 * READ_BOXES ? 6 : count;
	int found = 0;

	if (matrix == NULL || points == NULL || e->array_buffer != 0 ||
	    e->arrays[0].type != GL_FLOAT || e->arrays[0].size < 2 || e->arrays[0].size > 4 || count <= 0 || count > 4096 ||
	    mode == 0 /* points have a size */) {
		return -1;
	}
	if (indices != NULL || type != 0) {
		glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &elements);
		if (elements != 0 || indices == NULL) {
			return -1;
		}
	}
	glGetIntegerv(GL_VIEWPORT, view);
	glGetIntegerv(GL_SCISSOR_BOX, clip);
	for (GLsizei start = 0; start < count; start += each) {
		GLfloat low[2] = { 1e9f, 1e9f }, high[2] = { -1e9f, -1e9f };
		GLint *box = boxes[found];

		for (GLsizei i = start; i < start + each; i++) {
			unsigned vertex = type == 0 ? (unsigned)(first + i) : type == GL_UNSIGNED_SHORT ? ((const uint16_t *)indices)[i] :
			    type == GL_UNSIGNED_BYTE ? ((const uint8_t *)indices)[i] : ((const uint32_t *)indices)[i];
			GLfloat at[4] = { 0, 0, 0, 1 }, out[4];

			memcpy(at, points + (size_t)vertex * stride, (size_t)e->arrays[0].size * sizeof(GLfloat));
			for (unsigned row = 0; row < 4; row++) {
				out[row] = matrix[row] * at[0] + matrix[4 + row] * at[1] + matrix[8 + row] * at[2] +
				    matrix[12 + row] * at[3];
			}
			if (!(out[3] > 1e-6f)) {
				return -1;
			}
			for (unsigned axis = 0; axis < 2; axis++) {
				GLfloat place = (out[axis] / out[3] + 1) * 0.5f * (GLfloat)view[2 + axis] + (GLfloat)view[axis];

				if (!(place > -1e6f && place < 1e6f)) {
					return -1;
				}
				low[axis] = place < low[axis] ? place : low[axis];
				high[axis] = place > high[axis] ? place : high[axis];
			}
		}
		for (unsigned axis = 0; axis < 2; axis++) {
			GLint from = view[axis], to = view[axis] + view[2 + axis];

			if (scissored) {
				from = clip[axis] > from ? clip[axis] : from;
				to = clip[axis] + clip[2 + axis] < to ? clip[axis] + clip[2 + axis] : to;
			}
			box[axis] = (GLint)low[axis] - 2 > from ? (GLint)low[axis] - 2 : from;
			box[2 + axis] = (GLint)high[axis] + 3 < to ? (GLint)high[axis] + 3 : to;
		}
		found += box[0] < box[2] && box[1] < box[3];
	}
	return found;
}

static int
draw_boxes(struct eagl *e, GLenum mode, GLenum type, const void *indices, GLint first, GLsizei count,
    GLint boxes[READ_BOXES][4])
{
	const struct placing *p = &e->placings[e->program % PLACINGS];

	return draw_boxes_by(e, e->program != 0 && p->program == e->program && p->known ? p->matrix : NULL, mode, type, indices, first,
	    count, boxes);
}

/* What was drawn into a texture since the last flush, for boxes to be added to; `make`: if none yet, begin one. */
static struct touched *
touched_of(struct eagl *e, GLuint texture, bool make)
{
	struct touched *t;

	for (unsigned i = 0; i < e->touched_count; i++) {
		if (e->touched[i].texture == texture) {
			return &e->touched[i];
		}
	}
	if (!make) {
		return NULL;
	}
	if (e->touched_count == TOUCHED) {
		e->touched_lost = true;
		return NULL;
	}
	t = &e->touched[e->touched_count++];
	t->texture = texture;
	t->count = 0;
	t->all = false;
	return t;
}

static void
touch(struct eagl *e, int count, GLint boxes[][4])
{
	struct touched *t;

	if (e->colour == 0 || e->reads == 0 || (t = touched_of(e, e->colour, true)) == NULL || t->all) {
		return;
	}
	if (count < 0) {
		t->all = true;
		return;
	}
	for (int i = 0; i < count; i++) {
		if (t->count < TOUCHED_BOXES) {
			memcpy(t->box[t->count++], boxes[i], sizeof(t->box[0]));
		} else {
			GLint *last = t->box[TOUCHED_BOXES - 1];

			last[0] = boxes[i][0] < last[0] ? boxes[i][0] : last[0];
			last[1] = boxes[i][1] < last[1] ? boxes[i][1] : last[1];
			last[2] = boxes[i][2] > last[2] ? boxes[i][2] : last[2];
			last[3] = boxes[i][3] > last[3] ? boxes[i][3] : last[3];
		}
	}
}

#ifndef GL_TEXTURE0
#define GL_TEXTURE0                     0x84c0
#endif
#ifndef GL_BLEND_DST_RGB
#define GL_BLEND_DST_RGB                0x80c8
#define GL_BLEND_SRC_RGB                0x80c9
#endif
static void *ca_context;
/* The first vertex' colour, in bytes. */
static void
bar_colour(const struct eagl *e, unsigned vertex, uint8_t colour[4])
{
	const uint8_t *at = e->arrays[1].pointer;
	size_t size = (size_t)e->arrays[1].size;

	if (at == NULL || e->array_buffer != 0 || size != 4) {
		return;
	}
	if (e->arrays[1].type == GL_UNSIGNED_BYTE) {
		memcpy(colour, at + (size_t)vertex * (e->arrays[1].stride != 0 ? (size_t)e->arrays[1].stride : 4), 4);
	} else if (e->arrays[1].type == GL_FLOAT) {
		GLfloat value[4];

		memcpy(value, at + (size_t)vertex * (e->arrays[1].stride != 0 ? (size_t)e->arrays[1].stride : 16), 16);
		for (unsigned i = 0; i < 4; i++) {
			colour[i] = value[i] >= 1 ? 255 : value[i] > 0 ? (uint8_t)(value[i] * 255) : 0;
		}
	}
}

/*
 * Stage 10C.28: a draw is kept to the box it covers, with the scissor. CoreAnimation sets none for most draws, and
 * the driver then takes the whole target as drawn in: it loads and stores all of the screen for one icon, each time
 * the screen's batch had to end for a label's small texture (some 18 times a picture at the Home screen, 70% of the
 * GPU's time in Stage 10C.27's log). Where a draw lands is known for the programs whose matrix is; if not, or if it
 * is nowhere, it is drawn as before. gltight=0 among the boot-args: all as before.
 */
struct kept {
	GLint box[4];
	bool on, scissored;
};

static struct kept
keep_begin(struct eagl *e, GLenum mode, GLenum type, const void *indices, GLint first, GLsizei count)
{
	static const GLfloat identity[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
	const struct placing *p = &e->placings[e->program % PLACINGS];
	const GLfloat *matrix = e->program == 0 ? (e->matrix != NULL ? e->matrix : identity) :
	    p->program == e->program && p->known ? p->matrix : NULL;
	GLint boxes[READ_BOXES][4], all[4];
	struct kept kept = { .on = false };
	int found;

	if (!tight_draws || e->colour == 0 || mode < GL_TRIANGLES) {
		return kept;
	}
	found = draw_boxes_by(e, matrix, mode, type, indices, first, count, boxes);
	if (found <= 0) {
		tight.blind += found < 0;
		return kept;
	}
	memcpy(all, boxes[0], sizeof(all));
	for (int i = 1; i < found; i++) {
		all[0] = boxes[i][0] < all[0] ? boxes[i][0] : all[0];
		all[1] = boxes[i][1] < all[1] ? boxes[i][1] : all[1];
		all[2] = boxes[i][2] > all[2] ? boxes[i][2] : all[2];
		all[3] = boxes[i][3] > all[3] ? boxes[i][3] : all[3];
	}
	kept.on = true;
	kept.scissored = glIsEnabled(GL_SCISSOR_TEST);
	glGetIntegerv(GL_SCISSOR_BOX, kept.box);
	glScissor(all[0], all[1], all[2] - all[0], all[3] - all[1]);
	if (!kept.scissored) {
		glEnable(GL_SCISSOR_TEST);
	}
	tight.kept++;
	return kept;
}

static void
keep_end(const struct kept *kept)
{
	if (!kept->on) {
		return;
	}
	if (!kept->scissored) {
		glDisable(GL_SCISSOR_TEST);
	}
	glScissor(kept->box[0], kept->box[1], kept->box[2], kept->box[3]);
}

/*
 * Stage 10C.62/63, with the boot argument badge=1: the round "-" badges of the Home screen's edit mode flicker, each for itself,
 * and neither what 10C.46/47 save, binning, the read cache, the flushes spared, the groups nor the copies of what is behind are to
 * blame. So it is measured. When a buffer of the screen is about to be drawn into again, it has long been shown, and the processor
 * looks at the lower half of each badge in it. A badge whose colour is another than a picture before has jumped. While there are
 * badges, one of the ways to draw after the other is taken, WAY_SECONDS each, and the jumps are counted for each.
 * What is behind all badges is taken at once, into one sheet: the screen eight times smaller (function 28), blurred there, and four
 * times smaller again; each badge reads its two by two pixels of that. So of GRABS pictures, one after the other, each step is written
 * into the log (grab_draw()), for the PC to do the arithmetic again and to find the first step that is wrong.
 */
#define WAY_SECONDS     12u
#define BADGE_FRAMES    8u              /* pictures whose draws are remembered */
#define BADGE_DRAWS     600u
#define BADGES          24u             /* on a picture */
#define BADGE_SITES     48u
#define BADGE_NAMES     8192u
#define JUMP            16              /* of 255 */
enum { WAY_AS_IT_IS, WAY_CLEARED, WAYS };
static const char *const way_names[WAYS] = { "as it is", "the sheet of what is behind cleared first" };
struct badge_draw {
	GLuint into, read[4], program;
	GLint box[4];
	uint16_t count;
	uint8_t function, kind;                 /* D draw, C clear, F flush, T copy into a texture */
	uint8_t made;                           /* g by a group's program, p by our plain one, c put off as covering, - as it came */
	bool blend;
};
struct badge_shown { GLint box[4]; GLuint from; };
struct badge_site { GLint x, y; int mean[3], contrast; unsigned frame; };
static struct {
	bool on, small[BADGE_NAMES];            /* small: pictures that were drawn reading themselves, by name */
	bool settled, sampled;
	GLuint sheet;                           /* function 28's, in this picture */
	unsigned way, since, seen, told, smalls, nowhere, dumps;
	uint64_t dumped, chosen;
	struct badge_frame {
		unsigned number, count, lost;
		struct badge_draw draw[BADGE_DRAWS];
	} *frames;
	struct badge_screen {
		uint32_t surface;
		unsigned frame, count, way;
		bool settled, grabbed;
		struct badge_shown shown[BADGES];
	} screens[4];
	struct badge_site sites[BADGE_SITES];
	unsigned pictures[WAYS], looks[WAYS], jumps[WAYS], jumped[WAYS], most[WAYS];
} badge;

static bool
badge_small(GLuint texture)
{
	return badge.on && texture != 0 && texture < BADGE_NAMES && badge.small[texture];
}

static struct badge_draw *
badge_note(struct eagl *e, uint8_t kind)
{
	struct badge_frame *f = &badge.frames[(e->frames + 1) % BADGE_FRAMES];

	if (f->number != e->frames + 1) {
		f->number = e->frames + 1;
		f->count = f->lost = 0;
	}
	if (f->count == BADGE_DRAWS) {
		f->lost++;
		return NULL;
	}
	struct badge_draw *d = &f->draw[f->count++];
	memset(d, 0, sizeof(*d));
	d->kind = kind;
	d->into = e->colour;
	d->made = '-';
	return d;
}

static bool
badge_square(const GLint box[4], GLint least, GLint most)
{
	const GLint width = box[2] - box[0], height = box[3] - box[1];

	return width >= least && width <= most && height >= least && height <= most && width * 4 <= height * 5 && height * 4 <= width * 5;
}

static void
badge_flushed(struct eagl *e)
{
	if (badge.on) {
		(void)badge_note(e, 'F');
	}
}

#define GRABS           3u
#define GRAB_PIECES     420u            /* (a picture has about 100) */
#define GRAB_LINES      4000u           /* (the kernel lets 4200 of them through) */
#define GRAB_ACROSS     150u            /* bytes in a line: the kernel cuts it at 255 letters, with the name before it */
struct grab_piece { char about[190]; uint8_t *data; size_t size; GLint width, height; };
static struct {
	unsigned left, picture, count;
	bool done;
	GLuint last, fine, own[2], program;     /* the picture drawn into last; the one made of the sheet; two badges' */
	uint8_t function;
	unsigned box_count;
	GLfloat boxes[256][4];                  /* what function 28 reads of the screen */
	struct grab_piece pieces[GRAB_PIECES];
} grab;

static struct grab_piece *
grab_room(size_t size)
{
	struct grab_piece *piece = grab.count < GRAB_PIECES ? &grab.pieces[grab.count] : NULL;

	if (piece == NULL || size == 0 || (piece->data = calloc(1, size)) == NULL) {
		return NULL;
	}
	piece->size = size;
	piece->width = piece->height = 0;
	grab.count++;
	return piece;
}

/* A texture as it is now. */
static void
grab_picture(struct eagl *e, GLuint texture, const char *what)
{
	GLint width = 0, height = 0, bound = 0, read = 0, pack = 0, length = 0;

	if (texture == 0) {
		return;
	}
	if (texture == e->colour) {
		clear_now(e);
	}
	glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
	glBindTexture(GL_TEXTURE_2D, texture);
	glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &width);
	glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &height);
	glBindTexture(GL_TEXTURE_2D, (GLuint)bound);
	struct grab_piece *piece = width > 0 && height > 0 && width <= 4096 && height <= 4096 ? grab_room((size_t)width * (size_t)height * 4) : NULL;
	if (piece == NULL) {
		return;
	}
	glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read);
	glGetIntegerv(GL_PACK_ALIGNMENT, &pack);
	glGetIntegerv(GL_PACK_ROW_LENGTH, &length);
	glBindFramebuffer(GL_READ_FRAMEBUFFER, e->reader);
	glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
	glPixelStorei(GL_PACK_ALIGNMENT, 1);
	glPixelStorei(GL_PACK_ROW_LENGTH, 0);
	glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, piece->data);
	const GLenum error = glGetError();
	glPixelStorei(GL_PACK_ALIGNMENT, pack);
	glPixelStorei(GL_PACK_ROW_LENGTH, length);
	glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
	glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)read);
	piece->width = width;
	piece->height = height;
	snprintf(piece->about, sizeof(piece->about), "picture %u, %s: texture %u, %dx%d, error %#x", grab.picture, what, texture, width,
	    height, error);
}

/* A draw: its numbers, and four arrays of four numbers for each corner. */
static void
grab_corners(struct eagl *e, unsigned function, const GLfloat *matrix, GLenum mode, GLenum type, const void *indices, GLint first, GLsizei count)
{
	GLint view[4] = { 0 }, clip[4] = { 0 }, elements = 0, filter = 0, blend[2] = { 0 };

	glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &elements);
	if (count <= 0 || count > 1024 || e->array_buffer != 0 || (type != 0 && (elements != 0 || indices == NULL))) {
		return;
	}
	struct grab_piece *piece = grab_room((16 + 20 + (size_t)count * 16) * sizeof(GLfloat));
	if (piece == NULL) {
		return;
	}
	GLfloat *to = (GLfloat *)(void *)piece->data;
	if (matrix != NULL) {
		memcpy(to, matrix, 16 * sizeof(GLfloat));
	}
	if (function < 90) {
		memcpy(to + 16, badge_numbers(function), 20 * sizeof(GLfloat));
	}
	to += 36;
	for (GLsizei i = 0; i < count; i++, to += 16) {
		const unsigned corner = type == 0 ? (unsigned)(first + i) : type == GL_UNSIGNED_SHORT ? ((const uint16_t *)indices)[i] :
		    type == GL_UNSIGNED_BYTE ? ((const uint8_t *)indices)[i] : ((const uint32_t *)indices)[i];
		for (unsigned a = 0; a < 4; a++) {
			const uint8_t *at = e->arrays[a].pointer;
			const GLint size = e->arrays[a].size > 4 ? 4 : e->arrays[a].size;
			const GLenum kind = e->arrays[a].type;
			const size_t each = kind == GL_FLOAT ? 4 : kind == 0x140b /* GL_HALF_FLOAT */ || kind == GL_UNSIGNED_SHORT ? 2 : 1;
			GLint on = 0;

			glGetVertexAttribiv(a, 0x8622 /* GL_VERTEX_ATTRIB_ARRAY_ENABLED */, &on);
			if (at == NULL || size <= 0 || !on) {
				continue;
			}
			at += (size_t)corner * (e->arrays[a].stride != 0 ? (size_t)e->arrays[a].stride : (size_t)size * each);
			for (GLint c = 0; c < size; c++) {
				uint16_t half;
				if (each == 4) {
					memcpy(&to[a * 4 + (unsigned)c], at + 4 * c, 4);
				} else if (each == 2) {
					memcpy(&half, at + 2 * c, 2);
					to[a * 4 + (unsigned)c] = half;
				} else {
					to[a * 4 + (unsigned)c] = at[c];
				}
			}
		}
	}
	if (function == 28) {
		const GLfloat *corners = (const GLfloat *)(const void *)piece->data + 36;
		for (GLsizei i = 0; i + 2 < count && mode == GL_TRIANGLES && grab.box_count < 256; i += 3) {
			GLfloat *box = grab.boxes[grab.box_count++];
			for (unsigned axis = 0; axis < 2; axis++) {
				const GLfloat a = corners[i * 16 + 8 + (GLint)axis], b = corners[(i + 1) * 16 + 8 + (GLint)axis], c = corners[(i + 2) * 16 + 8 + (GLint)axis];
				box[axis] = a < b ? (a < c ? a : c) : b < c ? b : c;
				box[2 + axis] = a > b ? (a > c ? a : c) : b > c ? b : c;
			}
		}
	}
	glGetIntegerv(GL_VIEWPORT, view);
	glGetIntegerv(GL_SCISSOR_BOX, clip);
	glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, &filter);
	glGetIntegerv(GL_BLEND_SRC_RGB, &blend[0]);
	glGetIntegerv(GL_BLEND_DST_RGB, &blend[1]);
	snprintf(piece->about, sizeof(piece->about), "picture %u, draw: f %u, p %u, mode %u, %d corners%s, into %u, reads %u %u %u %u, "
	    "view %d %d %d %d, clip %d %d %d %d %d, filter %#x, blend %d %#x %#x", grab.picture, function, e->program, mode, count,
	    matrix != NULL ? "" : ", NO MATRIX", e->colour, e->bound[0], e->bound[1], e->bound[2], e->bound[3], view[0], view[1], view[2], view[3],
	    glIsEnabled(GL_SCISSOR_TEST), clip[0], clip[1], clip[2], clip[3], filter, glIsEnabled(GL_BLEND), blend[0], blend[1]);
}

/* Before a draw of a picture that is written down: what the draws before made of their picture, and this draw. */
static void
grab_draw(struct eagl *e, bool screen, unsigned function, const GLfloat *matrix, GLenum mode, GLenum type, const void *indices, GLint first,
    GLsizei count)
{
	const GLuint into = e->colour;
	bool wanted = false;

	if (grab.last != 0 && (grab.last != into || grab.function != function || grab.program != e->program)) {
		char what[60];

		snprintf(what, sizeof(what), "after function %u, program %u", grab.function, grab.program);
		grab_picture(e, grab.last, what);
		grab.last = 0;
	}
	if (screen || into == 0 || badge.sheet == 0) {
		return;
	}
	for (unsigned unit = 0; unit < 4; unit++) {
		const GLuint read = e->bound[unit];
		if (read != 0 && read == badge.sheet && into != badge.sheet && grab.fine == 0) {
			grab.fine = into;
		}
		for (unsigned i = 0; i < 2 && read != 0 && read == grab.fine && into != grab.fine; i++) {
			if (grab.own[i] == into) {
				break;
			}
			if (grab.own[i] == 0) {
				grab.own[i] = into;
				break;
			}
		}
	}
	wanted = into == badge.sheet || into == grab.fine || into == grab.own[0] || into == grab.own[1];
	if (wanted) {
		grab_corners(e, function, matrix, mode, type, indices, first, count);
		grab.last = into;
		grab.function = (uint8_t)function;
		grab.program = e->program;
	}
}

/* The screen's picture half as large, and only where function 28 read it. */
static void
grab_smaller(struct grab_piece *piece, const GLfloat boxes[][4], unsigned count)
{
	const GLint width = piece->width / 2, height = piece->height / 2;
	uint8_t *to = calloc(1, (size_t)width * (size_t)height * 4);

	for (unsigned i = 0; i < count && to != NULL; i++) {
		const GLint left = (GLint)boxes[i][0] / 2 - 6, low = (GLint)boxes[i][1] / 2 - 6, right = (GLint)boxes[i][2] / 2 + 6,
		    high = (GLint)boxes[i][3] / 2 + 6;
		for (GLint y = low > 0 ? low : 0; y < high && y < height; y++) {
			for (GLint x = left > 0 ? left : 0; x < right && x < width; x++) {
				const uint8_t *at = piece->data + ((size_t)y * 2 * (size_t)piece->width + (size_t)x * 2) * 4, *next = at + (size_t)piece->width * 4;
				for (unsigned k = 0; k < 4; k++) {
					to[((size_t)y * (size_t)width + (size_t)x) * 4 + k] = (uint8_t)((at[k] + at[4 + k] + next[k] + next[4 + k] + 2) / 4);
				}
			}
		}
	}
	if (to != NULL) {
		free(piece->data);
		piece->data = to;
		piece->size = (size_t)width * (size_t)height * 4;
	}
}

/* Into the log, slowly, on a thread of its own: each piece packed by zlib and in letters. */
static void *
grab_write(void *unused)
{
	static const char letters[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	void *zlib = dlopen("/usr/lib/libz.1.dylib", RTLD_NOW);
	int (*pack)(uint8_t *, unsigned long *, const uint8_t *, unsigned long) = zlib != NULL ?
	    (int (*)(uint8_t *, unsigned long *, const uint8_t *, unsigned long))dlsym(zlib, "compress") : NULL;
	unsigned lines = 0, left = 0;

	(void)unused;
	for (unsigned i = 0; i < grab.count; i++) {
		struct grab_piece *piece = &grab.pieces[i];
		unsigned long size = piece->size + piece->size / 500 + 64;
		uint8_t *packed = pack != NULL ? malloc(size) : NULL;

		if (packed == NULL || pack(packed, &size, piece->data, piece->size) != 0 || lines + size / GRAB_ACROSS + 2 > GRAB_LINES) {
			left++;
			free(packed);
			free(piece->data);
			piece->data = NULL;
			continue;
		}
		say("poplar-dump: %u about %zu bytes in %lu; %s\n", i, piece->size, size, piece->about);
		lines++;
		for (unsigned long at = 0; at < size; at += GRAB_ACROSS, lines++) {
			char line[GRAB_ACROSS / 3 * 4 + 1];
			unsigned n = 0;

			for (unsigned long k = at; k < at + GRAB_ACROSS && k < size; k += 3) {
				const uint32_t three = (uint32_t)packed[k] << 16 | (k + 1 < size ? (uint32_t)packed[k + 1] << 8 : 0) | (k + 2 < size ? packed[k + 2] : 0);
				line[n++] = letters[three >> 18];
				line[n++] = letters[three >> 12 & 63];
				line[n++] = k + 1 < size ? letters[three >> 6 & 63] : '=';
				line[n++] = k + 2 < size ? letters[three & 63] : '=';
			}
			line[n] = 0;
			say("poplar-dump: %u.%lu %s\n", i, at / GRAB_ACROSS, line);
			usleep(4000);
		}
		free(packed);
		free(piece->data);
		piece->data = NULL;
	}
	say("poplar-why: [10C.64] badges: %u pieces written down in %u lines, %u left out%s\n", grab.count - left, lines, left, pack == NULL ? ", NO ZLIB" : "");
	return NULL;
}

/* After each picture. */
static void
grab_picture_ends(struct eagl *e)
{
	pthread_t thread;

	if (grab.left != 0) {
		if (grab.last != 0) {
			grab_picture(e, grab.last, "at the end");
		}
		for (unsigned i = 0; i < grab.count; i++) {
			if (strstr(grab.pieces[i].about, "the screen before") != NULL && grab.pieces[i].size == (size_t)grab.pieces[i].width * (size_t)grab.pieces[i].height * 4) {
				grab_smaller(&grab.pieces[i], grab.boxes, grab.box_count);
			}
		}
		grab.last = grab.fine = grab.own[0] = grab.own[1] = 0;
		grab.box_count = 0;
		grab.picture++;
		if (--grab.left == 0 && pthread_create(&thread, NULL, grab_write, NULL) == 0) {
			pthread_detach(thread);
		}
	} else if (!grab.done && badge.settled && badge.way == WAY_AS_IT_IS && badge.pictures[WAY_AS_IT_IS] > 60) {
		grab.done = true;
		grab.left = GRABS;
		grab.picture = e->frames + 1;
		say("poplar-why: [10C.64] badges: pictures %u to %u are written down\n", grab.picture, grab.picture + GRABS - 1);
	}
}

/* Nothing of what the sheet of what is behind had in it before. */
static void
sheet_clear(struct eagl *e)
{
	GLfloat colour[4] = { 0, 0, 0, 0 };
	GLboolean mask[4] = { 1, 1, 1, 1 };
	const bool boxed = glIsEnabled(GL_SCISSOR_TEST);

	clear_now(e);
	glGetFloatv(0x0c22 /* GL_COLOR_CLEAR_VALUE */, colour);
	glGetBooleanv(0x0c23 /* GL_COLOR_WRITEMASK */, mask);
	if (boxed) {
		glDisable(GL_SCISSOR_TEST);
	}
	glColorMask(1, 1, 1, 1);
	glClearColor(0, 0, 0, 0);
	glClear(GL_COLOR_BUFFER_BIT);
	glFlush();                              /* (a draw that reads the sheet is not told of this one) */
	glClearColor(colour[0], colour[1], colour[2], colour[3]);
	glColorMask(mask[0], mask[1], mask[2], mask[3]);
	if (boxed) {
		glEnable(GL_SCISSOR_TEST);
	}
}

/* Before a draw. */
static struct badge_draw *
badge_before_draw(struct eagl *e, GLenum mode, GLenum type, const void *indices, GLint first, GLsizei count)
{
	static const GLfloat identity[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
	const struct placing *p = &e->placings[e->program % PLACINGS];
	const GLfloat *matrix = e->program == 0 ? (e->matrix != NULL ? e->matrix : identity) :
	    p->program == e->program && p->known ? p->matrix : NULL;
	GLint boxes[READ_BOXES][4], view[4] = { 0 }, box[4] = { 0, 0, 0, 0 };
	bool own = false, small = false;

	int found = draw_boxes_by(e, matrix, mode, type, indices, first, count, boxes);
	for (int i = 0; i < found; i++) {
		if (i == 0) {
			memcpy(box, boxes[0], sizeof(box));
		}
		box[0] = boxes[i][0] < box[0] ? boxes[i][0] : box[0];
		box[1] = boxes[i][1] < box[1] ? boxes[i][1] : box[1];
		box[2] = boxes[i][2] > box[2] ? boxes[i][2] : box[2];
		box[3] = boxes[i][3] > box[3] ? boxes[i][3] : box[3];
	}
	struct badge_draw *d = badge_note(e, 'D');
	if (d != NULL) {
		d->program = e->program;
		memcpy(d->read, e->bound, sizeof(d->read));
		memcpy(d->box, box, sizeof(d->box));
		d->count = (uint16_t)count;
		d->function = ca_context != NULL ? *(*(uint8_t **)((char *)ca_context + 0x10) + 0x10) : 255;
		d->blend = glIsEnabled(0x0be2 /* GL_BLEND */);
	}
	for (unsigned unit = 0; unit < 8; unit++) {
		own |= e->colour != 0 && e->bound[unit] == e->colour;
		small |= unit < 4 && badge_small(e->bound[unit]);
	}
	struct image *image = image_of(e, e->colour);
	if (own && image == NULL && e->colour < BADGE_NAMES && badge_square(box, 50, 130)) {
		glGetIntegerv(GL_VIEWPORT, view);
		if (view[2] <= 300 && view[3] <= 300) {
			badge.smalls += !badge.small[e->colour];
			badge.small[e->colour] = true;
			badge.nowhere++;
		}
	}
	if (small && image != NULL && image->target && image->width == SCREEN_WIDTH && image->height == SCREEN_HEIGHT &&
	    badge_square(box, 50, 180)) {
		const uint32_t surface = IOSurfaceGetID(image->surface);
		for (unsigned i = 0; i < 4; i++) {
			struct badge_screen *screen = &badge.screens[i];
			if (screen->surface != surface || screen->count == BADGES) {
				continue;
			}
			struct badge_shown *b = &screen->shown[screen->count++];
			memcpy(b->box, box, sizeof(b->box));
			for (unsigned unit = 4; unit-- > 0;) {
				b->from = badge_small(e->bound[unit]) ? e->bound[unit] : b->from;
			}
			screen->grabbed = grab.left != 0;
			badge.seen = e->frames + 1;
			badge.nowhere = 0;
		}
	}
	if (d != NULL && d->function == 28 && image == NULL && badge.sheet == 0 && e->colour != 0) {
		badge.sheet = e->colour;
		if (grab.left != 0) {
			grab_picture(e, e->bound[0], "the screen before");
		}
		if (badge.way == WAY_CLEARED) {
			sheet_clear(e);
		}
	}
	if (grab.left != 0) {
		grab_draw(e, image != NULL, d != NULL ? d->function : 255, matrix, mode, type, indices, first, count);
	}
	return d;
}

/* The draws of a picture that have to do with a badge: into its small picture, or reading that, or on the screen where it is. */
static void
badge_tell(const struct eagl *e, unsigned number, const struct badge_shown *b, const char *what)
{
	const struct badge_frame *f = &badge.frames[number % BADGE_FRAMES];
	GLuint parts[8] = { b->from };
	unsigned said = 0, flushes = 0, count = 1;

	if (f->number != number) {
		say("poplar-why: [10C.63] badges: picture %u (%s) is forgotten\n", number, what);
		return;
	}
	say("poplar-why: [10C.63] badges: picture %u (%s), %u draws, %u not noted; the badge at %d,%d to %d,%d from texture %u\n", number, what, f->count,
	    f->lost, b->box[0], b->box[1], b->box[2], b->box[3], b->from);
	/* (and the pictures that one is made of) */
	for (unsigned i = 0; i < f->count; i++) {
		const struct badge_draw *d = &f->draw[i];
		for (unsigned unit = 0; unit < 4 && d->kind == 'D' && d->into == b->from; unit++) {
			const struct image *image = d->read[unit] != 0 ? image_of((struct eagl *)(uintptr_t)e, d->read[unit]) : NULL;
			bool known = d->read[unit] == 0 || image != NULL;
			for (unsigned k = 0; k < count; k++) {
				known |= parts[k] == d->read[unit];
			}
			if (!known && count < 8) {
				parts[count++] = d->read[unit];
			}
		}
	}
	for (unsigned i = 0; i < f->count && said < 60; i++) {
		const struct badge_draw *d = &f->draw[i];
		const struct image *image = d->into != 0 ? image_of((struct eagl *)(uintptr_t)e, d->into) : NULL;
		bool meets = image != NULL && d->box[0] < b->box[2] && b->box[0] < d->box[2] && d->box[1] < b->box[3] && b->box[1] < d->box[3];

		flushes += d->kind == 'F';
		for (unsigned k = 0; k < count; k++) {
			meets |= d->into == parts[k];
			for (unsigned unit = 0; unit < 4; unit++) {
				meets |= d->read[unit] == parts[k];
			}
		}
		if (!meets || d->kind == 'F') {
			continue;
		}
		say("poplar-why: [10C.63]   %u.%u %c%c into %u%s, box %d,%d to %d,%d; function %u, program %u, %u corners%s; reads %u %u %u %u\n", i, flushes,
		    d->kind, d->made, d->into, image != NULL ? " (screen)" : "", d->box[0], d->box[1], d->box[2], d->box[3], d->function, d->program, d->count,
		    d->blend ? ", blended" : "", d->read[0], d->read[1], d->read[2], d->read[3]);
		said++;
	}
}

/* What a badge looks like in the screen's buffer: the mean of a patch below the "-", and how much differs in it. */
static bool
badge_look_at(const struct image *image, const uint8_t *base, size_t row_bytes, const struct badge_shown *b, struct badge_site *to)
{
	const GLint size = b->box[2] - b->box[0] < b->box[3] - b->box[1] ? b->box[2] - b->box[0] : b->box[3] - b->box[1];
	const bool over = image->invert && image->mirror != 0;          /* (as target_to_surface() copies it) */
	const GLint top = over ? image->height - b->box[3] : b->box[1], bottom = over ? image->height - b->box[1] : b->box[3];
	const GLint x = (b->box[0] + b->box[2]) / 2, y = (top + bottom) / 2;
	const GLint left = x - size / 6, right = x + size / 6, from = y + size / 6, until = y + size * 3 / 10;
	unsigned sum[3] = { 0, 0, 0 }, count = 0;
	int least = 255, most = 0;

	if (left < 0 || right >= image->width || from < 0 || until >= image->height || right <= left || until <= from) {
		return false;
	}
	for (GLint line = from; line < until; line++) {
		const uint8_t *at = base + (size_t)line * row_bytes;
		/* (the GPU wrote it past the processor's cache, and the processor never writes it) */
		for (uintptr_t a = (uintptr_t)(at + left * 4) & ~(uintptr_t)63; a < (uintptr_t)(at + right * 4); a += 64) {
			__asm__ volatile ("dc civac, %0" :: "r"(a) : "memory");
		}
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	for (GLint line = from; line < until; line++) {
		const uint8_t *at = base + (size_t)line * row_bytes;
		for (GLint i = left; i < right; i++, count++) {
			for (unsigned k = 0; k < 3; k++) {
				sum[k] += at[i * 4 + (GLint)k];
			}
			least = at[i * 4 + 1] < least ? at[i * 4 + 1] : least;
			most = at[i * 4 + 1] > most ? at[i * 4 + 1] : most;
		}
	}
	for (unsigned k = 0; k < 3; k++) {
		to->mean[k] = (int)(sum[k] / count);
	}
	to->contrast = most - least;
	to->x = x;
	to->y = y;
	return true;
}

/* The first draw of a picture into a buffer of the screen: what was shown in it is looked at before it is gone. */
static void
badge_look(struct eagl *e, const struct image *image)
{
	const uint32_t surface = IOSurfaceGetID(image->surface);
	const unsigned now = e->frames + 1;
	struct badge_screen *screen = &badge.screens[0];

	for (unsigned i = 0; i < 4; i++) {
		if (badge.screens[i].surface == surface) {
			screen = &badge.screens[i];
			break;
		}
		screen = badge.screens[i].frame < screen->frame ? &badge.screens[i] : screen;
	}
	if (screen->surface == surface && now - screen->frame < 2) {
		return;                         /* (the same picture goes on after a flush) */
	}
	if (screen->surface == surface && screen->count != 0 && IOSurfaceLock(image->surface, kIOSurfaceLockReadOnly, NULL) == 0) {
		const uint8_t *base = IOSurfaceGetBaseAddress(image->surface);
		const size_t row = IOSurfaceGetBytesPerRow(image->surface);
		unsigned jumps = 0;

		for (unsigned i = 0; i < screen->count && base != NULL && row >= (size_t)image->width * 4; i++) {
			struct badge_site is, *site = NULL, *old = &badge.sites[0];
			if (!badge_look_at(image, base, row, &screen->shown[i], &is)) {
				continue;
			}
			is.frame = screen->frame;
			if (screen->grabbed) {
				say("poplar-why: [10C.63] badges: picture %u showed %d %d %d, contrast %d, at %d,%d to %d,%d\n", is.frame, is.mean[0], is.mean[1],
				    is.mean[2], is.contrast, screen->shown[i].box[0], screen->shown[i].box[1], screen->shown[i].box[2], screen->shown[i].box[3]);
			}
			for (unsigned k = 0; k < BADGE_SITES; k++) {
				struct badge_site *s = &badge.sites[k];
				if (s->frame != 0 && s->frame < is.frame && is.frame - s->frame <= 6 && abs(s->x - is.x) <= 14 && abs(s->y - is.y) <= 14) {
					site = s;
				}
				old = s->frame < old->frame ? s : old;
			}
			if (site == NULL) {
				*old = is;
				continue;
			}
			int most = abs(site->contrast - is.contrast) / 2;
			for (unsigned k = 0; k < 3; k++) {
				most = abs(site->mean[k] - is.mean[k]) > most ? abs(site->mean[k] - is.mean[k]) : most;
			}
			if (screen->settled) {
				badge.looks[screen->way]++;
				badge.jumps[screen->way] += most > JUMP;
				badge.most[screen->way] = (unsigned)most > badge.most[screen->way] ? (unsigned)most : badge.most[screen->way];
				jumps += most > JUMP;
			}
			if (most > JUMP && screen->settled && screen->way == WAY_AS_IT_IS && badge.dumps < 4 && now_us() - badge.dumped > 3000000) {
				badge.dumps++;
				badge.dumped = now_us();
				say("poplar-why: [10C.63] badges: A JUMP at %d,%d of picture %u: %d %d %d, contrast %d; in picture %u %d %d %d, contrast %d\n", is.x, is.y,
				    is.frame, is.mean[0], is.mean[1], is.mean[2], is.contrast, site->frame, site->mean[0], site->mean[1], site->mean[2],
				    site->contrast);
				badge_tell(e, site->frame, &screen->shown[i], "before");
				badge_tell(e, is.frame, &screen->shown[i], "jumped");
			}
			*site = is;
		}
		IOSurfaceUnlock(image->surface, kIOSurfaceLockReadOnly, NULL);
		if (screen->settled) {
			badge.pictures[screen->way]++;
			badge.jumped[screen->way] += jumps != 0;
		}
		if (!badge.sampled && screen->settled && screen->way == WAY_AS_IT_IS && badge.pictures[0] > 20) {
			badge.sampled = true;
			badge_tell(e, screen->frame, &screen->shown[0], "a sample");
		}
	}
	screen->surface = surface;
	screen->frame = now;
	screen->count = 0;
	screen->way = badge.way;
	screen->settled = badge.settled;
	screen->grabbed = false;
}

static void
badge_counts(void)
{
	for (unsigned way = 0; way < WAYS; way++) {
		if (badge.looks[way] != 0) {
			say("poplar-why: [10C.63] badges, way %u (%s): %u OF %u PICTURES JUMPED; %u of %u looks, the farthest %u\n", way, way_names[way],
			    badge.jumped[way], badge.pictures[way], badge.jumps[way], badge.looks[way], badge.most[way]);
		}
	}
}

/* After a picture: the way for the next one. */
static void
badge_way(struct eagl *e, unsigned way)
{
	if (way == badge.way) {
		return;
	}
	badge.way = way;
	badge.since = e->frames;
}

static void
badge_picture_ends(struct eagl *e)
{
	if (!badge.on) {
		return;
	}
	if (badge.nowhere > 2000 && badge.told == 0) {
		badge.told = 1;
		say("poplar-why: [10C.63] badges: %u small pictures that read themselves, and NONE OF THEM ON THE SCREEN\n", badge.smalls);
	}
	const bool there = badge.seen != 0 && e->frames - badge.seen < 120;
	const unsigned turn = (unsigned)(now_us() / (WAY_SECONDS * 1000000ull));
	const unsigned way = there && grab.done && grab.left == 0 ? turn % WAYS : WAY_AS_IT_IS;
	if (there && badge.chosen == 0) {
		say("poplar-why: [10C.63] badges: there are some, %u small pictures\n", badge.smalls);
	}
	if ((badge.chosen != 0 && !there) || (there && way != badge.way && way == WAY_AS_IT_IS)) {
		badge_counts();
	}
	badge.chosen = there;
	badge_way(e, way);
	badge.settled = there && e->frames - badge.since > 30;
	badge.sheet = 0;
	grab_picture_ends(e);
}

/*
 * Stage 10C.46: a label's shadow is the first draw into a small picture that was cleared just before, and its program
 * reads what is under it there: nothing. CoreAnimation asks for a flush for that, and a flush sends out all there is, the
 * pass over the screen too, some 25 times a picture. So the program is given a texture with nothing in it, and the clear
 * and the draw go together.
 */
static bool
nothing_read(struct eagl *e)
{
	static const uint8_t none[4];
	unsigned units = 0;

	if (e->unclear != GL_COLOR_BUFFER_BIT || e->unclear_boxed || group_of(e, e->colour) == NULL || e->bound[0] == e->colour) {
		return false;
	}
	for (unsigned i = 0; i < 4; i++) {
		if (e->unclear_colour[i] != 0 || !e->unclear_mask[i]) {
			return false;
		}
	}
	for (unsigned unit = 1; unit < 8; unit++) {
		units |= e->bound[unit] == e->colour ? 1u << unit : 0;
	}
	if (units == 0) {
		return false;
	}
	for (unsigned unit = 1; unit < 8; unit++) {
		if ((units & 1u << unit) == 0) {
			continue;
		}
		glActiveTexture(GL_TEXTURE0 + unit);
		if (e->nothing == 0) {
			glGenTextures(1, &e->nothing);
			glBindTexture(GL_TEXTURE_2D, e->nothing);
			glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, none);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, 0x812f /* GL_CLAMP_TO_EDGE */);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, 0x812f);
		} else {
			glBindTexture(GL_TEXTURE_2D, e->nothing);
		}
	}
	glActiveTexture(GL_TEXTURE0 + e->unit);
	e->nothing_units = units;
	if (++e->nothing_reads == 1 || e->nothing_reads % 16384 == 0) {
		say("poplar-gl: [10C.46] %u reads of an empty picture not flushed for, %u pictures cleared\n", e->nothing_reads, e->renewed);
	}
	return true;
}

/* After that draw: the units as CoreAnimation has them. */
static void
nothing_done(struct eagl *e)
{
	if (e->nothing_units == 0) {
		return;
	}
	for (unsigned unit = 1; unit < 8; unit++) {
		if (e->nothing_units & 1u << unit) {
			glActiveTexture(GL_TEXTURE0 + unit);
			glBindTexture(GL_TEXTURE_2D, e->bound[unit]);
		}
	}
	glActiveTexture(GL_TEXTURE0 + e->unit);
	e->nothing_units = 0;
}

/* Before every draw: the flush held back for it, if what it reads was drawn since the last; and its own account. */
static void
read_before_draw(struct eagl *e, GLenum mode, GLenum type, const void *indices, GLint first, GLsizei count)
{
	GLint boxes[READ_BOXES][4];
	int found;

	if (e->reads == 0) {
		return;
	}
	found = draw_boxes(e, mode, type, indices, first, count, boxes);
	if (e->read_wanted) {
		const struct touched *t = touched_of(e, e->colour, false);
		const struct placing *p = &e->placings[e->program % PLACINGS];
		const GLint *met = NULL;
		bool nothing = fresh_pictures && p->program == e->program && p->own_place && nothing_read(e);
		bool push = !nothing &&
		    (e->touched_lost || p->program != e->program || !p->own_place || (t != NULL && (found < 0 || t->all)));

		for (int i = 0; i < found && t != NULL && !push && !nothing; i++) {
			for (unsigned k = 0; k < t->count && met == NULL; k++) {
				const GLint *b = t->box[k];
				if (b[0] < boxes[i][2] && boxes[i][0] < b[2] && b[1] < boxes[i][3] && boxes[i][1] < b[3]) {
					met = b;
				}
			}
			push = met != NULL;
		}
		if (e->reads <= 8) {
			say("poplar-gl: [10C.18] read %u, program %u, %d boxes, the first %d,%d to %d,%d; %u drawn since%s; %s %d,%d to %d,%d\n",
			    e->reads, e->program, found, found > 0 ? boxes[0][0] : 0, found > 0 ? boxes[0][1] : 0, found > 0 ? boxes[0][2] : 0,
			    found > 0 ? boxes[0][3] : 0, t != NULL ? t->count : 0, t != NULL && t->all ? " and more" : "",
			    push ? "flushed for" : "not flushed", met != NULL ? met[0] : 0, met != NULL ? met[1] : 0,
			    met != NULL ? met[2] : 0, met != NULL ? met[3] : 0);
		}
		e->reads_blind += found < 0;
		if (push) {
			e->reads_flushed++;
			read_settle(e);
		}
		e->read_wanted = false;
	}
	touch(e, found, boxes);
}

static void
drawing(struct eagl *e)
{
	struct image *image;

	frame_begin(e);
	if (e->framebuffer != 0 && e->colour != 0 && (image = image_of(e, e->colour)) != NULL && image->target) {
		if (badge.on && !image->drawn && image->width == SCREEN_WIDTH && image->height == SCREEN_HEIGHT) {
			badge_look(e, image);
		}
		image->drawn = image->painted = true;
		if (frame_lines && image->width >= 1000 && image->height >= 2000) {
			/* the display's picture (a surface of its size): where this frame first draws into it */
			e->line.into_display++;
			if (!e->line.taken) {
				e->line.taken = true;
				e->line.boxed = glIsEnabled(GL_SCISSOR_TEST);
				glGetIntegerv(GL_SCISSOR_BOX, e->line.box);
				e->line.surface = IOSurfaceGetID(image->surface);
			}
		}
	}
}

/* ---- the entries written by hand ---------------------------------------------------------------- */

static void
my_glBindTexture(void *context, GLenum target, GLuint texture)
{
	struct eagl *e = context;
	struct image *image;

	EAGL_ENTER(e, 0x30);
	if (eagl_tracing) {
		eagl_trace("glBindTexture(%#x, %u)\n", target, texture);
	}
	glBindTexture(target, texture);
	if (target == GL_TEXTURE_2D && e->unit < 8) {
		e->bound[e->unit] = texture;
	}
	if (texture != 0 && e->image_count != 0 && (image = image_of(e, texture)) != NULL && !image->shared &&
	    (!image->target ? IOSurfaceGetSeed(image->surface) != image->seed || surface_changed(e, image) :
	    image->wrapped && !image->painted && surface_changed(e, image))) {
		uint64_t began = now_us();
		surface_to_texture(e, image);
		cost.filled_us += now_us() - began;
	}
	EAGL_LEAVE(e, 0x30);
}


static void
my_glClear(void *context, GLbitfield mask)
{
	struct eagl *e = context;

	EAGL_ENTER(e, 0x58);
	drawing(e);
	read_settle(e);
	e->clears++;
	if (eagl_tracing) {
		eagl_trace("glClear(%#x)\n", mask);
	}
	clear_now(e);
	if (badge.on) {
		(void)badge_note(e, 'C');
	}
	if (e->reads != 0) {
		GLint box[1][4] = { { 0 } };

		glGetIntegerv(GL_SCISSOR_BOX, box[0]);
		box[0][2] += box[0][0];
		box[0][3] += box[0][1];
		touch(e, glIsEnabled(GL_SCISSOR_TEST) ? 1 : -1, box);
	}
	if ((mask & GL_COLOR_BUFFER_BIT) && e->colour != 0) {
		struct group_texture *g = group_of(e, e->colour);

		if (g != NULL) {
			GLfloat colour[4] = { 0 };

			g->boxed = glIsEnabled(GL_SCISSOR_TEST) && g->state != GROUP_VIBRANT;
			glGetIntegerv(GL_SCISSOR_BOX, g->box);
			g->state = GROUP_FRESH;         /* (a group about to be drawn: see group_draw_begin()) */
			glGetFloatv(GL_COLOR_CLEAR_VALUE, colour);
			g->nothing = colour[3] == 0;
			veil_clear(e);
		}
	}
	if (e->colour != 0) {
		/* what is about to be cleared may be what the next draw reads: see reads_what_it_writes() */
		e->unclear = mask;
		e->unclear_boxed = glIsEnabled(GL_SCISSOR_TEST);
		glGetIntegerv(GL_SCISSOR_BOX, e->unclear_box);
		glGetFloatv(GL_COLOR_CLEAR_VALUE, e->unclear_colour);
		glGetBooleanv(0x0c23, e->unclear_mask);
	} else {
		glClear(mask);
		trace_mutation(e, "clear");
	}
	EAGL_LEAVE(e, 0x58);
}

/* While calls are written down: what a draw has left in the middle of what it drew into, and near its top. */

static void
trace_pixels(struct eagl *e)
{
	GLint view[4] = { 0, 0, 0, 0 };
	uint8_t middle[4] = { 0, 0, 0, 0 }, low[4] = { 0, 0, 0, 0 }, *all;
	unsigned lit = 0, left = ~0u, bottom = ~0u, right = 0, top = 0;

	glGetIntegerv(GL_VIEWPORT, view);
	glReadPixels(view[0] + view[2] / 2, view[1] + view[3] / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, middle);
	glReadPixels(view[0] + view[2] / 2, view[1] + view[3] / 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, low);
	/* ... and how much of the picture is anything but black, and where */
	if (trace_lit && view[2] > 0 && view[3] > 0 && (all = malloc((size_t)view[2] * (size_t)view[3] * 4)) != NULL) {
		glPixelStorei(GL_PACK_ALIGNMENT, 1);
		glReadPixels(view[0], view[1], view[2], view[3], GL_RGBA, GL_UNSIGNED_BYTE, all);
		glPixelStorei(GL_PACK_ALIGNMENT, 4);
		for (unsigned y = 0; y < (unsigned)view[3]; y++) {
			const uint8_t *row = all + (size_t)y * (size_t)view[2] * 4;

			for (unsigned x = 0; x < (unsigned)view[2]; x++) {
				if (row[4 * x] | row[4 * x + 1] | row[4 * x + 2]) {
					lit++;
					left = x < left ? x : left;
					right = x > right ? x : right;
					bottom = y < bottom ? y : bottom;
					top = y > top ? y : top;
				}
			}
		}
		free(all);
	}
	eagl_trace("    framebuffer %u (%d x %d): middle %u %u %u %u, an eighth up %u %u %u %u (red green blue alpha); %u pixels "
	    "not black, within %d,%d to %d,%d%s\n", e->framebuffer, view[2], view[3], middle[0], middle[1], middle[2], middle[3],
	    low[0], low[1], low[2], low[3], lit, lit ? (int)left : 0, lit ? (int)bottom : 0, (int)right, (int)top,
	    glGetError() ? " (not readable)" : "");
}

#define GL_TEXTURE_INTERNAL_FORMAT      0x1003
#define GL_TEXTURE0                     0x84c0

/*
 * What a draw that is being written down is made of: the texture on the first unit, and the
 * first corners as CoreAnimation has them in its arrays (place, colour, place in the texture).
 */
static void
trace_draw(struct eagl *e, GLenum type, const void *indices, GLint first, GLsizei count)
{
	char textures[384] = "";
	size_t used = 0;

	for (unsigned unit = 0; unit < 4; unit++) {
		GLint width = 0, height = 0, format = 0;

		if (e->bound[unit] == 0) {
			continue;
		}
		glActiveTexture(GL_TEXTURE0 + unit);
		glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &width);
		glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &height);
		glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_INTERNAL_FORMAT, &format);
		used += (size_t)snprintf(textures + used, sizeof(textures) - used, " [%u] %u (%d x %d, %#x)", unit, e->bound[unit],
		    width, height, (unsigned)format);
	}
	glActiveTexture(GL_TEXTURE0 + e->unit);
	eagl_trace("    program %u, framebuffer %u, textures%s\n", e->program, e->framebuffer, textures);
	for (GLsizei i = 0; i < count && i < 12; i++) {
		unsigned vertex = indices == NULL ? (unsigned)(first + i) : type == GL_UNSIGNED_SHORT ?
		    ((const uint16_t *)indices)[i] : type == GL_UNSIGNED_BYTE ? ((const uint8_t *)indices)[i] :
		    ((const uint32_t *)indices)[i];
		char line[200] = "";
		size_t used = 0;

		for (unsigned a = 0; a < 3 && used < sizeof(line) - 60; a++) {
			const uint8_t *at = e->arrays[a].pointer;
			GLint size = e->arrays[a].size > 4 ? 4 : e->arrays[a].size;

			if (at == NULL || size <= 0) {
				continue;
			}
			at += (size_t)vertex * (size_t)(e->arrays[a].stride ? e->arrays[a].stride :
			    size * (e->arrays[a].type == GL_FLOAT ? 4 : 1));
			used += (size_t)snprintf(line + used, sizeof(line) - used, " [%u]", a);
			for (GLint c = 0; c < size; c++) {
				if (e->arrays[a].type == GL_FLOAT) {
					float value;

					memcpy(&value, at + 4 * c, 4);
					used += (size_t)snprintf(line + used, sizeof(line) - used, " %.5g", (double)value);
				} else {
					used += (size_t)snprintf(line + used, sizeof(line) - used, " %u", at[c]);
				}
			}
		}
		eagl_trace("    corner %u:%s\n", vertex, line);
	}
}

#define GL_BLEND                        0x0be2
#define GL_BLEND_DST_RGB                0x80c8
#define GL_BLEND_SRC_RGB                0x80c9
#define GL_HALF_FLOAT                   0x140b

static float
half_float(uint16_t half)
{
	int exponent = half >> 10 & 31;
	float value = exponent == 0 ? (float)(half & 1023) / 1024 / 16384 :
	    (1 + (float)(half & 1023) / 1024) * (exponent >= 15 ? (float)(1u << (exponent - 15)) : 1 / (float)(1u << (15 - exponent)));

	return half & 0x8000 ? -value : value;
}

static bool
probe_layer(struct eagl *e, bool indexed)
{
	if (!layer_probe || !layer_epoch || e->frames - layer_begin > 1800u || layer_samples >= 64 || e->bound[0] == 0) {
		return false;
	}
	struct image *im = image_of(e, e->bound[0]);
	if (im == NULL || im->target || im->height < 24 || im->height > 180 ||
	    im->width < 24 || im->width > 800) {
		return false;
	}
	static unsigned last_frame;
	if (layer_samples && e->frames - last_frame < 8u) return false;
	bool mask = im->format == 0x1906 || im->format == 0x190a;
	bool icon = im->width >= 48 && im->width <= 150 && abs(im->width - im->height) <= 4;
	bool label = im->height <= 90 && im->width >= 60 && im->width > im->height;
	if (!icon && !label) return false;
	unsigned group = im->shared ? 4 : mask ? (im->format == 0x1906 ? 0 : 1) : icon ? 2 : 3;
	unsigned sid = IOSurfaceGetID(im->surface);
	if (layer_counts[group] >= (group == 0 ? 20u : 12u)) return false;
	for (unsigned i = 0; i < layer_samples; i++) {
		if (layer_seen[i] == sid) return false;
	}
	GLint binding = 0;
	if (indexed) {
		glGetIntegerv(0x8895, &binding); /* ELEMENT_ARRAY_BUFFER_BINDING */
		if (binding) return false;
	}
	for (unsigned i = 0; i < 3; i++) {
		glGetVertexAttribiv(i, 0x889f, &binding); /* VERTEX_ATTRIB_ARRAY_BUFFER_BINDING */
		if (binding) return false;
	}
	last_frame = e->frames;
	layer_seen[layer_samples++] = sid;
	layer_counts[group]++;
	if (im->shared) {
		im->sampled_alpha = false;
		if (IOSurfaceLock(im->surface, kIOSurfaceLockReadOnly, NULL) == 0) {
			sample_grid(im, IOSurfaceGetBaseAddress(im->surface), IOSurfaceGetBytesPerRow(im->surface),
			    bytes_a_pixel(im->format, im->type), IOSurfaceGetPlaneCount(im->surface) != 0);
			IOSurfaceUnlock(im->surface, kIOSurfaceLockReadOnly, NULL);
		}
	}
	say("gl-at: [d14g14] Settings frame=%u group=%u sid=%u wrapped=%d inverted=%d output=%u quiet=%u\n",
	    e->frames + 1, group, sid, im->wrapped, im->invert, e->colour, im->quiet);
	say("gl-at: [d14g14] layer frame=%u tex=%u sid=%u %dx%d fmt=%#x shared=%d seed=%u/%u sampled=%d alpha=%u opaque=%u\n",
	    e->frames + 1, im->texture, IOSurfaceGetID(im->surface), im->width, im->height,
	    im->format, im->shared, im->seed, IOSurfaceGetSeed(im->surface), im->sampled_alpha, im->alpha_samples, im->opaque_samples);
	return true;
}

/* gltrace_place: a line about a draw, if any of its first corners is inside the rectangle (or the rectangle inside them). */
struct pixel_probe {
	int x, y, sx, sy;
	uint8_t source[4], before[4];
	bool valid;
};

static __thread struct pixel_probe probes[3];
static __thread struct {
	struct eagl *context;
	GLuint texture;
	unsigned frame;
	struct pixel_probe pixels[3];
	unsigned follow;
} pending_blit;

static void
trace_blit(struct eagl *e, struct image *image)
{
	if (pending_blit.context != e || pending_blit.texture != image->texture ||
	    pending_blit.frame != e->frames) return;
	pending_blit.context = NULL;
	GLint pack = 0, rows = 0, skip = 0;
	glGetIntegerv(0x88ed, &pack);
	glGetIntegerv(0x0d02, &rows);
	if (!rows) glGetIntegerv(0x0d03, &rows);
	glGetIntegerv(0x0d04, &skip);
	if (pack || rows || skip) return;
	for (unsigned i = 0; i < 3; i++) {
		struct pixel_probe *p = &pending_blit.pixels[i];
		if (!p->valid || p->x < 0 || p->y < 0 || p->x >= image->width || p->y >= image->height) continue;
		int y = image->invert ? image->height - 1 - p->y : p->y;
		uint8_t final[4] = {0}, mirror[4] = {0};
		glReadPixels(p->x, p->y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, final);
		glBindFramebuffer(GL_READ_FRAMEBUFFER, e->writer);
		glReadPixels(p->x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, mirror);
		glBindFramebuffer(GL_READ_FRAMEBUFFER, e->reader);
		say("gl-at: [d14g14] blit frame=%u sid=%u dst=%d,%d mirrorY=%d final=%02x%02x%02x%02x mirror=%02x%02x%02x%02x err=%x\n",
		    e->frames + 1, IOSurfaceGetID(image->surface), p->x, p->y, y, final[0], final[1], final[2], final[3],
		    mirror[0], mirror[1], mirror[2], mirror[3], glGetError());
	}
}

static void
sample_triangle(struct image *im, const GLfloat *m, const float v[3][4], const GLint *view, const GLint *clip)
{
	float du = v[1][2] - v[0][2], dv = v[1][3] - v[0][3];
	float eu = v[2][2] - v[0][2], ev = v[2][3] - v[0][3];
	float det = du * ev - dv * eu;
	if (det == 0) return;
	for (unsigned i = 0; i < 256; i++) {
		const uint8_t *src = im->grid[i];
		struct pixel_probe *p = &probes[src[3] == 0 ? 0 : src[3] == 255 ? 1 : 2];
		if (p->valid) continue;
		int sx = (int)(i % 16) * im->width / 16, sy = (int)(i / 16) * im->height / 16;
		float u = (sx + 0.5f) / im->width - v[0][2], t = (sy + 0.5f) / im->height - v[0][3];
		float a = (u * ev - t * eu) / det, b = (du * t - dv * u) / det;
		if (!(a >= 0 && b >= 0 && a + b <= 1)) continue;
		float x = v[0][0] * (1-a-b) + v[1][0] * a + v[2][0] * b;
		float y = v[0][1] * (1-a-b) + v[1][1] * a + v[2][1] * b;
		float w = m[3]*x + m[7]*y + m[15];
		if (!(w > 0)) continue;
		float nx = (m[0]*x + m[4]*y + m[12]) / w, ny = (m[1]*x + m[5]*y + m[13]) / w;
		if (!(nx >= -1 && nx < 1 && ny >= -1 && ny < 1)) continue;
		int px = view[0] + (int)((nx + 1) * 0.5f * view[2]);
		int py = view[1] + (int)((ny + 1) * 0.5f * view[3]);
		if (px < clip[0] || py < clip[1] || px >= clip[0]+clip[2] || py >= clip[1]+clip[3]) continue;
		p->x = px;
		p->y = py;
		p->sx = sx;
		p->sy = sy;
		memcpy(p->source, src, 4);
		glReadPixels(px, py, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, p->before);
		p->valid = glGetError() == 0;
		if (probes[0].valid && probes[1].valid && probes[2].valid) break;
	}
}

static void
compare_pixels(struct eagl *e)
{
	if (e->colour && (probes[0].valid || probes[1].valid || probes[2].valid)) {
		pending_blit.context = e;
		pending_blit.texture = e->colour;
		pending_blit.frame = e->frames;
		pending_blit.follow = 6;
		memcpy(pending_blit.pixels, probes, sizeof(probes));
	}
	for (unsigned i = 0; i < 3; i++) {
		struct pixel_probe *p = &probes[i];
		if (!p->valid) continue;
		p->valid = false;
		uint8_t after[4] = {0};
		glReadPixels(p->x, p->y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, after);
		if (pending_blit.context == e) memcpy(pending_blit.pixels[i].before, after, 4);
		say("gl-at: [d14g14] pixel frame=%u draw=%u src=%d,%d:%02x%02x%02x%02x dst=%d,%d before=%02x%02x%02x%02x after=%02x%02x%02x%02x err=%x\n",
		    e->frames+1, e->draws, p->sx, p->sy, p->source[0], p->source[1], p->source[2], p->source[3],
		    p->x, p->y, p->before[0], p->before[1], p->before[2], p->before[3],
		    after[0], after[1], after[2], after[3], glGetError());
	}
}

static void
trace_placed_draw(struct eagl *e, GLenum mode, GLenum type, const void *indices, GLint first, GLsizei count)
{
	float low[2] = { 1e9f, 1e9f }, high[2] = { -1e9f, -1e9f }, colour[4] = { 0, 0, 0, 0 }, where[2] = { 0, 0 };
	GLint blend[2] = { 0, 0 }, scissor[4] = { 0, 0, 0, 0 };
	char textures[384] = "";
	float vertices[96][4];
	memset(probes, 0, sizeof(probes));
	struct image *im = layer_probe && !trace_placing ? image_of(e, e->bound[0]) : NULL;
	size_t pos_stride = e->arrays[0].stride ? (size_t)e->arrays[0].stride : (size_t)e->arrays[0].size * sizeof(float);
	size_t uv_stride = e->arrays[2].stride ? (size_t)e->arrays[2].stride : (size_t)e->arrays[2].size * sizeof(float);
	bool compare = im && im->sampled_alpha && e->matrix && mode == GL_TRIANGLES &&
	    e->arrays[2].pointer && e->arrays[2].type == GL_FLOAT && e->arrays[2].size >= 2 &&
	    e->arrays[0].size >= 2 && pos_stride >= 8 && uv_stride >= 8;
	size_t used = 0;

	if (e->arrays[0].pointer == NULL || e->arrays[0].type != GL_FLOAT) {
		return;
	}
	for (GLsizei i = 0; i < count && i < 96; i++) {
		unsigned vertex = indices == NULL ? (unsigned)(first + i) : type == GL_UNSIGNED_SHORT ?
		    ((const uint16_t *)indices)[i] : type == GL_UNSIGNED_BYTE ? ((const uint8_t *)indices)[i] :
		    ((const uint32_t *)indices)[i];
		const uint8_t *at = (const uint8_t *)e->arrays[0].pointer + (size_t)vertex * pos_stride;
		float place[2];

		memcpy(place, at, sizeof(place));
		if (compare) {
			memcpy(vertices[i], place, 8);
			memcpy(vertices[i]+2, (const uint8_t *)e->arrays[2].pointer + (size_t)vertex * uv_stride, 8);
		}
		for (unsigned axis = 0; axis < 2; axis++) {
			low[axis] = place[axis] < low[axis] ? place[axis] : low[axis];
			high[axis] = place[axis] > high[axis] ? place[axis] : high[axis];
		}
		if (i == 0) {
			if (e->arrays[1].pointer != NULL && e->arrays[1].type == GL_HALF_FLOAT) {
				uint16_t halves[4];

				memcpy(halves, (const uint8_t *)e->arrays[1].pointer + (size_t)vertex * (size_t)e->arrays[1].stride, 8);
				for (unsigned part = 0; part < 4; part++) {
					colour[part] = half_float(halves[part]);
				}
			}
			if (e->arrays[2].pointer != NULL && e->arrays[2].type == GL_FLOAT) {
				memcpy(where, (const uint8_t *)e->arrays[2].pointer + (size_t)vertex * uv_stride, 8);
			}
		}
	}
	if (low[0] > trace_place[2] || high[0] < trace_place[0] || low[1] > trace_place[3] || high[1] < trace_place[1]) {
		return;
	}
	trace_listed = 1;
	if (compare) {
		GLint view[4], pack = 0, rows = 0, pixels = 0;
		glGetIntegerv(GL_VIEWPORT, view);
		glGetIntegerv(GL_SCISSOR_BOX, scissor);
		glGetIntegerv(0x88ed, &pack);
		glGetIntegerv(0x0d02, &rows);
		if (!rows) glGetIntegerv(0x0d03, &rows);
		glGetIntegerv(0x0d04, &pixels);
		GLint read = 0, draw = 0;
		glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read);
		glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw);
		bool pixel_uv = e->program == 0;
		for (GLsizei i = 0; i < count && i < 96; i++) {
			if (vertices[i][2] > 2 || vertices[i][3] > 2) pixel_uv = true;
		}
		if (pixel_uv) {
			for (GLsizei i = 0; i < count && i < 96; i++) {
				vertices[i][2] /= im->width;
				vertices[i][3] /= im->height;
			}
		}
		say("gl-at: [d14g14] UV frame=%u units=%s read=%d draw=%d\n", e->frames + 1,
		    pixel_uv ? "pixel" : "normalized", read, draw);
		if (read == draw && !pack && !rows && !pixels) {
			const GLint *clip = glIsEnabled(GL_SCISSOR_TEST) ? scissor : view;
			for (GLsizei i = 0; i+2 < count && i < 96; i += 3)
				sample_triangle(im, e->matrix, &vertices[i], view, clip);
		}
	}
	trace_middle[0] = (low[0] + high[0]) / 2;
	trace_middle[1] = (low[1] + high[1]) / 2;
	for (unsigned unit = 0; unit < 4; unit++) {
		GLint width = 0, height = 0, format = 0;
		struct image *image;

		if (e->bound[unit] == 0) {
			continue;
		}
		glActiveTexture(GL_TEXTURE0 + unit);
		glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &width);
		glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &height);
		glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_INTERNAL_FORMAT, &format);
		image = image_of(e, e->bound[unit]);
		used += (size_t)snprintf(textures + used, sizeof(textures) - used, " [%u] %u (%d x %d, %#x%s)", unit, e->bound[unit],
		    width, height, (unsigned)format, image == NULL ? "" : image->shared ? ", a surface's memory" :
		    image->wrapped ? ", a copy of wrapped memory" : ", a copy of a surface");
	}
	glActiveTexture(GL_TEXTURE0 + e->unit);
	glGetIntegerv(GL_BLEND_SRC_RGB, &blend[0]);
	glGetIntegerv(GL_BLEND_DST_RGB, &blend[1]);
	glGetIntegerv(GL_SCISSOR_BOX, scissor);
	say("gl-at: frame %u draw %u into %u (texture %u): %s of %d from %g,%g to %g,%g; program %u; textures%s; colour %g %g %g "
	    "%g; in the texture at %g,%g; blend %s %#x %#x; scissor %s %d,%d %dx%d\n", e->frames + 1, e->draws, e->framebuffer,
	    e->colour, mode == GL_TRIANGLES ? "triangles" : mode == 1 ? "lines" : "strips", count, (double)low[0], (double)low[1],
	    (double)high[0], (double)high[1], e->program, textures, (double)colour[0], (double)colour[1], (double)colour[2],
	    (double)colour[3], (double)where[0], (double)where[1], glIsEnabled(GL_BLEND) ? "on" : "off", blend[0], blend[1],
	    glIsEnabled(GL_SCISSOR_TEST) ? "on" : "off", scissor[0], scissor[1], scissor[2], scissor[3]);
}

/* gltrace_look: the pixel a listed draw has left in the middle of itself (the matrix is CoreAnimation's, the last it gave). */
static void
trace_placed_look(struct eagl *e)
{
	static const GLfloat identity[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
	const GLfloat *m = e->matrix != NULL ? e->matrix : identity;
	float x = m[0] * trace_middle[0] + m[4] * trace_middle[1] + m[12];
	float y = m[1] * trace_middle[0] + m[5] * trace_middle[1] + m[13];
	float w = m[3] * trace_middle[0] + m[7] * trace_middle[1] + m[15];
	GLint view[4] = { 0, 0, 0, 0 };
	uint8_t pixel[4] = { 0, 0, 0, 0 };
	int px, py;

	trace_listed = 0;
	compare_pixels(e);
	if (!trace_look || w == 0) {
		return;
	}
	glGetIntegerv(GL_VIEWPORT, view);
	px = view[0] + (int)((x / w + 1) / 2 * (float)view[2]);
	py = view[1] + (int)((y / w + 1) / 2 * (float)view[3]);
	GLint pack = 0;
	if (px < view[0] || py < view[1] || px >= view[0] + view[2] || py >= view[1] + view[3]) return;
	glGetIntegerv(0x88ed, &pack); /* PIXEL_PACK_BUFFER_BINDING */
	if (pack) return;
	glGetIntegerv(0x0d03, &pack); /* PACK_SKIP_ROWS */
	if (pack) return;
	glGetIntegerv(0x0d04, &pack); /* PACK_SKIP_PIXELS */
	if (pack) return;
	glReadPixels(px, py, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
	say("gl-at:     it left %u %u %u %u (red green blue alpha) at %d,%d of the framebuffer%s\n", pixel[0], pixel[1], pixel[2],
	    pixel[3], px, py, glGetError() ? " (not readable)" : "");
}

/* Limit synchronous reads to a few draws following a sampled Settings layer. */
static __thread struct {
	struct eagl *context;
	GLuint texture;
	unsigned uploads, draws;
} wallpaper;

/* Inspect the actual draw state before group/plain helpers restore it. */
static __thread unsigned video_draw_sid;

static void
trace_solid_vertices(struct eagl *e, GLsizei count, GLint first, GLenum type, const void *indices)
{
	GLint element_buffer = 0;
	if (type) glGetIntegerv(0x8895, &element_buffer);
	for (GLuint attr = 0; attr < 2; attr++) {
		GLint enabled = 0, buffer = 0, size = 0, format = 0, stride = 0, normalized = 0;
		void *pointer = NULL;
		GLfloat value[4] = {0, 0, 0, 1};
		glGetVertexAttribiv(attr, 0x8622, &enabled);
		glGetVertexAttribiv(attr, 0x889f, &buffer);
		glGetVertexAttribiv(attr, 0x8623, &size);
		glGetVertexAttribiv(attr, 0x8625, &format);
		glGetVertexAttribiv(attr, 0x8624, &stride);
		glGetVertexAttribiv(attr, 0x886a, &normalized);
		glGetVertexAttribPointerv(attr, 0x8645, &pointer);
		say("gl-at: [d14g18] solid frame=%u draw=%u attrib=%u enabled=%d buffer=%d element=%d format=%x size=%d stride=%d\n",
		    e->frames+1, e->draws, attr, enabled, buffer, element_buffer, format, size, stride);
		if (!enabled) {
			glGetVertexAttribfv(attr, 0x8626, value);
			say("gl-at: [d14g18] solid constant attrib=%u value=%g,%g,%g,%g\n",
			    attr, value[0], value[1], value[2], value[3]);
			continue;
		}
		if (buffer || element_buffer || !pointer || first < 0 || size < 1 || size > 4 ||
		    (format != GL_FLOAT && format != GL_HALF_FLOAT && format != GL_UNSIGNED_BYTE) ||
		    (type && (!indices || (type != GL_UNSIGNED_BYTE && type != GL_UNSIGNED_SHORT && type != 0x1405)))) continue;
		const size_t bytes = format == GL_FLOAT ? 4 : format == GL_HALF_FLOAT ? 2 : 1;
		for (GLsizei i = 0; i < count && i < 6; i++) {
			uint32_t vertex = (uint32_t)first + (uint32_t)i;
			if (type) {
				size_t index_size = type == GL_UNSIGNED_BYTE ? 1 : type == GL_UNSIGNED_SHORT ? 2 : 4;
				vertex = 0;
				memcpy(&vertex, (const uint8_t *)indices + i * index_size, index_size);
			}
			const uint8_t *sample = (const uint8_t *)pointer + vertex * (stride ? (size_t)stride : bytes * size);
			for (GLint j = 0; j < size; j++) {
				if (format == GL_FLOAT) memcpy(&value[j], sample + j * bytes, bytes);
				else if (format == GL_HALF_FLOAT) {
					uint16_t half;
					memcpy(&half, sample + j * bytes, bytes);
					value[j] = half_float(half);
				} else value[j] = sample[j] / (normalized ? 255.0f : 1.0f);
			}
			say("gl-at: [d14g18] solid vertex attrib=%u vertex=%u value=%g,%g,%g,%g\n",
			    attr, vertex, value[0], value[1], value[2], value[3]);
		}
	}
}

static void
trace_effective(struct eagl *e, GLenum mode, GLsizei count, GLint first, GLenum type, const void *indices)
{
	video_draw_sid = 0;
	if (!layer_probe) return;
	static __thread unsigned videos, follows, walls;
	bool follow = pending_blit.context == e && pending_blit.frame == e->frames &&
	    pending_blit.texture == e->colour && pending_blit.follow && follows < 64;
	bool wall = wallpaper.context == e && wallpaper.texture && wallpaper.texture == e->bound[0] && walls < 16;
	unsigned sid = 0;
	if (videos < 40) {
		for (unsigned i = 0; i < 3; i++) {
			struct image *im = e->bound[i] ? image_of(e, e->bound[i]) : NULL;
			if (im && im->surface && IOSurfaceGetPixelFormat(im->surface) == 0x34323076u) {
				sid = IOSurfaceGetID(im->surface);
				break;
			}
		}
	}
	if (!follow && !wall && !sid) return;
	if (follow) follows++;
	if (wall) walls++;
	if (sid) videos++;
	video_draw_sid = sid;
	GLint prog = 0, box[4] = {0}, view[4] = {0}, tex[3] = {0}, active = 0, fb = 0;
	glGetIntegerv(0x8b8d, &prog);
	static __thread unsigned solid_traces;
	if (follow && prog == 3 && solid_traces++ < 12)
		trace_solid_vertices(e, count, first, type, indices);
	glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &fb);
	glGetIntegerv(GL_VIEWPORT, view);
	glGetIntegerv(GL_SCISSOR_BOX, box);
	glGetIntegerv(0x84e0, &active);
	for (unsigned i = 0; i < 3; i++) {
		glActiveTexture(GL_TEXTURE0+i);
		glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex[i]);
	}
	glActiveTexture((GLenum)active);
	if (prog && (follow || wall)) {
		GLuint shaders[8] = {0};
		GLint shader_count = 0, uniforms = 0, sampler = 0;
		GLint filter_min = 0, filter_mag = 0, wrap_s = 0, wrap_t = 0;
		glGetAttachedShaders((GLuint)prog, 8, &shader_count, shaders);
		glGetProgramiv((GLuint)prog, GL_ACTIVE_UNIFORMS, &uniforms);
		glActiveTexture(GL_TEXTURE0);
		glGetIntegerv(0x8919, &sampler);
		glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, &filter_min);
		glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, &filter_mag);
		glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, &wrap_s);
		glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, &wrap_t);
		glActiveTexture((GLenum)active);
		say("gl-at: [d14g17] state frame=%u draw=%u prog=%d shaders=%u,%u count=%d uniforms=%d tex=%d sampler=%d filters=%x,%x wrap=%x,%x wall=%d\n",
		    e->frames+1, e->draws, prog, shaders[0], shaders[1], shader_count, uniforms,
		    tex[0], sampler, filter_min, filter_mag, wrap_s, wrap_t, wall);
		static __thread unsigned uniform_traces;
		static __thread unsigned program3_traces, program5_traces;
		bool trace_uniforms = prog == 3 ? program3_traces++ < 4 :
		    prog == 5 ? program5_traces++ < 4 : uniform_traces++ < 8;
		for (GLint i = 0; trace_uniforms && i < uniforms && i < 32; i++) {
			char name[128];
			GLsizei length = 0;
			GLint size = 0, location;
			GLenum type = 0;
			GLfloat value[16] = {0};
			glGetActiveUniform((GLuint)prog, (GLuint)i, sizeof(name), &length, &size, &type, name);
			if (length <= 0 || size != 1) continue;
			location = glGetUniformLocation((GLuint)prog, name);
			if (location < 0) continue;
			glGetUniformfv((GLuint)prog, location, value);
			say("gl-at: [d14g17] uniform frame=%u draw=%u prog=%d name=%s type=%x value=%g,%g,%g,%g\n",
			    e->frames+1, e->draws, prog, name, type, value[0], value[1], value[2], value[3]);
		}
	}
	say("gl-at: [d14g14] effective frame=%u draw=%u mode=%x n=%d prog=%d fb=%d dst=%u tex=%d,%d,%d video=%u wall=%d blend=%d clip=%d box=%d,%d,%d,%d view=%dx%d\n",
	    e->frames+1, e->draws, mode, count, prog, fb, e->colour, tex[0], tex[1], tex[2], sid, wall,
	    glIsEnabled(GL_BLEND), glIsEnabled(GL_SCISSOR_TEST), box[0], box[1], box[2], box[3], view[2], view[3]);
}

static void
trace_follow(struct eagl *e)
{
	if (!layer_probe) return;
	bool follow = pending_blit.context == e && pending_blit.frame == e->frames &&
	    pending_blit.texture == e->colour && pending_blit.follow;
	bool large = wallpaper.context == e && wallpaper.texture && wallpaper.texture == e->bound[0] &&
	    wallpaper.draws < 16;
	unsigned video = video_draw_sid;
	video_draw_sid = 0;
	if (!follow && !large && !video) return;
	if (follow) pending_blit.follow--;
	if (large) wallpaper.draws++;
	GLint pack = 0, rows = 0, skip = 0, read = 0, draw = 0;
	glGetIntegerv(0x88ed, &pack);
	glGetIntegerv(0x0d02, &rows);
	if (!rows) glGetIntegerv(0x0d03, &rows);
	glGetIntegerv(0x0d04, &skip);
	glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read);
	glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw);
	if (pack || rows || skip || read != draw) return;
	if (large || video) {
		GLint v[4] = {0};
		uint8_t rgb[4] = {0};
		glGetIntegerv(GL_VIEWPORT, v);
		if (v[2] > 0 && v[3] > 0) {
			uint32_t samples[4] = {0};
			for (unsigned i = 0; i < 4; i++)
				glReadPixels(v[0]+v[2]*(i&1 ? 3 : 1)/4, v[1]+v[3]*(i&2 ? 3 : 1)/4,
				    1, 1, GL_RGBA, GL_UNSIGNED_BYTE, &samples[i]);
			say("gl-at: [d14g14] quadrants frame=%u draw=%u tex=%u abgr=%08x,%08x,%08x,%08x\n",
			    e->frames+1, e->draws, e->bound[0], samples[0], samples[1], samples[2], samples[3]);
			glReadPixels(v[0]+v[2]/2, v[1]+v[3]/2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, rgb);
			if (video) say("gl-at: [d14g14] video output sid=%u frame=%u draw=%u fb=%d center=%02x%02x%02x%02x\n",
			    video, e->frames+1, e->draws, draw, rgb[0], rgb[1], rgb[2], rgb[3]);
			if (large) say("gl-at: [d14g14] wallpaper frame=%u draw=%u tex=%u dst=%u prog=%u view=%dx%d center=%02x%02x%02x%02x\n",
			    e->frames+1, e->draws, e->bound[0], e->colour, e->program, v[2], v[3], rgb[0], rgb[1], rgb[2], rgb[3]);
		}
	}
	if (!follow) return;
	for (unsigned i = 0; i < 3; i++) {
		struct pixel_probe *p = &pending_blit.pixels[i];
		if (!p->valid) continue;
		uint8_t rgba[4] = {0};
		glReadPixels(p->x, p->y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
		if (!memcmp(rgba, p->before, 4)) continue;
		GLboolean mask[4];
		glGetBooleanv(0x0c23, mask);
		say("gl-at: [d14g15] box frame=%u draw=%u dst=%u fb=%d mask=%d%d%d%d prior=%02x%02x%02x%02x black=%d\n",
		    e->frames+1,e->draws,e->colour,draw,mask[0],mask[1],mask[2],mask[3],
		    p->before[0],p->before[1],p->before[2],p->before[3],
		    !(rgba[0]|rgba[1]|rgba[2]) && rgba[3]==255);
		struct image *im = image_of(e, e->bound[0]);
		if (!rgba[0] && !rgba[1] && !rgba[2] && rgba[3] == 255) {
			GLint viewport[4], skip_pixels = 0, alignment = 0;
			glGetIntegerv(GL_VIEWPORT,viewport);
			glGetIntegerv(0x0d04,&skip_pixels);
			glGetIntegerv(0x0d05,&alignment);
			if (!skip_pixels && p->x >= viewport[0]+2 && p->y >= viewport[1]+2 &&
			    p->x+2 < viewport[0]+viewport[2] && p->y+2 < viewport[1]+viewport[3]) {
				uint32_t grid[30]={0};
				unsigned black=0;
				glReadPixels(p->x-2,p->y-2,5,5,GL_RGBA,GL_UNSIGNED_BYTE,grid);
				for (unsigned y=0;y<5;y++)
					for (unsigned x=0;x<5;x++) black += grid[y*(alignment==8 ? 6 : 5)+x]==0xff000000u;
				say("gl-at: [d14g16] box-grid frame=%u draw=%u xy=%d,%d black=%u/25 tex=%u sid=%u\n",
				    e->frames+1,e->draws,p->x,p->y,black,e->bound[0],im && im->surface ? IOSurfaceGetID(im->surface) : 0);
			}
			if (im && im->sampled_alpha) {
				unsigned black=0;
				for (unsigned j=0;j<256;j++) {
					const uint8_t *v=im->grid[j];
					black += !(v[0]|v[1]|v[2]) && v[3]==255;
				}
				say("gl-at: [d14g16] box-source frame=%u tex=%u size=%dx%d fmt=%x seed=%u alpha=%u opaque=%u black=%u/256\n",
				    e->frames+1,im->texture,im->width,im->height,im->format,im->seed,im->alpha_samples,im->opaque_samples,black);
			}
		}
		say("gl-at: [d14g14] overwrite frame=%u draw=%u dst=%u xy=%d,%d tex=%u sid=%u prog=%u blend=%d clip=%d rgba=%02x%02x%02x%02x\n",
		    e->frames+1, e->draws, e->colour, p->x, p->y, e->bound[0], im && im->surface ? IOSurfaceGetID(im->surface) : 0,
		    e->program, glIsEnabled(GL_BLEND), glIsEnabled(GL_SCISSOR_TEST), rgba[0], rgba[1], rgba[2], rgba[3]);
		pending_blit.follow = 0;
		break;
	}
}

static void
trace_mutation(struct eagl *e, const char *op)
{
	if (pending_blit.context != e || pending_blit.frame != e->frames ||
	    pending_blit.texture != e->colour || !pending_blit.follow) return;
	say("gl-at: [d14g14] mutation frame=%u draw=%u dst=%u op=%s\n", e->frames+1, e->draws, e->colour, op);
	trace_follow(e);
}

static unsigned
triangles_of(GLenum mode, GLsizei count)
{
	return mode == GL_TRIANGLES ? (unsigned)count / 3 : (mode == GL_TRIANGLE_STRIP || mode == GL_TRIANGLE_FAN) &&
	       count > 2 ? (unsigned)count - 2 : 0;
}

/*
 * CoreAnimation's OpenGL ES renderer draws the last of its ninety "functions" (0x59, "cst" in the
 * table its Metal renderer names its shaders by; no textures of its own by that table) with no
 * program at all: glUseProgram(0), and then the draw. On iOS's library that may have meant
 * something; in OpenGL ES it draws nothing, and what goes that way is missing from the picture:
 * the lock screen's wallpaper, and the clock that is that wallpaper seen through its digits.
 * Here such a draw is made with a program of ours, the plainest there could be: CoreAnimation's
 * own vertex arrays (position 0, colour 1, texture coordinates 2, the latter in the texture's
 * pixels), the matrix it gives every program of its own (always from one place of its: that
 * place is read), and the colour times the texture on the first unit. With that the lock screen
 * has its wallpaper and its clock, and the home screen is as it was.
 * Only draws with a texture bound are treated so. CoreAnimation also makes draws with no program
 * and no texture, over the whole of a surface, several a frame: given the colour alone
 * (glplain=2) they paint the screen white, so whatever they are for, it is not that; they are
 * left to draw nothing, as before. What the function is on the Metal side was not found out.
 */
#define GL_VERTEX_SHADER                0x8b31
#define GL_VERTEX_ATTRIB_ARRAY_ENABLED  0x8622

static const char plain_vertex[] =
    "#version 300 es\n"
    "uniform highp mat4 vertex_matrix;\n"
    "in highp vec4 vertex_position;\n"
    "in lowp vec4 vertex_color;\n"
    "in highp vec2 vertex_texcoord0;\n"
    "out lowp vec4 color;\n"
    "out highp vec2 texcoord;\n"
    "void main() {\n"
    "  gl_Position = vertex_matrix * vertex_position;\n"
    "  color = vertex_color;\n"
    "  texcoord = vertex_texcoord0;\n"
    "}\n";
static const char plain_fragment[] =
    "#version 300 es\n"
    "uniform lowp sampler2D texture0;\n"
    "uniform lowp float textured;\n"
    "in lowp vec4 color;\n"
    "in highp vec2 texcoord;\n"
    "out lowp vec4 result;\n"
    "void main() {\n"
    "  result = textured > 0.5 ? color * texture(texture0, texcoord / vec2(textureSize(texture0, 0))) : color;\n"
    "}\n";

/*
 * One kind of them has a second texture, on the second unit: a table, one row of pixels (seen:
 * 256 of two parts, brightness and opacity). What is drawn so is the home indicator, the bar at
 * the bottom of the screen that is light over dark pictures and dark over light ones. It is a
 * filter of CoreAnimation's own, "homeAffordanceBase", which its OpenGL ES renderer has no
 * program for: it binds what is behind the bar and the table, and draws with none; the filter's
 * three numbers (inputAddWhite, inputAmount, inputOverlayOpacity) it hands to no one. What the
 * filter does is CoreAnimation's software renderer's to say, and this is the same arithmetic:
 *   the table's entry for the brightness of what is behind, plus the white added, times the
 *   amount; that over what is behind; and the result laid over itself in "overlay" mode at the
 *   overlay's opacity.
 * The three numbers are the ones with which this gives the software renderer's bar on the
 * phone, 153 of 255 over black and 63 over white: 0.284, 1 and 0.31. (MaterialKit's defaults
 * for its "thin" bar would be 0.373, 0.31 and 0.4, and give neither.)
 */
static const char table_fragment[] =
    "#version 300 es\n"
    "uniform lowp sampler2D texture0;\n"
    "uniform lowp sampler2D table;\n"
    "in lowp vec4 color;\n"
    "in highp vec2 texcoord;\n"
    "out lowp vec4 result;\n"
    "const mediump float white = .284, amount = 1., overlay = .31;\n"
    "void main() {\n"
    "  mediump vec4 behind = texture(texture0, texcoord / vec2(textureSize(texture0, 0)));\n"
    "  mediump vec4 entry = texture(table, vec2(dot(behind.rgb, vec3(.2125, .7154, .0721)), .5));\n"
    "  mediump vec4 bar = clamp(entry + vec4(vec3(white), 1.), 0., 1.) * amount;\n"
    "  mediump vec4 under = behind * (1. - bar.a) + bar;\n"
    "  mediump vec4 over = under * overlay;\n"
    "  mediump vec3 dark = 2. * under.rgb * over.rgb;\n"
    "  mediump vec3 light = over.a * under.a - 2. * (under.a - under.rgb) * (over.a - over.rgb);\n"
    "  mediump vec3 both = mix(dark, light, step(under.a * .5, under.rgb));\n"
    "  mediump float opacity = over.a + under.a * (1. - over.a);\n"
    "  result = vec4(clamp(both + over.rgb * (1. - under.a) + under.rgb * (1. - over.a), 0., opacity), opacity);\n"
    "}\n";

/*
 * Two more are told apart by the "function" itself, which CoreAnimation's context has in a known
 * place while it draws (and which our library in the window server hands over with the context:
 * poplar_gl_function_values() below, called from inject.c). Both take a colour matrix, four
 * columns and what is added, the numbers function_values[] keeps.
 *
 *   "vcm" (45), the filter vibrantColorMatrix: the layer is not drawn, it says how much of the
 *   matrix is applied to what is behind it. The lock screen has two: a gradient over the whole
 *   screen, opaque red at the top and clear at the bottom, under which the wallpaper is toned
 *   down for the clock to be read; and the clock itself, through whose digits the wallpaper
 *   comes out nearly white. Drawn as a picture, the first was a red veil over the wallpaper.
 *   What the filter does is CoreAnimation's software renderer's to say (tex_vibrant_color_matrix:
 *   the matrix over what is there, tex_color_matrix_4x4_bias, and tex_mix by the layer's alpha);
 *   the matrix arithmetic is also in the OpenGL ES renderer's own shaders, colorMatrix4x4Bias.
 *   What is there is read with EXT_shader_framebuffer_fetch.
 *   What comes out is then blended with what is there like any other layer (the software renderer's
 *   scanline() does so after every function, by the context's blending, which is on for these). The
 *   lock screen's matrix makes the brightness the opacity: until Stage 10C.41 blending was turned off
 *   here, the wallpaper was left multiplied by its own brightness, dark at the top, and see-through.
 *
 *   "c4p" (20), the filter colorMatrix told that its input is premultiplied
 *   (inputPremultipliedValues): the matrix over the layer's pixels as they are. The clock's
 *   digits pass through one that keeps nothing but red as alpha ("colorToAlphaMask") before they
 *   are that mask; drawn as they were, they stayed white.
 */
#define FUNCTION_MATRIX_PREMULTIPLIED   20
#define FUNCTION_DOWNSAMPLE_8           28
#define FUNCTION_VARIABLE_DOWNSAMPLE    38
#define FUNCTION_VARIABLE_BLUR          39
#define FUNCTION_VIBRANT_MATRIX         45

static const char vibrant_fragment[] =
    "#version 300 es\n"
    "#extension GL_EXT_shader_framebuffer_fetch : require\n"
    "uniform lowp sampler2D texture0;\n"
    "uniform mediump vec4 colours[5];\n"
    "in lowp vec4 color;\n"
    "in highp vec2 texcoord;\n"
    "layout(location = 0) inout highp vec4 result;\n"
    "void main() {\n"
    "  mediump vec4 layer = color * texture(texture0, texcoord / vec2(textureSize(texture0, 0)));\n"
    "  mediump vec4 behind = result, s = behind;\n"
    "  s.rgb = s.rgb / max(s.a, .005);\n"
    "  s = s.r * colours[0] + s.g * colours[1] + s.b * colours[2] + s.a * colours[3] + colours[4];\n"
    "  s.a = clamp(s.a, 0., 1.);\n"
    "  s.rgb = clamp(s.rgb * s.a, 0., 1.);\n"
    "  result = mix(behind, s, layer.a);\n"
    "}\n";
/*
 * Stage 10C.34: the Adreno 540's library has no EXT_shader_framebuffer_fetch, and every vibrant layer was left out
 * (tab bars, App Library's boxes). What is behind is copied into a texture of ours first, each pixel to its own
 * place, and read from there; the arithmetic is the same.
 */
#define UNDER_UNIT      7
#define UNDER_READS \
    "uniform mediump sampler2D under;\n"
#define UNDER_MATRIX \
    "  mediump vec4 behind = texelFetch(under, ivec2(gl_FragCoord.xy), 0), s = behind;\n" \
    "  s.rgb = s.rgb / max(s.a, .005);\n" \
    "  s = s.r * colours[0] + s.g * colours[1] + s.b * colours[2] + s.a * colours[3] + colours[4];\n" \
    "  s.a = clamp(s.a, 0., 1.);\n" \
    "  s.rgb = clamp(s.rgb * s.a, 0., 1.);\n" \
    "  result = mix(behind, s, layer.a);\n"

static const char vibrant_under_fragment[] =
    "#version 300 es\n"
    "uniform lowp sampler2D texture0;\n"
    UNDER_READS
    "uniform mediump vec4 colours[5];\n"
    "in lowp vec4 color;\n"
    "in highp vec2 texcoord;\n"
    "out mediump vec4 result;\n"
    "void main() {\n"
    "  mediump vec4 layer = color * texture(texture0, texcoord / vec2(textureSize(texture0, 0)));\n"
    UNDER_MATRIX
    "}\n";
static const char masking_fragment[] =
    "#version 300 es\n"
    "uniform lowp sampler2D texture0;\n"
    "uniform mediump vec4 colours[5];\n"
    "in lowp vec4 color;\n"
    "in highp vec2 texcoord;\n"
    "out lowp vec4 result;\n"
    "void main() {\n"
    "  mediump vec4 s = color * texture(texture0, texcoord / vec2(textureSize(texture0, 0)));\n"
    "  result = clamp(s.r * colours[0] + s.g * colours[1] + s.b * colours[2] + s.a * colours[3] + colours[4], 0., 1.);\n"
    "}\n";

/*
 *   "ds8" (28): a picture made eight times smaller in one go, the first step of a blur of what is
 *   behind a layer (capture_backdrop()). Its numbers are four places, one and three pixels of the
 *   picture away each way: with the four of them mirrored in both directions, sixteen samples of
 *   four pixels each, they are the sixty-four pixels that become one. (CoreAnimation's own shaders
 *   for four and for six samples are of that kind; for this one the OpenGL ES renderer has none.)
 *   Drawn as it was given, one sample in the middle, four pixels of the sixty-four made the one:
 *   what is blurred after that shimmers when it moves.
 *   The corners have no colour here: CoreAnimation leaves what was in that memory before. Multiplied by it (until
 *   Stage 10C.65), what is behind the badges of the home screen's editing had another colour each picture.
 */
static const char box_fragment[] =
    "#version 300 es\n"
    "uniform lowp sampler2D texture0;\n"
    "uniform highp vec2 places[4];\n"
    "in highp vec2 texcoord;\n"
    "out lowp vec4 result;\n"
    "void main() {\n"
    "  highp vec2 middle = texcoord / vec2(textureSize(texture0, 0));\n"
    "  highp vec4 sum = vec4(0.);\n"
    "  for (int i = 0; i < 4; i++) {\n"
    "    sum += texture(texture0, middle + places[i]) + texture(texture0, middle - places[i]);\n"
    "    sum += texture(texture0, middle + places[i] * vec2(1., -1.)) + texture(texture0, middle + places[i] * vec2(-1., 1.));\n"
    "  }\n"
    "  result = sum * .0625;\n"
    "}\n";

static void *ca_context;                /* CoreAnimation's GLContext */
static GLfloat function_values[90][20];
static uint8_t function_given[90];

static const GLfloat *
badge_numbers(unsigned function)
{
	return function_values[function];
}

/* From inject.c, at every GLContext::function_uniform(): the numbers a function is given, which no shader of CoreAnimation's takes. */
void
poplar_gl_function_values(void *context, unsigned function, unsigned index, size_t components, size_t count, const float *values)
{
	static uint8_t said[90];

	ca_context = context;
	if (function >= 90 || index != 0 || components * count > 20) {
		return;
	}
	if (function == FUNCTION_VIBRANT_MATRIX && components * count == 20) {
		/* Stage 10C.41: each other matrix once, for the menus' shadow, which seems too dark */
		static float seen[12][20];
		static unsigned seen_count;
		unsigned i = 0;

		while (i < seen_count && memcmp(seen[i], values, sizeof(seen[i])) != 0) {
			i++;
		}
		if (i == seen_count && i < 12) {
			memcpy(seen[seen_count++], values, sizeof(seen[i]));
			say("poplar-gl: [10C.41] vibrant matrix %u, columns r %.3g %.3g %.3g %.3g g %.3g %.3g %.3g %.3g b %.3g %.3g %.3g %.3g "
			    "a %.3g %.3g %.3g %.3g and %.3g %.3g %.3g %.3g\n", i, (double)values[0], (double)values[1], (double)values[2],
			    (double)values[3], (double)values[4], (double)values[5], (double)values[6], (double)values[7], (double)values[8],
			    (double)values[9], (double)values[10], (double)values[11], (double)values[12], (double)values[13],
			    (double)values[14], (double)values[15], (double)values[16], (double)values[17], (double)values[18],
			    (double)values[19]);
		}
	}
	memcpy(function_values[function], values, components * count * sizeof(values[0]));
	function_given[function] = (uint8_t)(components * count);
	if (!said[function]) {
		said[function] = 1;
		say("poplar-gl: CoreAnimation gives its function %u numbers: %zu of %zu, the first %g %g %g %g\n", function, count,
		    components, (double)values[0], (double)values[1], (double)values[2], (double)values[3]);
	}
}

/* boot-arg glplain=0: leave such draws as they are; 2: also those without a texture; 3: the two with a colour matrix drawn plainly too */
static int plain_draws = 1;

/*
 * The blur whose radius varies over the picture (the filter variableBlur with a mask: the strip
 * under the status bar in Search, through which what scrolls up fades into a blur) is made of two
 * functions, "vrd" (38) and "vrb" (39): the first, four times over, is to make of a picture its
 * smaller copies, each from the one before, and the second reads among them by the mask. In the
 * Metal renderer the copies are the levels of one texture. The OpenGL ES renderer has neither
 * shader, and nothing that says which level is drawn into: what it does, four times, is to clear
 * the texture and draw into it with that same texture as the source. What that leaves is the
 * driver's to decide (here now the picture, now nothing: the strip came out black after one
 * route to Search and right after another).
 * Here the levels are textures of our own, each half the size of the one before, one chain of
 * them for each picture blurred so: "vrd", whose one number is the level it reads, makes level
 * L + 1 of level L instead of drawing the picture into itself (vblur_level()), and "vrb" reads
 * the chain by the mask (vblur_draw_begin()). Boot-arg vblur=0 leaves it as it was before: no
 * level made, the picture not drawn from itself nor cleared for it, and "vrb" copying it out
 * plainly -- the strip unblurred. That stand-in had a fault of its own: it showed whatever the
 * picture last held, and once in a few dozen times in Search that was the wallpaper half dimmed
 * as it had been in the middle of Search's coming in, until something drew the strip again.
 *
 * Which function a draw is can be asked of CoreAnimation's context only while it draws (between
 * frames the place it is read from may be gone: the window server died of being asked at a
 * glClear). So every clear of a texture is put off, with the scissor and the colour it was to be
 * made with, until the next draw says what it is: that function, and the clear is dropped with
 * the draw; anything else, and it is made first (as it is before anything else that could tell
 * the difference: another framebuffer, another attachment, a texture deleted or filled, the end
 * of a frame). Only the clears of a texture that was also bound to be read used to be put off,
 * but CoreAnimation clears a surface as it makes it the target (GLESContext::set_surface: the
 * framebuffer, the viewport, the clear), before it binds the textures of the draw that follows:
 * the first of the four clears found the picture of the step before on the first unit, was
 * made, and left the strip black -- now in the first Search of a run, now from the second on,
 * by what had been drawn before.
 */
/*
 * Boot-arg vblur=0: the stand-in. vblur=2, for checking: the strip painted by its mask instead of
 * blurred, red where the radius is whole, blue where there is none, and the mask's pixels in the log.
 */
static int vblur_on = 1;

/*
 * Halving: a pixel of the level made is the average of the sixteen of the level it is made of
 * around it, by weight (four samples, each the GPU's own average of four pixels), which is what
 * makes a chain of such levels look blurred rather than coarse when it is read back enlarged.
 */
static const char vblur_vertex[] =
    "#version 300 es\n"
    "void main() {\n"
    "  vec2 corner = vec2(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0);\n"
    "  gl_Position = vec4(corner, 0.0, 1.0);\n"
    "}\n";
static const char halve_fragment[] =
    "#version 300 es\n"
    "uniform highp sampler2D source;\n"
    "uniform highp vec2 texel;\n"
    "out highp vec4 result;\n"
    "void main() {\n"
    "  highp vec2 at = gl_FragCoord.xy * 2.0 * texel;\n"
    "  result = 0.25 * (texture(source, at + texel * vec2(-1.0, -1.0)) + texture(source, at + texel * vec2(1.0, -1.0)) +\n"
    "      texture(source, at + texel * vec2(-1.0, 1.0)) + texture(source, at + texel * vec2(1.0, 1.0)));\n"
    "}\n";
/*
 * Reading the chain: the mask (its opacity, on the second unit, at CoreAnimation's second texture
 * coordinates) says how much of the radius (the function's first number, in pixels of the
 * picture) is wanted at each pixel; a radius of r is read at level log2(r), between two levels
 * mixed. The mask's coordinates run past its ends (above the strip's top, below its bottom) and
 * the texture repeats: unheld, the last row of the strip read the mask's first, the whole radius,
 * and came out a line blurred darker than what it lay on. They are held to the mask's ends.
 * With the function's second number set (inputNormalizeEdges, it seems), what the blur drew in
 * from outside the picture -- nothing, transparent -- is made up for by dividing by the opacity,
 * as the edges of an ordinary blur are.
 * The colour's opacity is the blurring layer's (Spotlight's strip fades so while the gesture that
 * dismisses Search is under way), and CoreAnimation puts what this draws on the screen as it is,
 * without blending: so the opacity is how much of the blur is shown over the picture itself, not a
 * darkening. Multiplied in, the strip went dark with it -- to a quarter, in four frames, at each
 * start of that gesture -- and stayed dark whenever the gesture ended between two of the window
 * server's renderings of the strip: it reuses the last one until what is behind the strip changes
 * (the dark strip in Search, rc.jobs.strip).
 */
static const char vblur_draw_vertex[] =
    "#version 300 es\n"
    "uniform highp mat4 vertex_matrix;\n"
    "in highp vec4 vertex_position;\n"
    "in lowp vec4 vertex_color;\n"
    "in highp vec2 vertex_texcoord0;\n"
    "in highp vec2 vertex_texcoord1;\n"
    "out lowp vec4 color;\n"
    "out highp vec2 texcoord;\n"
    "out highp vec2 maskcoord;\n"
    "void main() {\n"
    "  gl_Position = vertex_matrix * vertex_position;\n"
    "  color = vertex_color;\n"
    "  texcoord = vertex_texcoord0;\n"
    "  maskcoord = vertex_texcoord1;\n"
    "}\n";
static const char vblur_fragment[] =
    "#version 300 es\n"
    "uniform highp sampler2D level0;\n"
    "uniform highp sampler2D mask;\n"
    "uniform highp sampler2D level1;\n"
    "uniform highp sampler2D level2;\n"
    "uniform highp sampler2D level3;\n"
    "uniform highp sampler2D level4;\n"
    "uniform highp float radius;\n"
    "uniform int levels;\n"
    "uniform highp float normalize_edges;\n"
    "uniform int paint;\n"
    "in lowp vec4 color;\n"
    "in highp vec2 texcoord;\n"
    "in highp vec2 maskcoord;\n"
    "out highp vec4 result;\n"
    "highp vec4 level(int k, highp vec2 at) {\n"
    "  if (k <= 0) return texture(level0, at);\n"
    "  if (k == 1) return texture(level1, at);\n"
    "  if (k == 2) return texture(level2, at);\n"
    "  if (k == 3) return texture(level3, at);\n"
    "  return texture(level4, at);\n"
    "}\n"
    "void main() {\n"
    "  highp vec2 at = texcoord / vec2(textureSize(level0, 0));\n"
    "  highp vec2 mask_size = vec2(textureSize(mask, 0));\n"
    "  highp vec2 m_at = maskcoord.x > 1.5 || maskcoord.y > 1.5 ? maskcoord / mask_size : maskcoord;\n"
    "  m_at = clamp(m_at, 0.5 / mask_size, 1.0 - 0.5 / mask_size);\n"
    "  highp float m = texture(mask, m_at).a;\n"
    "  highp float lod = clamp(log2(max(m * radius, 1.0)), 0.0, float(levels - 1));\n"
    "  int k = int(floor(lod));\n"
    "  highp vec4 c = mix(level(k, at), level(min(k + 1, levels - 1), at), lod - float(k));\n"
    "  if (normalize_edges > 0.5) {\n"
    "    c = c.a > 0.004 ? vec4(c.rgb / c.a, 1.0) : vec4(0.0);\n"
    "    highp vec4 sharp = texture(level0, at);\n"
    "    sharp = sharp.a > 0.004 ? vec4(sharp.rgb / sharp.a, 1.0) : c;\n"
    "    result = vec4(mix(sharp.rgb, c.rgb, color.a), 1.0);\n"
    "  } else {\n"
    "    result = color * c;\n"
    "  }\n"
    "  if (paint != 0) {\n"
    "    highp float t = m;\n"
    "    result = vec4(t, 0.25 * c.g, 1.0 - t, 1.0);\n"
    "  }\n"
    "}\n";

static GLuint
vblur_program(const char *vertex, const char *fragment, const char *what)
{
	GLuint program = glCreateProgram(), shader;
	const GLchar *text;
	GLint good = 0;
	char said[512] = "";

	shader = glCreateShader(GL_VERTEX_SHADER);
	text = vertex;
	glShaderSource(shader, 1, &text, NULL);
	glCompileShader(shader);
	glAttachShader(program, shader);
	shader = glCreateShader(GL_FRAGMENT_SHADER);
	text = fragment;
	glShaderSource(shader, 1, &text, NULL);
	glCompileShader(shader);
	glGetShaderiv(shader, GL_COMPILE_STATUS, &good);
	if (!good) {
		glGetShaderInfoLog(shader, sizeof(said), NULL, said);
	}
	glAttachShader(program, shader);
	glBindAttribLocation(program, 0, "vertex_position");
	glBindAttribLocation(program, 1, "vertex_color");
	glBindAttribLocation(program, 2, "vertex_texcoord0");
	glBindAttribLocation(program, 3, "vertex_texcoord1");
	glLinkProgram(program);
	glGetProgramiv(program, GL_LINK_STATUS, &good);
	say("poplar-gl: a program of ours for the blur whose radius varies (%s): %s %s\n", what, good ? "made" : "NOT MADE", said);
	return good ? program : 0;
}

static struct vblur_chain *
vblur_chain_of(struct eagl *e, GLuint picture, bool make)
{
	struct vblur_chain *oldest = &e->chains[0];

	for (unsigned i = 0; i < VBLUR_CHAINS; i++) {
		if (e->chains[i].picture == picture && picture != 0) {
			return &e->chains[i];
		}
		if (e->chains[i].used < oldest->used) {
			oldest = &e->chains[i];
		}
	}
	if (!make) {
		return NULL;
	}
	/* (the one least lately used gives its textures up; they are made again at the sizes wanted) */
	oldest->picture = picture;
	oldest->made = 0;
	oldest->width = oldest->height = 0;
	return oldest;
}

static void
vblur_forget(struct eagl *e, GLuint picture)
{
	struct vblur_chain *chain = vblur_chain_of(e, picture, false);

	if (chain != NULL) {
		chain->picture = 0;
		chain->made = 0;
	}
}

/*
 * A draw of "vrd" (function 38) that reads level `from`: level from + 1 is made of it, in a
 * texture of ours. Every bit of state touched is put back as CoreAnimation had it.
 */
static void
vblur_level(struct eagl *e, int from)
{
	GLuint picture = e->bound[0];
	struct vblur_chain *chain;
	GLint view[4], box[4], width = 0, height = 0, to = from + 1;
	GLboolean scissored, blended;
	GLuint source;

	if (from < 0 || to >= VBLUR_LEVELS || picture == 0) {
		return;
	}
	if (e->halve == 0) {
		e->halve = vblur_program(vblur_vertex, halve_fragment, "halving");
		if (e->halve != 0) {
			glUseProgram(e->halve);
			glUniform1i(glGetUniformLocation(e->halve, "source"), 0);
			e->halve_texel = glGetUniformLocation(e->halve, "texel");
			glUseProgram(0);
		}
	}
	if (e->halve == 0) {
		return;
	}
	glActiveTexture(GL_TEXTURE0);
	glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &width);
	glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &height);
	chain = vblur_chain_of(e, picture, true);
	chain->used = e->frames + 1;
	if (chain->width != width || chain->height != height) {
		chain->width = width;
		chain->height = height;
		chain->made = 1;
		for (int k = 1; k < VBLUR_LEVELS; k++) {
			chain->level_width[k] = 0;
		}
	}
	if (from == 0) {
		chain->made = 1;                        /* (the picture is new: the levels made of the one before are not of it) */
	}
	if (from >= chain->made) {
		glActiveTexture(GL_TEXTURE0 + e->unit);
		return;                                 /* (the level it is to be made of is not there) */
	}
	if (chain->level_width[to] == 0) {
		GLsizei w = chain->width, h = chain->height;

		for (int k = 0; k < to; k++) {
			w = w / 2 > 1 ? w / 2 : 1;
			h = h / 2 > 1 ? h / 2 : 1;
		}
		if (chain->level[to] == 0) {
			glGenTextures(1, &chain->level[to]);
			glGenFramebuffers(1, &chain->framebuffer[to]);
		}
		glBindTexture(GL_TEXTURE_2D, chain->level[to]);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
		glTexParameteri(GL_TEXTURE_2D, 0x2801, 0x2601);         /* min filter: linear */
		glTexParameteri(GL_TEXTURE_2D, 0x2800, 0x2601);         /* mag filter: linear */
		glTexParameteri(GL_TEXTURE_2D, 0x2802, 0x812f);         /* clamp to edge */
		glTexParameteri(GL_TEXTURE_2D, 0x2803, 0x812f);
		glBindFramebuffer(GL_FRAMEBUFFER, chain->framebuffer[to]);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, chain->level[to], 0);
		chain->level_width[to] = w;
		chain->level_height[to] = h;
	}
	source = from == 0 ? picture : chain->level[from];
	glGetIntegerv(GL_VIEWPORT, view);
	glGetIntegerv(GL_SCISSOR_BOX, box);
	scissored = glIsEnabled(GL_SCISSOR_TEST);
	blended = glIsEnabled(GL_BLEND);
	glBindFramebuffer(GL_FRAMEBUFFER, chain->framebuffer[to]);
	glViewport(0, 0, chain->level_width[to], chain->level_height[to]);
	glDisable(GL_SCISSOR_TEST);
	glDisable(GL_BLEND);
	glUseProgram(e->halve);
	glBindTexture(GL_TEXTURE_2D, source);
	glUniform2f(e->halve_texel, 1.0f / (float)(from == 0 ? chain->width : chain->level_width[from]),
	    1.0f / (float)(from == 0 ? chain->height : chain->level_height[from]));
	glDrawArrays(GL_TRIANGLES, 0, 3);
	chain->made = to + 1;
	/* back as it was */
	glBindTexture(GL_TEXTURE_2D, picture);
	glUseProgram(0);
	(blended ? glEnable : glDisable)(GL_BLEND);
	(scissored ? glEnable : glDisable)(GL_SCISSOR_TEST);
	glScissor(box[0], box[1], box[2], box[3]);
	glViewport(view[0], view[1], view[2], view[3]);
	glBindFramebuffer(GL_FRAMEBUFFER, e->framebuffer);
	glActiveTexture(GL_TEXTURE0 + e->unit);
}

static bool
reads_what_it_writes(struct eagl *e)
{
	return e->program == 0 && e->colour != 0 && e->colour == e->bound[0] && ca_context != NULL &&
	       *(*(uint8_t **)((char *)ca_context + 0x10) + 0x10) == FUNCTION_VARIABLE_DOWNSAMPLE;
}

static void
clear_now(struct eagl *e)
{
	GLint box[4] = { 0, 0, 0, 0 };
	GLfloat colour[4] = { 0, 0, 0, 0 };
	GLboolean boxed, mask[4];

	if (e->unclear == 0) {
		return;
	}
	uint64_t began = now_us();
	boxed = glIsEnabled(GL_SCISSOR_TEST);
	glGetIntegerv(GL_SCISSOR_BOX, box);
	glGetFloatv(GL_COLOR_CLEAR_VALUE, colour);
	glGetBooleanv(0x0c23, mask);
	glColorMask(e->unclear_mask[0], e->unclear_mask[1], e->unclear_mask[2], e->unclear_mask[3]);
	(e->unclear_boxed ? glEnable : glDisable)(GL_SCISSOR_TEST);
	glScissor(e->unclear_box[0], e->unclear_box[1], e->unclear_box[2], e->unclear_box[3]);
	glClearColor(e->unclear_colour[0], e->unclear_colour[1], e->unclear_colour[2], e->unclear_colour[3]);
	if (fresh_pictures && e->unclear == GL_COLOR_BUFFER_BIT && !e->unclear_boxed && e->unclear_mask[0] && e->unclear_mask[1] &&
	    e->unclear_mask[2] && e->unclear_mask[3] && e->framebuffer != 0 && group_of(e, e->colour) != NULL) {
		/*
		 * (Stage 10C.46) CoreAnimation makes one label after the other in the same small texture. What draws with
		 * the label before is not with the GPU yet, and would have to go before this clear. Told that nothing of
		 * the old picture counts, Mesa gives the texture new memory (fd_invalidate_resource()).
		 */
		static const GLenum colour0 = 0x8ce0;   /* GL_COLOR_ATTACHMENT0 */

		glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, &colour0);
		e->renewed++;
	}
	glClear(e->unclear);
	trace_mutation(e, "deferred-clear");
	glColorMask(mask[0], mask[1], mask[2], mask[3]);
	e->unclear = 0;
	(boxed ? glEnable : glDisable)(GL_SCISSOR_TEST);
	glScissor(box[0], box[1], box[2], box[3]);
	glClearColor(colour[0], colour[1], colour[2], colour[3]);
	cost.cleared_us += now_us() - began;
}

/*
 * Stage 10C.47: Mesa loads and stores the tiles the scissor touches, not those the draws do, and CoreAnimation's
 * scissor is mostly all of the picture. Whenever a picture is gone on with (a label, or what is behind a box, was made
 * in between), all nine tiles were read back for a few small draws; App Library had some ten such a picture. So for a
 * draw into a large picture the scissor is what the draw covers, to the next 32 pixels, and put back after it.
 */
#define NARROW_LEAST    (512 * 512)
#define NARROW_STEP     32
struct narrow {
	bool set;
	GLboolean scissored;
	GLint box[4];
};
static unsigned narrowed, covered_over, black_spared;

static struct narrow
narrow_begin(struct eagl *e, GLenum mode, GLenum type, const void *indices, GLint first, GLsizei count)
{
	static const GLfloat identity[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
	const struct placing *p = &e->placings[e->program % PLACINGS];
	const GLfloat *matrix = e->program == 0 ? (e->matrix != NULL ? e->matrix : identity) :
	    p->program == e->program && p->known ? p->matrix : NULL;
	struct narrow n = { false, 0, { 0, 0, 0, 0 } };
	GLint boxes[READ_BOXES][4], view[4] = { 0, 0, 0, 0 }, all[4];
	int found;

	if (!fresh_pictures || matrix == NULL || e->framebuffer == 0) {
		return n;
	}
	glGetIntegerv(GL_VIEWPORT, view);
	if (view[0] < 0 || view[1] < 0 || view[2] <= 0 || view[3] <= 0 || (int64_t)view[2] * view[3] < NARROW_LEAST) {
		return n;
	}
	found = draw_boxes_by(e, matrix, mode, type, indices, first, count, boxes);
	if (found <= 0) {
		return n;
	}
	memcpy(all, boxes[0], sizeof(all));
	for (int i = 1; i < found; i++) {
		for (unsigned axis = 0; axis < 2; axis++) {
			all[axis] = boxes[i][axis] < all[axis] ? boxes[i][axis] : all[axis];
			all[2 + axis] = boxes[i][2 + axis] > all[2 + axis] ? boxes[i][2 + axis] : all[2 + axis];
		}
	}
	n.scissored = glIsEnabled(GL_SCISSOR_TEST);
	glGetIntegerv(GL_SCISSOR_BOX, n.box);
	for (unsigned axis = 0; axis < 2; axis++) {
		GLint from = view[axis], to = view[axis] + view[2 + axis];

		if (n.scissored) {
			from = n.box[axis] > from ? n.box[axis] : from;
			to = n.box[axis] + n.box[2 + axis] < to ? n.box[axis] + n.box[2 + axis] : to;
		}
		all[axis] = all[axis] / NARROW_STEP * NARROW_STEP;
		all[2 + axis] = (all[2 + axis] + NARROW_STEP - 1) / NARROW_STEP * NARROW_STEP;
		all[axis] = all[axis] > from ? all[axis] : from;
		all[2 + axis] = all[2 + axis] < to ? all[2 + axis] : to;
	}
	if (all[0] >= all[2] || all[1] >= all[3] || (int64_t)(all[2] - all[0]) * (all[3] - all[1]) * 8 > (int64_t)view[2] * view[3] * 7) {
		return n;
	}
	glScissor(all[0], all[1], all[2] - all[0], all[3] - all[1]);
	if (!n.scissored) {
		glEnable(GL_SCISSOR_TEST);
	}
	n.set = true;
	narrowed++;
	return n;
}

static void
narrow_end(const struct narrow *n)
{
	if (n->set) {
		glScissor(n->box[0], n->box[1], n->box[2], n->box[3]);
		if (!n->scissored) {
			glDisable(GL_SCISSOR_TEST);
		}
	}
}

/* Does the draw cover all of a picture of this size: two triangles, whose corners are the picture's or outside it? */
static bool
covers_all(const struct eagl *e, const GLfloat *matrix, GLsizei width, GLsizei height, uint8_t colours[4][4])
{
	const uint8_t *points = e->arrays[0].pointer;
	size_t stride = e->arrays[0].stride != 0 ? (size_t)e->arrays[0].stride : (size_t)e->arrays[0].size * sizeof(GLfloat);
	unsigned corner[6];
	GLint view[4] = { 0, 0, 0, 0 }, elements = 0;
	GLsizei count = e->given.count;

	if (points == NULL || e->array_buffer != 0 || e->arrays[0].type != GL_FLOAT || e->arrays[0].size < 2 || e->arrays[0].size > 4 ||
	    !(e->given.mode == GL_TRIANGLES ? count == 6 : (e->given.mode == 5 || e->given.mode == 6) && count == 4)) {
		return false;                   /* (5, 6: a strip, a fan) */
	}
	if (e->given.type != 0) {
		glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &elements);
		if (elements != 0 || e->given.indices == NULL) {
			return false;
		}
	}
	glGetIntegerv(GL_VIEWPORT, view);
	if (view[0] != 0 || view[1] != 0 || view[2] != width || view[3] != height) {
		return false;
	}
	for (GLsizei i = 0; i < count; i++) {
		unsigned vertex = e->given.type == 0 ? (unsigned)(e->given.first + i) :
		    e->given.type == GL_UNSIGNED_SHORT ? ((const uint16_t *)e->given.indices)[i] :
		    e->given.type == GL_UNSIGNED_BYTE ? ((const uint8_t *)e->given.indices)[i] : ((const uint32_t *)e->given.indices)[i];
		GLfloat at[4] = { 0, 0, 0, 1 }, out[4];

		memcpy(at, points + (size_t)vertex * stride, (size_t)e->arrays[0].size * sizeof(GLfloat));
		for (unsigned row = 0; row < 4; row++) {
			out[row] = matrix[row] * at[0] + matrix[4 + row] * at[1] + matrix[8 + row] * at[2] + matrix[12 + row] * at[3];
		}
		if (!(out[3] > .999f && out[3] < 1.001f) || !(out[2] >= -1 && out[2] <= 1)) {
			return false;
		}
		corner[i] = 0;
		for (unsigned axis = 0; axis < 2; axis++) {
			GLfloat edge = 1 - .02f / (GLfloat)view[2 + axis];

			if (out[axis] >= edge) {
				corner[i] |= 1u << axis;
			} else if (!(out[axis] <= -edge)) {
				return false;
			}
		}
		if (e->arrays[1].type == GL_HALF_FLOAT && e->arrays[1].pointer != NULL && e->arrays[1].size == 4) {
			uint16_t halves[4];

			memcpy(halves, (const uint8_t *)e->arrays[1].pointer + (size_t)vertex * (e->arrays[1].stride != 0 ?
			    (size_t)e->arrays[1].stride : 8), sizeof(halves));
			for (unsigned k = 0; k < 4; k++) {
				float value = half_float(halves[k]);

				colours[corner[i]][k] = value >= 1 ? 255 : value > 0 ? (uint8_t)(value * 255) : 0;
			}
		} else {
			bar_colour(e, vertex, colours[corner[i]]);
		}
	}
	if (count == 4) {
		unsigned lone = e->given.mode == 5 ? 0 : 1;     /* (the corner that only the first triangle has) */

		return ((1u << corner[0]) | (1u << corner[1]) | (1u << corner[2]) | (1u << corner[3])) == 15 &&
		       (corner[lone] ^ corner[3]) == 3;
	}
	unsigned one = (1u << corner[0]) | (1u << corner[1]) | (1u << corner[2]), two = (1u << corner[3]) | (1u << corner[4]) | (1u << corner[5]);
	return (one | two) == 15 && (((one & two) == 6 && one != two) || ((one & two) == 9 && one != two));
}

/*
 * Stage 10C.47: a frame begins with all of the display's picture black, and then all of it the wallpaper: only that is
 * to be seen, and nothing of the frame before. The black is put off as a clear is (true: not to be drawn now); a picture
 * drawn over all of it takes away that clear, and Mesa is told that what was there does not have to be read back.
 */
static bool
covering_draw(struct eagl *e)
{
	static const GLenum colour0 = 0x8ce0;   /* GL_COLOR_ATTACHMENT0 */
	const struct placing *p = &e->placings[e->program % PLACINGS];
	unsigned function = ca_context != NULL ? *(*(uint8_t **)((char *)ca_context + 0x10) + 0x10) : 90;
	uint8_t colours[4][4] = { { 1 }, { 1 }, { 1 }, { 1 } };
	static const uint8_t black[4] = { 0, 0, 0, 255 };
	struct image *image;
	GLboolean mask[4] = { 0, 0, 0, 0 };
	GLint box[4] = { 0, 0, 0, 0 };
	bool fresh;

	if (!fresh_pictures || e->colour == 0 || e->framebuffer == 0 || (image = image_of(e, e->colour)) == NULL || !image->target) {
		return false;
	}
	fresh = image->begun != e->frames + 1;
	image->begun = e->frames + 1;
	if ((!fresh && e->unclear == 0) || function > 1 || e->program == 0 || p->program != e->program || !p->known ||
	    e->colour == e->bound[0] || image->shared || image->width * image->height < NARROW_LEAST || glIsEnabled(GL_BLEND) ||
	    (e->unclear & ~(GLbitfield)GL_COLOR_BUFFER_BIT) != 0) {
		return false;
	}
	glGetBooleanv(0x0c23, mask);
	glGetIntegerv(GL_SCISSOR_BOX, box);
	if (!mask[0] || !mask[1] || !mask[2] || !mask[3] || (glIsEnabled(GL_SCISSOR_TEST) && (box[0] > 0 || box[1] > 0 ||
	    box[0] + box[2] < image->width || box[1] + box[3] < image->height)) ||
	    !covers_all(e, p->matrix, image->width, image->height, colours)) {
		return false;
	}
	if (function == 0) {
		for (unsigned i = 0; i < 4; i++) {
			if (memcmp(colours[i], black, sizeof(black)) != 0) {
				return false;
			}
		}
		e->unclear = GL_COLOR_BUFFER_BIT;
		e->unclear_boxed = false;
		for (unsigned i = 0; i < 4; i++) {
			e->unclear_colour[i] = i == 3 ? 1 : 0;
			e->unclear_mask[i] = true;
		}
		black_spared++;
		return true;
	}
	e->unclear = 0;
	glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, &colour0);
	if (++covered_over == 1 || covered_over % 2048 == 0) {
		say("poplar-gl: [10C.47] %u pictures begun with one over all of it, %u fills with black put off, %u draws kept to their "
		    "tiles\n", covered_over, black_spared, narrowed);
	}
	return false;
}

/* One of our programs, made: CoreAnimation's own vertex arrays go in at the places it has them. */
static GLuint
plain_program(const char *fragment, const char *what)
{
	GLuint program = glCreateProgram(), shader;
	const GLchar *text;
	GLint good = 0;

	shader = glCreateShader(GL_VERTEX_SHADER);
	text = plain_vertex;
	glShaderSource(shader, 1, &text, NULL);
	glCompileShader(shader);
	glAttachShader(program, shader);
	shader = glCreateShader(GL_FRAGMENT_SHADER);
	text = fragment;
	glShaderSource(shader, 1, &text, NULL);
	glCompileShader(shader);
	glAttachShader(program, shader);
	glBindAttribLocation(program, 0, "vertex_position");
	glBindAttribLocation(program, 1, "vertex_color");
	glBindAttribLocation(program, 2, "vertex_texcoord0");
	glLinkProgram(program);
	glGetProgramiv(program, GL_LINK_STATUS, &good);
	say("poplar-gl: a program of ours for the draws CoreAnimation makes with none (%s): %s\n", what, good ? "made" : "NOT MADE");
	return program;
}

/*
 * A census (boot-arg glcensus=1) of what CoreAnimation's OpenGL ES renderer has no shader for and
 * meets all the same: every draw it makes with no program, by function, and every time it asks
 * for a function and is told there is none (it then draws the thing another way, or not at
 * all). Written down: each case the first time it is met, with what it is made of -- where on
 * which framebuffer, the textures, the blending, the numbers CoreAnimation has for the function
 * (a filter's inputs) and how the draw is made here; every ten seconds, what there was of each
 * in those seconds (which is what tells the screens of a scenario apart); and with that the
 * count of each since the start.
 */
enum { CENSUS_NOT_DRAWN, CENSUS_PLAIN, CENSUS_TABLE, CENSUS_VIBRANT, CENSUS_MASKING, CENSUS_BOX, CENSUS_LEVEL, CENSUS_VBLUR,
       CENSUS_KINDS };
static const char *const census_kinds[CENSUS_KINDS] = {
	"NOT DRAWN (no program, and no texture, or nothing of ours to draw it with, or it would read what it writes)", "drawn as the picture it is given (colour times texture)",
	"drawn through a table (ours, for the home indicator)", "drawn with our program for a colour matrix over what is behind",
	"drawn with our program for a colour matrix over premultiplied pixels",
	"drawn with our program that makes a picture eight times smaller",
	"made into a level of ours, half the size of the one before (a blur whose radius varies)",
	"drawn with our program that reads the levels by the mask (a blur whose radius varies)",
};
static int census_on;
static struct census {
	unsigned draws[CENSUS_KINDS], lately[CENSUS_KINDS];
	unsigned refused, refused_lately;
	uint8_t said;                   /* a bit for each kind met */
} census[90];
static uint64_t census_told;

static const char *
census_name(unsigned function)
{
	static const char names[] = POPLAR_CA_FUNCTIONS;
	static char name[4];

	memcpy(name, function < 90 ? names + 4 * function : "?  ", 3);
	return name;
}

/* From inject.c: CoreAnimation asked whether the function it is about to use exists, and was told no. */
static uint16_t frame_refused[90], frame_noprog[90][CENSUS_KINDS];     /* (glframes=1) this frame's, by function */

void
poplar_gl_function_refused(unsigned function)
{
	if (frame_lines && function < 90) {
		frame_refused[function]++;
	}
	if (census_on && function < 90) {
		census[function].refused++;
		census[function].refused_lately++;
	}
}

/*
 * Stage 10C.32: App Library's boxes, and perhaps the tabs of Sileo, are draws that are left out. Each sort of them is
 * said once, also without the census: by its function, its size in steps of 16, whether it has a picture, and into what.
 */
/* A new sort of something (Stage 10C.33): one line a second, up to 40 saved, so that what comes late is said too. */
static bool
sort_new(uint64_t sort)
{
	static uint64_t known[1024], since;
	static unsigned count, lines = 40;
	uint64_t now = now_us();

	for (unsigned i = 0; i < count; i++) {
		if (known[i] == sort) {
			return false;
		}
	}
	if (since == 0 || now - since > 1000000) {
		unsigned more = since == 0 ? 0 : (now - since) / 1000000 > 40 ? 40 : (unsigned)((now - since) / 1000000);

		lines = lines + more > 40 ? 40 : lines + more;
		since = now;
	}
	if (count == sizeof(known) / sizeof(known[0]) || lines == 0) {
		return false;
	}
	lines--;
	known[count++] = sort;
	return true;
}

/*
 * Stage 10C.33: the package icons in Sileo are striped. Each sort of picture handed over is said once, with its rows, and
 * how much one row differs from the next against how much one pixel differs from its neighbour: a picture that is
 * striped before we have it has far more of the first (about the same in a good one).
 */
static void
picture_said(const char *how, unsigned id, GLenum internal, GLenum format, GLenum type, GLsizei width, GLsizei height,
    const uint8_t *pixels, size_t row, bool bytes, IOSurfaceRef surface)
{
	uint64_t down = 0, across = 0, sort = 1469598103934665603ull;
	const uint64_t parts[] = { (uint8_t)how[0], internal, format, type, (uint64_t)width, (uint64_t)height, row };

	if (width < 24 || height < 24) {
		return;
	}
	for (unsigned i = 0; i < sizeof(parts) / sizeof(parts[0]); i++) {
		sort = (sort ^ parts[i]) * 1099511628211ull;
	}
	if (!sort_new(sort)) {
		return;
	}
	/* (locked only for the few that are said) */
	bool locked = surface != NULL && bytes && width <= (GLsizei)IOSurfaceGetWidth(surface) &&
	    height <= (GLsizei)IOSurfaceGetHeight(surface) && IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL) == 0;

	if (locked) {
		pixels = IOSurfaceGetBaseAddress(surface);
	}
	if (pixels != NULL && bytes && row >= 4 * (size_t)width) {
		for (GLsizei y = 0; y + 1 < height; y += 1 + height / 64) {
			for (GLsizei x = 0; x + 1 < width; x += 1 + width / 64) {
				const uint8_t *at = pixels + (size_t)y * row + 4 * (size_t)x;

				for (unsigned c = 0; c < 3; c++) {
					across += (uint64_t)abs(at[c] - at[c + 4]);
					down += (uint64_t)abs(at[c] - at[c + row]);
				}
			}
		}
	}
	if (locked) {
		IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
	}
	say("poplar-gl: [10C.33] picture %s %u: %d x %d, %#x %#x %#x, rows of %zu bytes; row to row %llu, pixel to pixel %llu\n", how, id,
	    width, height, (unsigned)internal, (unsigned)format, (unsigned)type, row, (unsigned long long)down,
	    (unsigned long long)across);
}

/* The same for one given from memory. (With a buffer bound, it is an offset and no address.) */
static void
picture_given(const char *how, struct eagl *e, GLint level, GLenum internal, GLenum format, GLenum type, GLsizei width, GLsizei height,
    const void *pixels)
{
	GLint row_length = 0, alignment = 4, buffer = 0;
	bool bytes = type == GL_UNSIGNED_BYTE && (format == GL_RGBA || format == 0x80e1 /* GL_BGRA */);

	if (pixels == NULL || level != 0 || width < 24 || height < 24) {
		return;
	}
	glGetIntegerv(0x88ef /* GL_PIXEL_UNPACK_BUFFER_BINDING */, &buffer);
	glGetIntegerv(GL_UNPACK_ROW_LENGTH, &row_length);
	glGetIntegerv(GL_UNPACK_ALIGNMENT, &alignment);
	picture_said(how, e->unit < 8 ? e->bound[e->unit] : 0, internal, format, type, width, height, buffer == 0 ? pixels : NULL,
	    bytes ? 4 * (size_t)(row_length != 0 ? row_length : width) : (size_t)row_length << 8 | (size_t)alignment, bytes, NULL);
}

static bool
missing_known(struct eagl *e, unsigned function, unsigned kind)
{
	const uint8_t *corners = e->arrays[0].pointer, *colour = e->arrays[1].pointer;
	GLint viewport[4] = { 0, 0, 0, 0 };
	float size[2] = { 0, 0 };
	uint64_t sort;

	if (corners != NULL && e->arrays[0].type == GL_FLOAT && e->arrays[0].size >= 2) {
		float first[2], third[2];

		memcpy(first, corners, sizeof(first));
		memcpy(third, corners + 2 * (size_t)(e->arrays[0].stride ? e->arrays[0].stride : 4 * e->arrays[0].size), sizeof(third));
		size[0] = third[0] > first[0] ? third[0] - first[0] : first[0] - third[0];
		size[1] = third[1] > first[1] ? third[1] - first[1] : first[1] - third[1];
	}
	glGetIntegerv(GL_VIEWPORT, viewport);
	sort = (uint64_t)function | (uint64_t)(e->bound[0] != 0) << 8 | (uint64_t)(e->colour != 0 && e->colour == e->bound[0]) << 9 |
	    ((uint64_t)(size[0] < 4096 ? size[0] : 4096) >> 4) << 16 | ((uint64_t)(size[1] < 4096 ? size[1] : 4096) >> 4) << 28 |
	    (uint64_t)((unsigned)viewport[2] & 0xfffu) << 40 | (uint64_t)((unsigned)viewport[3] & 0xfffu) << 52;
	sort ^= (uint64_t)kind << 10 | (uint64_t)1 << 13;
	if (!sort_new(sort)) {
		return true;
	}
	say("poplar-gl: [10C.33] a draw %s: function %u, picture %u%s, into picture %u, frame %u; colour (%#x, %d) "
	    "%02x %02x %02x %02x\n", kind == CENSUS_NOT_DRAWN ? "is left out" : "without a program", function, e->bound[0], e->colour != 0 && e->colour == e->bound[0] ? " (the one drawn into)" : "",
	    e->colour, e->frames, (unsigned)e->arrays[1].type, (int)e->arrays[1].size, colour != NULL ? colour[0] : 0,
	    colour != NULL ? colour[1] : 0, colour != NULL ? colour[2] : 0, colour != NULL ? colour[3] : 0);
	return false;
}

static void
census_draw(struct eagl *e, unsigned function, unsigned kind)
{
	char textures[200] = "", numbers[200] = "";
	GLint source = 0, destination = 0, viewport[4] = { 0, 0, 0, 0 };
	float low[2] = { 0, 0 }, high[2] = { 0, 0 };
	size_t used = 0;

	if (frame_lines && function < 90) {
		frame_noprog[function][kind]++;
	}
	if (function >= 90) {
		return;
	}
	if (census_on) {
		census[function].draws[kind]++;
		census[function].lately[kind]++;
		if (census[function].said & (1u << kind)) {
			return;
		}
		census[function].said |= (uint8_t)(1u << kind);
	} else if (missing_known(e, function, kind)) {
		return;
	}
	for (unsigned unit = 0; unit < 4; unit++) {
		GLint width = 0, height = 0, format = 0;

		if (e->bound[unit] == 0) {
			continue;
		}
		glActiveTexture(GL_TEXTURE0 + unit);
		glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &width);
		glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &height);
		glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_INTERNAL_FORMAT, &format);
		used += (size_t)snprintf(textures + used, sizeof(textures) - used, " [%u] %d x %d (%#x)", unit, width, height,
		    (unsigned)format);
	}
	glActiveTexture(GL_TEXTURE0 + e->unit);
	for (unsigned i = 0; i < 4 && e->arrays[0].pointer != NULL && e->arrays[0].type == GL_FLOAT && e->arrays[0].size >= 2; i++) {
		float place[2];

		memcpy(place, (const uint8_t *)e->arrays[0].pointer + i * (size_t)(e->arrays[0].stride ? e->arrays[0].stride :
		    4 * e->arrays[0].size), sizeof(place));
		for (unsigned c = 0; c < 2; c++) {
			low[c] = i == 0 || place[c] < low[c] ? place[c] : low[c];
			high[c] = i == 0 || place[c] > high[c] ? place[c] : high[c];
		}
	}
	used = 0;
	for (unsigned i = 0; i < function_given[function] && used < sizeof(numbers) - 16; i++) {
		used += (size_t)snprintf(numbers + used, sizeof(numbers) - used, " %.3g", (double)function_values[function][i]);
	}
	glGetIntegerv(GL_BLEND_SRC_RGB, &source);
	glGetIntegerv(GL_BLEND_DST_RGB, &destination);
	glGetIntegerv(GL_VIEWPORT, viewport);
	say("poplar-gl: census: function %u (\"%s\") with no program, %s: first at %g,%g to %g,%g of framebuffer %u (%d x %d); "
	    "textures%s; blending %s (%#x, %#x); its numbers:%s\n", function, census_name(function), census_kinds[kind], (double)low[0],
	    (double)low[1], (double)high[0], (double)high[1], e->framebuffer, viewport[2], viewport[3], textures[0] ? textures : " none",
	    glIsEnabled(GL_BLEND) ? "on" : "off", (unsigned)source, (unsigned)destination, numbers[0] ? numbers : " none");
}

/* Every ten seconds: what there was since the last time, and in all. */
/*
 * (glframes=1) after a frame's line, when it is not what the frame before had: the functions
 * CoreAnimation was refused in it, its draws with no program by function and kind (census_kinds[]),
 * and what was done with groups that hold a vibrant layer (group_draw_begin()).
 */
static void
frame_functions(struct eagl *e)
{
	static char said[600];
	char text[600] = "";
	size_t used = 0;

	for (unsigned f = 0; f < 90 && used < sizeof(text) - 40; f++) {
		if (frame_refused[f] != 0) {
			used += (size_t)snprintf(text + used, sizeof(text) - used, " refused %u %s x%u;", f, census_name(f), frame_refused[f]);
		}
		for (unsigned k = 0; k < CENSUS_KINDS; k++) {
			if (frame_noprog[f][k] != 0 && used < sizeof(text) - 40) {
				used += (size_t)snprintf(text + used, sizeof(text) - used, " %u %s kind %u x%u;", f, census_name(f), k,
				    frame_noprog[f][k]);
			}
		}
	}
	if (group_covered + group_laid + group_flattened != 0 && used < sizeof(text) - 60) {
		used += (size_t)snprintf(text + used, sizeof(text) - used, " groups: %u covered, %u laid, %u flattened;", group_covered,
		    group_laid, group_flattened);
	}
	group_covered = group_laid = group_flattened = 0;
	if (used != 0 && strcmp(text, said) != 0) {
		say("poplar-gl: f %u functions:%s\n", e->frames, text);
	}
	memcpy(said, text, used + 1);
	bzero(frame_refused, sizeof(frame_refused));
	bzero(frame_noprog, sizeof(frame_noprog));
}

static void
census_report(void)
{
	char lately[900] = "", all[900] = "";
	size_t used_lately = 0, used_all = 0;
	uint64_t now = now_us();

	if (!census_on || now - census_told < 10000000) {
		return;
	}
	census_told = now;
	for (unsigned f = 0; f < 90; f++) {
		struct census *c = &census[f];
		unsigned drawn = 0, drawn_lately = 0;

		for (unsigned k = 0; k < CENSUS_KINDS; k++) {
			drawn += c->draws[k];
			drawn_lately += c->lately[k];
			c->lately[k] = 0;
		}
		if ((drawn_lately != 0 || c->refused_lately != 0) && used_lately < sizeof(lately) - 40) {
			used_lately += (size_t)snprintf(lately + used_lately, sizeof(lately) - used_lately, " %u %s x%u", f, census_name(f),
			    drawn_lately);
			if (c->refused_lately != 0) {
				used_lately += (size_t)snprintf(lately + used_lately, sizeof(lately) - used_lately, " (refused x%u)", c->refused_lately);
			}
		}
		if ((drawn != 0 || c->refused != 0) && used_all < sizeof(all) - 60) {
			used_all += (size_t)snprintf(all + used_all, sizeof(all) - used_all, " %u %s x%u", f, census_name(f), drawn);
			if (c->draws[CENSUS_NOT_DRAWN] != 0) {
				used_all += (size_t)snprintf(all + used_all, sizeof(all) - used_all, " (x%u not drawn)", c->draws[CENSUS_NOT_DRAWN]);
			}
			if (c->refused != 0) {
				used_all += (size_t)snprintf(all + used_all, sizeof(all) - used_all, " (refused x%u)", c->refused);
			}
		}
		c->refused_lately = 0;
	}
	if (lately[0] != 0) {
		say("poplar-gl: census: in the last ten seconds:%s\n", lately);
		say("poplar-gl: census: since the start:%s\n", all);
	}
}

/* A draw of "vrb" (function 39) made with our program over the chain: true if it can be. */
static bool
vblur_draw_begin(struct eagl *e, struct vblur_chain *chain, GLint enabled[4])
{
	static const GLfloat identity[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
	static unsigned told;
	int levels = chain->made < 5 ? chain->made : 5;

	if (e->vblur == 0) {
		e->vblur = vblur_program(vblur_draw_vertex, vblur_fragment, "reading the levels by the mask");
		if (e->vblur == 0) {
			vblur_on = 0;                   /* (better the stand-in than nothing) */
			return false;
		}
		glUseProgram(e->vblur);
		glUniform1i(glGetUniformLocation(e->vblur, "level0"), 0);
		glUniform1i(glGetUniformLocation(e->vblur, "mask"), 1);
		for (int k = 1; k < 5; k++) {
			char name[8] = "levelN";

			name[5] = (char)('0' + k);
			glUniform1i(glGetUniformLocation(e->vblur, name), k + 1);
		}
		e->vblur_matrix = glGetUniformLocation(e->vblur, "vertex_matrix");
		e->vblur_radius = glGetUniformLocation(e->vblur, "radius");
		e->vblur_levels = glGetUniformLocation(e->vblur, "levels");
		e->vblur_normalize = glGetUniformLocation(e->vblur, "normalize_edges");
		e->vblur_paint = glGetUniformLocation(e->vblur, "paint");
	}
	glUseProgram(e->vblur);
	glUniformMatrix4fv(e->vblur_matrix, 1, 0, e->matrix != NULL ? e->matrix : identity);
	glUniform1f(e->vblur_radius, function_values[FUNCTION_VARIABLE_BLUR][0]);
	glUniform1i(e->vblur_levels, levels);
	glUniform1f(e->vblur_normalize, function_values[FUNCTION_VARIABLE_BLUR][1]);
	glUniform1i(e->vblur_paint, vblur_on == 2);
	for (int k = 1; k < 5; k++) {
		glActiveTexture(GL_TEXTURE0 + k + 1);
		glBindTexture(GL_TEXTURE_2D, k < chain->made ? chain->level[k] : e->bound[0]);
	}
	glActiveTexture(GL_TEXTURE0 + e->unit);
	e->vblur_bound = true;
	for (GLuint i = 0; i < 4; i++) {
		glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &enabled[i]);
		if (!enabled[i]) {
			glEnableVertexAttribArray(i);
		}
	}
	if (told++ < 4) {
		const uint8_t *at = e->arrays[3].pointer;
		float first[2] = { 0, 0 };

		if (at != NULL && e->arrays[3].type == GL_FLOAT) {
			memcpy(first, at, sizeof(first));
		}
		say("poplar-gl: a blur whose radius varies, read by its mask: %d levels of texture %u (%d x %d), radius %g, numbers %g %g "
		    "%g; the mask's coordinates at the first corner %g %g\n", levels, chain->picture, chain->width, chain->height,
		    (double)function_values[FUNCTION_VARIABLE_BLUR][0], (double)function_values[FUNCTION_VARIABLE_BLUR][1],
		    (double)function_values[FUNCTION_VARIABLE_BLUR][2], (double)function_values[FUNCTION_VARIABLE_BLUR][3],
		    (double)first[0], (double)first[1]);
	}
	if (vblur_on == 2 && told <= 2) {
		/* the mask itself, for the log: a pixel in every twelve, blue green red opacity */
		uint8_t column[4 * 512];
		GLint height = 0;
		char said[1024];
		size_t used = 0;

		glActiveTexture(GL_TEXTURE0 + 1);
		glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &height);
		glActiveTexture(GL_TEXTURE0 + e->unit);
		if (height > 0 && height <= 512) {
			if (e->reader == 0) {
				glGenFramebuffers(1, &e->reader);
			}
			glBindFramebuffer(GL_FRAMEBUFFER, e->reader);
			glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, e->bound[1], 0);
			glPixelStorei(GL_PACK_ALIGNMENT, 1);
			glReadPixels(0, 0, 1, height, GL_BGRA, GL_UNSIGNED_BYTE, column);
			glPixelStorei(GL_PACK_ALIGNMENT, 4);
			glBindFramebuffer(GL_FRAMEBUFFER, e->framebuffer);
			for (GLint y = 0; y < height && used < sizeof(said) - 32; y += 12) {
				used += (size_t)snprintf(said + used, sizeof(said) - used, " %d:%u,%u,%u,%u", y, column[4 * y], column[4 * y + 1],
				    column[4 * y + 2], column[4 * y + 3]);
			}
			say("poplar-gl: the mask of the blur whose radius varies (texture %u, 1 x %d), from its first row:%s (error %#x)\n",
			    e->bound[1], height, said, glGetError());
		}
	}
	return true;
}

/*
 * A vibrant layer inside a group. While a layer of Control Center fades in (its opacity below 1),
 * CoreAnimation draws it and what is in it into a picture of its own, a group, and lays that over
 * the screen at the layer's opacity; at 1 it draws them straight onto the screen. The round
 * buttons of the connectivity module and the "Not Playing" title are vibrant: function 45 ("vcm",
 * our program for a colour matrix over what is behind, which reads the picture it draws into),
 * and in a group what is behind them is the group's picture, cleared to nothing: the colour matrix
 * of nothing is nothing, and they were missing from the screen until the fade was over, the
 * buttons' discs and the title coming in at once some half a second after the rest.
 *
 * So a vibrant draw into a group that holds nothing yet keeps there what it covers (its layer's
 * opacity times its mask), and the matrix with it; when that group is laid over the screen (or
 * over another picture with something in it), our program puts the matrix over what is there
 * by that coverage times the group's opacity -- which is what the group would have given had it
 * been started from what is behind it, and what the draw at full opacity gives. A group that
 * holds a vibrant layer's coverage and is then drawn into, or read any other way, is first made
 * what it would have been (the colour matrix of nothing, by the coverage). A group laid into
 * another group that holds nothing yet passes its coverage on. Boot-arg glgroup=0: as before.
 */

static const char group_cover_fragment[] =
    "#version 300 es\n"
    "uniform lowp sampler2D texture0;\n"
    "uniform highp vec4 texmat;\n"
    "in lowp vec4 color;\n"
    "in highp vec2 texcoord;\n"
    "out lowp vec4 result;\n"
    "void main() {\n"
    "  result = color * texture(texture0, texcoord * texmat.xy + texmat.zw);\n"
    "}\n";
static const char group_over_fragment[] =
    "#version 300 es\n"
    "#extension GL_EXT_shader_framebuffer_fetch : require\n"
    "uniform lowp sampler2D texture0;\n"
    "uniform highp vec4 texmat;\n"
    "uniform mediump vec4 colours[5];\n"
    "in lowp vec4 color;\n"
    "in highp vec2 texcoord;\n"
    "layout(location = 0) inout highp vec4 result;\n"
    "void main() {\n"
    "  mediump vec4 layer = color * texture(texture0, texcoord * texmat.xy + texmat.zw);\n"
    "  mediump vec4 behind = result, s = behind;\n"
    "  s.rgb = s.rgb / max(s.a, .005);\n"
    "  s = s.r * colours[0] + s.g * colours[1] + s.b * colours[2] + s.a * colours[3] + colours[4];\n"
    "  s.a = clamp(s.a, 0., 1.);\n"
    "  s.rgb = clamp(s.rgb * s.a, 0., 1.);\n"
    "  result = mix(behind, s, layer.a);\n"
    "}\n";
static const char group_over_under_fragment[] =
    "#version 300 es\n"
    "uniform lowp sampler2D texture0;\n"
    UNDER_READS
    "uniform highp vec4 texmat;\n"
    "uniform mediump vec4 colours[5];\n"
    "in lowp vec4 color;\n"
    "in highp vec2 texcoord;\n"
    "out mediump vec4 result;\n"
    "void main() {\n"
    "  mediump vec4 layer = color * texture(texture0, texcoord * texmat.xy + texmat.zw);\n"
    UNDER_MATRIX
    "}\n";
/* (a veil as it is on the screen, each pixel to its own place: see veil_lay()) */
static const char veil_over_fragment[] =
    "#version 300 es\n"
    "uniform mediump sampler2D texture0;\n"
    UNDER_READS
    "uniform mediump vec4 colours[5];\n"
    "out mediump vec4 result;\n"
    "void main() {\n"
    "  mediump vec4 layer = texelFetch(texture0, ivec2(gl_FragCoord.xy), 0);\n"
    UNDER_MATRIX
    "}\n";
/* (what is put under a group, with the matrix over it by the veil: see veil_under()) */
static const char veil_tint_fragment[] =
    "#version 300 es\n"
    "uniform lowp sampler2D texture0;\n"
    "uniform mediump sampler2D under;\n"
    "uniform highp vec4 texmat;\n"
    "uniform mediump vec4 colours[5];\n"
    "in lowp vec4 color;\n"
    "in highp vec2 texcoord;\n"
    "out mediump vec4 result;\n"
    "void main() {\n"
    "  mediump vec4 layer = texelFetch(under, ivec2(gl_FragCoord.xy), 0);\n"
    "  mediump vec4 behind = color * texture(texture0, texcoord * texmat.xy + texmat.zw), s = behind;\n"
    "  s.rgb = s.rgb / max(s.a, .005);\n"
    "  s = s.r * colours[0] + s.g * colours[1] + s.b * colours[2] + s.a * colours[3] + colours[4];\n"
    "  s.a = clamp(s.a, 0., 1.);\n"
    "  s.rgb = clamp(s.rgb * s.a, 0., 1.);\n"
    "  result = mix(behind, s, layer.a);\n"
    "}\n";
static const char veil_put_fragment[] =
    "#version 300 es\n"
    "uniform mediump sampler2D texture0;\n"
    "out mediump vec4 result;\n"
    "void main() {\n"
    "  result = texelFetch(texture0, ivec2(gl_FragCoord.xy), 0);\n"
    "}\n";
/* (blended with what is there by its opacity: see group_flatten()) */
static const char group_flat_under_fragment[] =
    "#version 300 es\n"
    "uniform mediump vec4 flat_colour;\n"
    "out mediump vec4 result;\n"
    "void main() {\n"
    "  result = flat_colour;\n"
    "}\n";
static const char group_flat_fragment[] =
    "#version 300 es\n"
    "#extension GL_EXT_shader_framebuffer_fetch : require\n"
    "uniform mediump vec4 flat_colour;\n"
    "layout(location = 0) inout highp vec4 result;\n"
    "void main() {\n"
    "  result = flat_colour * result.a;\n"
    "}\n";

#ifndef GL_BLEND_SRC_ALPHA
#define GL_BLEND_SRC_ALPHA              0x80cb
#define GL_BLEND_DST_ALPHA              0x80ca
#endif
#define GL_ONE                          1
#ifndef GL_DST_ALPHA
#define GL_DST_ALPHA                    0x0304
#endif
#ifndef GL_ZERO
#define GL_ZERO                         0
#endif
#ifndef GL_ONE_MINUS_DST_ALPHA
#define GL_ONE_MINUS_DST_ALPHA          0x0305
#endif
#define UNDER_ROWS                      64
static unsigned under_made, under_used;         /* copies of what is behind a vibrant layer; draws that read one */
static bool driver_has_fb_fetch(void);
#define GL_ONE_MINUS_SRC_ALPHA          0x0303

static GLfloat
clamp01(GLfloat value)
{
	return value < 0 ? 0 : value > 1 ? 1 : value;
}

/* The state of a texture of CoreAnimation's own (not one that stands for an IOSurface), or NULL. */
static struct group_texture *
group_of(struct eagl *e, GLuint texture)
{
	if (!group_vibrant_on || texture == 0 || texture >= GROUP_TEXTURES || image_of(e, texture) != NULL) {
		return NULL;
	}
	if (e->groups == NULL && (e->groups = calloc(GROUP_TEXTURES, sizeof(*e->groups))) == NULL) {
		return NULL;
	}
	return &e->groups[texture];
}

/* Is what is behind a vibrant layer read from a copy? (Else by the fetch, or, without either, not at all.) */
static bool
under_wanted(const struct eagl *e)
{
	return under_copies && fetch_offered && !driver_has_fb_fetch() && !e->under.failed;
}

/*
 * What is behind the draw that is being made, copied and bound for our program. A copy ends the GPU's pass over the
 * target, so more than the draw needs is taken, the whole width of what may be drawn into and some rows more: the
 * items of a tab bar come one after the other, and one that touches none of those before it needs no new copy.
 */
static bool
under_ready(struct eagl *e, const GLfloat *matrix)
{
	GLint boxes[READ_BOXES][4], view[4] = { 0 }, clip[4] = { 0 }, all[4], want[4], width = 0, height = 0;
	int count = draw_boxes_by(e, matrix, e->given.mode, e->given.type, e->given.indices, e->given.first, e->given.count, boxes);
	bool kept;

	if (e->colour == 0 || e->framebuffer == 0) {
		return false;
	}
	glActiveTexture(GL_TEXTURE0 + UNDER_UNIT);
	glBindTexture(GL_TEXTURE_2D, e->colour);
	glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &width);
	glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &height);
	glGetIntegerv(GL_VIEWPORT, view);
	glGetIntegerv(GL_SCISSOR_BOX, clip);
	const GLint limit[2] = { width, height };
	for (unsigned axis = 0; axis < 2; axis++) {
		all[axis] = view[axis];
		all[2 + axis] = view[axis] + view[2 + axis];
		if (glIsEnabled(GL_SCISSOR_TEST)) {
			all[axis] = clip[axis] > all[axis] ? clip[axis] : all[axis];
			all[2 + axis] = clip[axis] + clip[2 + axis] < all[2 + axis] ? clip[axis] + clip[2 + axis] : all[2 + axis];
		}
		all[axis] = all[axis] > 0 ? all[axis] : 0;
		all[2 + axis] = all[2 + axis] < limit[axis] ? all[2 + axis] : limit[axis];
	}
	if (count < 0) {
		memcpy(boxes[0], all, sizeof(all));
		count = 1;
	}
	kept = e->under.texture != 0 && e->under.of == e->colour && e->under.frame == e->frames &&
	    e->under.draws + 1 == e->draws && e->under.clears == e->clears && e->under.count + count <= READ_BOXES;
	memcpy(want, count > 0 ? boxes[0] : all, sizeof(want));
	for (int i = 0; i < count; i++) {
		for (unsigned axis = 0; axis < 2; axis++) {
			want[axis] = boxes[i][axis] < want[axis] ? boxes[i][axis] : want[axis];
			want[2 + axis] = boxes[i][2 + axis] > want[2 + axis] ? boxes[i][2 + axis] : want[2 + axis];
		}
		for (int k = 0; kept && k < e->under.count; k++) {
			const GLint *was = e->under.drawn[k];

			kept = boxes[i][0] >= was[2] || boxes[i][2] <= was[0] || boxes[i][1] >= was[3] || boxes[i][3] <= was[1];
		}
	}
	for (unsigned axis = 0; axis < 2; axis++) {
		want[axis] = want[axis] > all[axis] ? want[axis] : all[axis];
		want[2 + axis] = want[2 + axis] < all[2 + axis] ? want[2 + axis] : all[2 + axis];
		kept = kept && want[axis] >= e->under.box[axis] && want[2 + axis] <= e->under.box[2 + axis];
	}
	if (e->under.texture == 0) {
		glGenTextures(1, &e->under.texture);
	}
	glBindTexture(GL_TEXTURE_2D, e->under.texture);
	if (!kept) {
		while (glGetError() != 0) {
		}
		if (width > e->under.width || height > e->under.height) {
			e->under.width = width > e->under.width ? width : e->under.width;
			e->under.height = height > e->under.height ? height : e->under.height;
			glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, e->under.width, e->under.height, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		}
		want[0] = all[0];
		want[2] = all[2];
		want[1] = want[1] - UNDER_ROWS > all[1] ? want[1] - UNDER_ROWS : all[1];
		want[3] = want[3] + UNDER_ROWS < all[3] ? want[3] + UNDER_ROWS : all[3];
		if (want[0] < want[2] && want[1] < want[3]) {
			glCopyTexSubImage2D(GL_TEXTURE_2D, 0, want[0], want[1], want[0], want[1], want[2] - want[0], want[3] - want[1]);
		}
		GLenum error = glGetError();
		if (error != 0) {
			say("poplar-gl: [10C.34] what is behind texture %u (%d x %d) cannot be copied: error %#x; vibrant layers are left out\n",
			    e->colour, width, height, error);
			e->under.failed = true;
			glBindTexture(GL_TEXTURE_2D, e->bound[UNDER_UNIT]);
			glActiveTexture(GL_TEXTURE0 + e->unit);
			return false;
		}
		memcpy(e->under.box, want, sizeof(want));
		e->under.count = 0;
		under_made++;
	}
	under_used++;
	for (int i = 0; i < count; i++) {
		memcpy(e->under.drawn[e->under.count++], boxes[i], sizeof(boxes[i]));
	}
	e->under.of = e->colour;
	e->under.frame = e->frames;
	e->under.draws = e->draws;
	e->under.clears = e->clears;
	e->under.bound = true;
	glActiveTexture(GL_TEXTURE0 + e->unit);
	if (under_used <= 8 || (under_used & (under_used - 1)) == 0) {
		say("poplar-gl: [10C.34] vibrant draw %u: function %u into picture %u, box %d,%d to %d,%d of %d x %d; %u copies so far\n",
		    under_used, ca_context != NULL ? *(*(uint8_t **)((char *)ca_context + 0x10) + 0x10) : 90u, e->colour,
		    count > 0 ? boxes[0][0] : 0, count > 0 ? boxes[0][1] : 0, count > 0 ? boxes[0][2] : 0,
		    count > 0 ? boxes[0][3] : 0, width, height, under_made);
	}
	return true;
}

/* After such a draw: the unit as CoreAnimation had it. */
static void
under_done(struct eagl *e)
{
	if (e->under.bound) {
		glActiveTexture(GL_TEXTURE0 + UNDER_UNIT);
		glBindTexture(GL_TEXTURE_2D, e->bound[UNDER_UNIT]);
		glActiveTexture(GL_TEXTURE0 + e->unit);
		e->under.bound = false;
	}
}

/* The program in use reads the copy from its unit. */
static void
under_unit(GLuint program)
{
	glUseProgram(program);
	glUniform1i(glGetUniformLocation(program, "under"), UNDER_UNIT);
}

/* Our programs for it, made the first time. */
static bool
group_programs(struct eagl *e)
{
	GLint good = 0, good2 = 0, good3 = 0;

	if (e->group_cover != 0 || e->group_failed) {
		return !e->group_failed;
	}
	e->group_cover = plain_program(group_cover_fragment, "a vibrant layer's coverage, in a group");
	bool copies = under_wanted(e);
	e->group_over = plain_program(copies ? group_over_under_fragment : group_over_fragment,
	    "a group's vibrant layer over what is behind it");
	e->group_flat = plain_program(copies ? group_flat_under_fragment : group_flat_fragment,
	    "a group's vibrant layer as it would have been");
	glGetProgramiv(e->group_cover, GL_LINK_STATUS, &good);
	glGetProgramiv(e->group_over, GL_LINK_STATUS, &good2);
	glGetProgramiv(e->group_flat, GL_LINK_STATUS, &good3);
	e->group_failed = !good || !good2 || !good3;
	e->group_cover_matrix = glGetUniformLocation(e->group_cover, "vertex_matrix");
	e->group_cover_texmat = glGetUniformLocation(e->group_cover, "texmat");
	e->group_over_matrix = glGetUniformLocation(e->group_over, "vertex_matrix");
	e->group_over_texmat = glGetUniformLocation(e->group_over, "texmat");
	e->group_over_colours = glGetUniformLocation(e->group_over, "colours");
	e->group_flat_matrix = glGetUniformLocation(e->group_flat, "vertex_matrix");
	e->group_flat_colour = glGetUniformLocation(e->group_flat, "flat_colour");
	if (copies && !e->group_failed) {
		under_unit(e->group_over);
		glUseProgram(e->program);
	}
	return !e->group_failed;
}

/*
 * A group that holds a vibrant layer's coverage made what CoreAnimation drew into it: the colour
 * matrix of nothing (its numbers added, opacity and all), by the coverage. Drawn through a
 * framebuffer of ours, all that was cleared for it; everything of CoreAnimation's put back after.
 */
static void
group_flatten(struct eagl *e, GLuint texture, struct group_texture *g)
{
	static const GLfloat identity[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
	static const GLfloat corners[8] = { -1, -1, 1, -1, -1, 1, 1, 1 };
	GLint view[4], box[4], width = 0, height = 0, enabled[3];
	GLboolean scissored, blending;
	GLfloat flat[4], alpha = clamp01(g->colours[19]);

	g->state = GROUP_NONE;
	group_flattened++;
	flat[3] = alpha;
	for (int i = 0; i < 3; i++) {
		flat[i] = clamp01(g->colours[16 + i] * alpha);
	}
	glGetIntegerv(GL_VIEWPORT, view);
	glGetIntegerv(GL_SCISSOR_BOX, box);
	scissored = glIsEnabled(GL_SCISSOR_TEST);
	blending = glIsEnabled(GL_BLEND);
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, texture);
	glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &width);
	glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &height);
	glBindTexture(GL_TEXTURE_2D, e->bound[0]);
	glActiveTexture(GL_TEXTURE0 + e->unit);
	if (e->reader == 0) {
		glGenFramebuffers(1, &e->reader);
	}
	glBindFramebuffer(GL_FRAMEBUFFER, e->reader);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
	glViewport(0, 0, width, height);
	(g->boxed ? glEnable : glDisable)(GL_SCISSOR_TEST);     /* (Stage 10C.44: all of it was cleared, the other part's icons too) */
	glScissor(g->box[0], g->box[1], g->box[2], g->box[3]);
	if (flat[3] == 0) {
		GLfloat colour[4];

		/* (nothing by any coverage is nothing: the numbers add no opacity, as they do not in Control Center) */
		glGetFloatv(GL_COLOR_CLEAR_VALUE, colour);
		glClearColor(0, 0, 0, 0);
		glClear(GL_COLOR_BUFFER_BIT);
		glClearColor(colour[0], colour[1], colour[2], colour[3]);
	} else if (group_programs(e)) {
		GLint func[4] = { 0 };
		bool copies = !driver_has_fb_fetch();

		glGetIntegerv(GL_BLEND_SRC_RGB, &func[0]);
		glGetIntegerv(GL_BLEND_DST_RGB, &func[1]);
		glGetIntegerv(GL_BLEND_SRC_ALPHA, &func[2]);
		glGetIntegerv(GL_BLEND_DST_ALPHA, &func[3]);
		if (copies) {
			glEnable(GL_BLEND);
			glBlendFunc(GL_DST_ALPHA, GL_ZERO);
		} else {
			glDisable(GL_BLEND);
		}
		glUseProgram(e->group_flat);
		glUniformMatrix4fv(e->group_flat_matrix, 1, 0, identity);
		glUniform4fv(e->group_flat_colour, 1, flat);
		for (GLuint i = 0; i < 3; i++) {
			glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &enabled[i]);
		}
		glDisableVertexAttribArray(1);
		glDisableVertexAttribArray(2);
		glEnableVertexAttribArray(0);
		glVertexAttribPointer(0, 2, GL_FLOAT, 0, 0, corners);
		glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
		glVertexAttribPointer(0, e->arrays[0].size, e->arrays[0].type, 0, e->arrays[0].stride, e->arrays[0].pointer);
		for (GLuint i = 0; i < 3; i++) {
			(enabled[i] ? glEnableVertexAttribArray : glDisableVertexAttribArray)(i);
		}
		glUseProgram(e->program);
		(blending ? glEnable : glDisable)(GL_BLEND);
		glBlendFuncSeparate((GLenum)func[0], (GLenum)func[1], (GLenum)func[2], (GLenum)func[3]);
	}
	glBindFramebuffer(GL_FRAMEBUFFER, e->framebuffer);
	glViewport(view[0], view[1], view[2], view[3]);
	glScissor(box[0], box[1], box[2], box[3]);
	(scissored ? glEnable : glDisable)(GL_SCISSOR_TEST);
}

static void veil_forget(struct eagl *e, GLuint group);

/* A texture's contents are made anew (an upload, a copy into it): whatever it held is gone. */
static void
group_forget(struct eagl *e, GLuint texture)
{
	struct group_texture *g = e->groups != NULL && texture < GROUP_TEXTURES ? &e->groups[texture] : NULL;

	if (g != NULL) {
		g->state = GROUP_NONE;
		g->nothing = false;
		veil_forget(e, texture);
	}
}

/* A texture is about to be read other than by a draw that lays a group over a picture: it is made what it would have been. */
static void
group_read(struct eagl *e, GLuint texture)
{
	struct group_texture *g = e->groups != NULL && texture != 0 && texture < GROUP_TEXTURES ? &e->groups[texture] : NULL;

	if (g != NULL && g->state == GROUP_VIBRANT) {
		group_flatten(e, texture, g);
	}
}

/* CoreAnimation's own uniform of its program in use, by name (a matrix of 16 numbers, or a vector of 4); false if it has none. */
static bool
group_uniform(struct eagl *e, const char *name, GLfloat *values)
{
	GLint location = glGetUniformLocation(e->program, name);

	if (location < 0) {
		return false;
	}
	glGetUniformfv(e->program, location, values);
	return true;
}

static bool
driver_has_fb_fetch(void)
{
	static int checked;
	const char *ext;

	if (checked != 0) {
		return checked > 0;
	}
	ext = (const char *)glGetString(GL_EXTENSIONS);
	if (ext == NULL) {
		return false;
	}
	for (const char *w = ext; *w != 0;) {
		size_t len = strcspn(w, " ");

		if (len == 31 && memcmp(w, "GL_EXT_shader_framebuffer_fetch", 31) == 0) {
			checked = 1;
			return true;
		}
		w += len + (w[len] == ' ');
	}
	checked = -1;
	return false;
}

/*
 * Stage 10C.44: a vibrant layer in a group with more in it. App Library's boxes are vibrant; as soon as its list is
 * scrolled, iOS shows gradient layers that fade the list out under the search field, and the list is a group: boxes,
 * icons, labels, then the gradient that takes away. The matrix of nothing is nothing, and the boxes were gone.
 *
 * What such a layer covers is kept beside the group, in a texture of ours for each matrix (a veil), and what takes away
 * from the group takes away from that too. When the group is laid over a picture, CoreAnimation's own program draws the
 * veil the same way, mask and all, into another texture; by that the matrix is put over what is there, and then
 * the group is laid. The layer is drawn into the group as well: with B = g + (1 - a) S behind it, the matrix of B is that
 * of g in the group plus (1 - a) times that of S, so both together are what the layer does without a group.
 */
static struct veil *
veil_for(struct eagl *e, GLuint group, const GLfloat *colours, bool make)
{
	struct veil *found = NULL;
	GLfloat clear[4];
	GLboolean scissored;
	GLint width = 0, height = 0;

	for (unsigned i = 0; i < VEILS; i++) {
		struct veil *v = &e->veils[i];

		if (v->of == group && memcmp(v->colours, colours, sizeof(v->colours)) == 0) {
			v->used = e->frames;
			return v;
		}
	}
	if (!make) {
		return NULL;
	}
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, group);
	glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &width);
	glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &height);
	for (unsigned i = 0; i < VEILS; i++) {
		struct veil *v = &e->veils[i];

		/* (one whose group was not cleared again since the frame before is of a group that is no more) */
		if ((v->of == 0 || v->used + 1 < e->frames) && (found == NULL || (v->width == width && v->height == height))) {
			found = v;
		}
	}
	if (found != NULL && width > 0 && height > 0) {
		if (found->texture == 0) {
			glGenTextures(1, &found->texture);
			glGenFramebuffers(1, &found->framebuffer);
		}
		glBindTexture(GL_TEXTURE_2D, found->texture);
		if (found->width != width || found->height != height) {
			glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, 0x812f /* GL_CLAMP_TO_EDGE */);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, 0x812f);
			found->width = width;
			found->height = height;
		}
		glBindFramebuffer(GL_FRAMEBUFFER, found->framebuffer);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, found->texture, 0);
		scissored = glIsEnabled(GL_SCISSOR_TEST);
		glDisable(GL_SCISSOR_TEST);
		glGetFloatv(GL_COLOR_CLEAR_VALUE, clear);
		glClearColor(0, 0, 0, 0);
		glClear(GL_COLOR_BUFFER_BIT);
		glClearColor(clear[0], clear[1], clear[2], clear[3]);
		(scissored ? glEnable : glDisable)(GL_SCISSOR_TEST);
		glBindFramebuffer(GL_FRAMEBUFFER, e->framebuffer);
		found->of = group;
		found->used = e->frames;
		memcpy(found->colours, colours, sizeof(found->colours));
	}
	glBindTexture(GL_TEXTURE_2D, e->bound[0]);
	glActiveTexture(GL_TEXTURE0 + e->unit);
	return width > 0 && height > 0 ? found : NULL;
}

static bool
veiled(const struct eagl *e, GLuint group)
{
	for (unsigned i = 0; i < VEILS && group != 0; i++) {
		if (e->veils[i].of == group) {
			return true;
		}
	}
	return false;
}

static void
veil_forget(struct eagl *e, GLuint group)
{
	for (unsigned i = 0; i < VEILS; i++) {
		if (e->veils[i].of == group) {
			e->veils[i].of = 0;
		}
	}
}

/* The group that is drawn into is cleared, or the part of it that may be drawn into. */
static void
veil_clear(struct eagl *e)
{
	GLfloat clear[4];

	if (!glIsEnabled(GL_SCISSOR_TEST)) {
		veil_forget(e, e->colour);
		return;
	}
	if (!veiled(e, e->colour)) {
		return;
	}
	glGetFloatv(GL_COLOR_CLEAR_VALUE, clear);
	glClearColor(0, 0, 0, 0);
	for (unsigned i = 0; i < VEILS; i++) {
		if (e->veils[i].of == e->colour) {
			glBindFramebuffer(GL_FRAMEBUFFER, e->veils[i].framebuffer);
			glClear(GL_COLOR_BUFFER_BIT);
		}
	}
	glClearColor(clear[0], clear[1], clear[2], clear[3]);
	glBindFramebuffer(GL_FRAMEBUFFER, e->framebuffer);
}

/* The draw that is being made, once more. */
static void
given_draw(struct eagl *e)
{
	struct narrow n = narrow_begin(e, e->given.mode, e->given.type, e->given.indices, e->given.first, e->given.count);

	if (e->given.type == 0) {
		glDrawArrays(e->given.mode, e->given.first, e->given.count);
	} else {
		glDrawElements(e->given.mode, e->given.count, e->given.type, e->given.indices);
	}
	narrow_end(&n);
}

struct veil_state {
	GLboolean blend;
	GLint func[4], enabled[3];
	GLfloat clear[4];
};

static void
veil_enter(struct veil_state *s)
{
	s->blend = glIsEnabled(GL_BLEND);
	glGetIntegerv(GL_BLEND_SRC_RGB, &s->func[0]);
	glGetIntegerv(GL_BLEND_DST_RGB, &s->func[1]);
	glGetIntegerv(GL_BLEND_SRC_ALPHA, &s->func[2]);
	glGetIntegerv(GL_BLEND_DST_ALPHA, &s->func[3]);
	glGetFloatv(GL_COLOR_CLEAR_VALUE, s->clear);
}

/* Our programs take all three arrays; CoreAnimation's are given what it gave them. */
static void
veil_arrays(struct veil_state *s, bool ours)
{
	for (GLuint i = 0; i < 3; i++) {
		if (ours) {
			glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &s->enabled[i]);
			glEnableVertexAttribArray(i);
		} else if (!s->enabled[i]) {
			glDisableVertexAttribArray(i);
		}
	}
}

static void
veil_leave(struct eagl *e, const struct veil_state *s)
{
	glClearColor(s->clear[0], s->clear[1], s->clear[2], s->clear[3]);
	glBlendFuncSeparate((GLenum)s->func[0], (GLenum)s->func[1], (GLenum)s->func[2], (GLenum)s->func[3]);
	(s->blend ? glEnable : glDisable)(GL_BLEND);
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, e->bound[0]);
	glActiveTexture(GL_TEXTURE0 + e->unit);
	glBindFramebuffer(GL_FRAMEBUFFER, e->framebuffer);
	glUseProgram(e->program);
}

static bool
veil_put_ready(struct eagl *e)
{
	GLint good = 0;

	if (e->veil_put == 0) {
		e->veil_put = plain_program(veil_put_fragment, "a veil, or what is put under a group with boxes, as it is");
		e->veil_put_matrix = glGetUniformLocation(e->veil_put, "vertex_matrix");
	}
	glGetProgramiv(e->veil_put, GL_LINK_STATUS, &good);
	return good != 0;
}

/* More is about to be drawn into a group that holds a vibrant layer's coverage: that goes to a veil. */
static void
veil_keep(struct eagl *e, const struct group_texture *into)
{
	GLint view[4] = { 0 }, clip[4] = { 0 }, box[4];
	struct veil *v;

	if (!into->nothing || !under_wanted(e) || (v = veil_for(e, e->colour, into->colours, true)) == NULL) {
		return;
	}
	glGetIntegerv(GL_VIEWPORT, view);
	glGetIntegerv(GL_SCISSOR_BOX, clip);
	const GLint limit[2] = { v->width, v->height };
	for (unsigned axis = 0; axis < 2; axis++) {
		GLint low = view[axis], high = view[axis] + view[2 + axis];

		if (glIsEnabled(GL_SCISSOR_TEST)) {
			low = clip[axis] > low ? clip[axis] : low;
			high = clip[axis] + clip[2 + axis] < high ? clip[axis] + clip[2 + axis] : high;
		}
		box[axis] = low > 0 ? low : 0;
		box[2 + axis] = (high < limit[axis] ? high : limit[axis]) - box[axis];
	}
	if (box[2] > 0 && box[3] > 0 && fresh_pictures && veil_put_ready(e)) {
		/* (Stage 10C.47) drawn, not copied: that, the veil's clear and the boxes that follow are one pass */
		static const GLfloat identity[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
		static const GLfloat corners[8] = { -1, -1, 1, -1, -1, 1, 1, 1 };
		GLboolean scissored = glIsEnabled(GL_SCISSOR_TEST);
		struct veil_state s;
		GLint enabled[3];

		veil_enter(&s);
		glBindFramebuffer(GL_FRAMEBUFFER, v->framebuffer);
		glActiveTexture(GL_TEXTURE0);
		glBindTexture(GL_TEXTURE_2D, e->colour);
		glUseProgram(e->veil_put);
		glUniformMatrix4fv(e->veil_put_matrix, 1, 0, identity);
		glDisable(GL_BLEND);
		glEnable(GL_SCISSOR_TEST);
		glScissor(box[0], box[1], box[2], box[3]);
		for (GLuint i = 0; i < 3; i++) {
			glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &enabled[i]);
		}
		glDisableVertexAttribArray(1);
		glDisableVertexAttribArray(2);
		glEnableVertexAttribArray(0);
		glVertexAttribPointer(0, 2, GL_FLOAT, 0, 0, corners);
		glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
		glVertexAttribPointer(0, e->arrays[0].size, e->arrays[0].type, 0, e->arrays[0].stride, e->arrays[0].pointer);
		for (GLuint i = 0; i < 3; i++) {
			(enabled[i] ? glEnableVertexAttribArray : glDisableVertexAttribArray)(i);
		}
		glScissor(clip[0], clip[1], clip[2], clip[3]);
		(scissored ? glEnable : glDisable)(GL_SCISSOR_TEST);
		veil_leave(e, &s);
	} else if (box[2] > 0 && box[3] > 0) {
		glActiveTexture(GL_TEXTURE0);
		glBindTexture(GL_TEXTURE_2D, v->texture);
		glCopyTexSubImage2D(GL_TEXTURE_2D, 0, box[0], box[1], box[0], box[1], box[2], box[3]);
		glBindTexture(GL_TEXTURE_2D, e->bound[0]);
		glActiveTexture(GL_TEXTURE0 + e->unit);
	}
}

/* A vibrant layer is about to be drawn into a group that holds something else. */
static void
veil_cover(struct eagl *e, const GLfloat *colours)
{
	static const GLfloat identity[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
	struct veil_state s;
	GLint width = 1, height = 1;
	struct veil *v = veil_for(e, e->colour, colours, true);

	if (v == NULL || !group_programs(e)) {
		return;
	}
	veil_enter(&s);
	glActiveTexture(GL_TEXTURE0);
	glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &width);
	glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &height);
	glBindFramebuffer(GL_FRAMEBUFFER, v->framebuffer);
	glUseProgram(e->group_cover);
	glUniformMatrix4fv(e->group_cover_matrix, 1, 0, e->matrix != NULL ? e->matrix : identity);
	glUniform4f(e->group_cover_texmat, 1.f / (GLfloat)(width > 0 ? width : 1), 1.f / (GLfloat)(height > 0 ? height : 1), 0, 0);
	glEnable(GL_BLEND);
	glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
	veil_arrays(&s, true);
	given_draw(e);
	veil_arrays(&s, false);
	veil_leave(e, &s);
	veil_covered++;
}

/* After a draw, everything still set for it: did it only take away from the group? */
static void
veil_take(struct eagl *e)
{
	GLint source = GL_ONE;

	if (!veiled(e, e->colour) || !glIsEnabled(GL_BLEND)) {
		return;
	}
	glGetIntegerv(GL_BLEND_SRC_RGB, &source);
	if (source != GL_ZERO) {
		return;
	}
	for (unsigned i = 0; i < VEILS; i++) {
		if (e->veils[i].of == e->colour) {
			glBindFramebuffer(GL_FRAMEBUFFER, e->veils[i].framebuffer);
			given_draw(e);
		}
	}
	glBindFramebuffer(GL_FRAMEBUFFER, e->framebuffer);
	veil_taken++;
}

/* That texture with nothing in it, where the draw that is being made will be; what else was in it is not needed. */
static void
veil_screen_empty(struct eagl *e)
{
	static const GLenum colour0 = 0x8ce0;   /* GL_COLOR_ATTACHMENT0 */
	struct narrow n;

	if (fresh_pictures) {
		glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, &colour0);
	}
	n = narrow_begin(e, e->given.mode, e->given.type, e->given.indices, e->given.first, e->given.count);
	glClearColor(0, 0, 0, 0);
	glClear(GL_COLOR_BUFFER_BIT);
	narrow_end(&n);
}

/* The program that puts a matrix over what is there by the veil as it is on the screen, and that texture. */
static bool
veil_ready(struct eagl *e, GLint width, GLint height)
{
	GLint good = 0;

	if (e->veil_over == 0) {
		e->veil_over = plain_program(veil_over_fragment, "a group's boxes over what is behind it");
		glGetProgramiv(e->veil_over, GL_LINK_STATUS, &good);
		e->veil_failed = !good;
		e->veil_over_matrix = glGetUniformLocation(e->veil_over, "vertex_matrix");
		e->veil_over_colours = glGetUniformLocation(e->veil_over, "colours");
		if (good) {
			under_unit(e->veil_over);
			glUseProgram(e->program);
		}
	}
	if (e->veil_failed || width <= 0 || height <= 0) {
		return false;
	}
	if (e->veil_screen.texture == 0) {
		glGenTextures(1, &e->veil_screen.texture);
		glGenFramebuffers(1, &e->veil_screen.framebuffer);
	}
	if (width > e->veil_screen.width || height > e->veil_screen.height) {
		e->veil_screen.width = width > e->veil_screen.width ? width : e->veil_screen.width;
		e->veil_screen.height = height > e->veil_screen.height ? height : e->veil_screen.height;
		glActiveTexture(GL_TEXTURE0);
		glBindTexture(GL_TEXTURE_2D, e->veil_screen.texture);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, e->veil_screen.width, e->veil_screen.height, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glBindFramebuffer(GL_FRAMEBUFFER, e->veil_screen.framebuffer);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, e->veil_screen.texture, 0);
		glBindFramebuffer(GL_FRAMEBUFFER, e->framebuffer);
		glBindTexture(GL_TEXTURE_2D, e->bound[0]);
		glActiveTexture(GL_TEXTURE0 + e->unit);
	}
	return true;
}

static bool
veil_tint_ready(struct eagl *e)
{
	static bool failed;
	GLint good = 0;

	if (e->veil_tint == 0 && !failed) {
		e->veil_tint = plain_program(veil_tint_fragment, "what is put under a group with boxes, tinted");
		glGetProgramiv(e->veil_tint, GL_LINK_STATUS, &good);
		failed = !good;
		e->veil_tint_matrix = glGetUniformLocation(e->veil_tint, "vertex_matrix");
		e->veil_tint_texmat = glGetUniformLocation(e->veil_tint, "texmat");
		e->veil_tint_colours = glGetUniformLocation(e->veil_tint, "colours");
		if (good) {
			under_unit(e->veil_tint);
			glUseProgram(e->program);
		}
	}
	return !failed;
}

/*
 * Something is about to be put under what is in a group with veils ("destOver"): App Library's fade ends so, with the
 * background behind the search field, which leaves nothing see-through there for the matrix to be put over later. So it is
 * drawn into the texture above first, the matrix put over it there by the veil, and that goes under the group.
 * CoreAnimation's own draw comes after it and finds nothing left to fill where this one was opaque.
 */
static void
veil_under(struct eagl *e, unsigned function)
{
	static bool said;
	struct veil *only = NULL;
	unsigned veils = 0;
	struct veil_state s;
	GLfloat matrix[16];
	GLuint group = e->colour, framebuffer = e->framebuffer;
	GLint width = 0, height = 0;

	if (e->program == 0 || !under_wanted(e) || !glIsEnabled(GL_BLEND)) {
		return;
	}
	veil_enter(&s);
	if (s.func[0] != GL_ONE_MINUS_DST_ALPHA || s.func[1] != GL_ONE || !group_uniform(e, "vertex_matrix", matrix)) {
		return;
	}
	for (unsigned i = 0; i < VEILS; i++) {
		if (e->veils[i].of == group) {
			width = e->veils[i].width;
			height = e->veils[i].height;
			only = &e->veils[i];
			veils++;
		}
	}
	if (!said) {
		said = true;
		say("poplar-gl: [10C.45] what goes under group %u with boxes (function %u, %u veils) is tinted by them first\n", group,
		    function, veils);
	}
	if (veils == 1 && (function == 1 || function == 3) && e->bound[0] != 0 && veil_tint_ready(e)) {
		/* (Stage 10C.46) a picture as it is, one matrix: all of it is one draw into the group */
		GLfloat texmat[4] = { 1, 1, 0, 0 };

		if (!group_uniform(e, "texmat0", texmat)) {
			texmat[0] = texmat[1] = 1;
			texmat[2] = texmat[3] = 0;
		}
		only->used = e->frames;
		glActiveTexture(GL_TEXTURE0 + UNDER_UNIT);
		glBindTexture(GL_TEXTURE_2D, only->texture);
		glUseProgram(e->veil_tint);
		glUniformMatrix4fv(e->veil_tint_matrix, 1, 0, matrix);
		glUniform4fv(e->veil_tint_texmat, 1, texmat);
		glUniform4fv(e->veil_tint_colours, 5, only->colours);
		veil_arrays(&s, true);
		given_draw(e);
		veil_arrays(&s, false);
		glActiveTexture(GL_TEXTURE0 + UNDER_UNIT);
		glBindTexture(GL_TEXTURE_2D, e->bound[UNDER_UNIT]);
		veil_leave(e, &s);
		veil_short++;
		return;
	}
	if (!veil_ready(e, width, height)) {
		return;
	}
	if (!veil_put_ready(e)) {
		return;
	}
	/* (under_ready() copies from what is drawn into: that is our texture for now) */
	e->colour = e->veil_screen.texture;
	e->framebuffer = e->veil_screen.framebuffer;
	glBindFramebuffer(GL_FRAMEBUFFER, e->framebuffer);
	glUseProgram(e->program);
	veil_screen_empty(e);
	glDisable(GL_BLEND);
	given_draw(e);
	for (unsigned i = 0; i < VEILS; i++) {
		struct veil *v = &e->veils[i];

		if (v->of != group || !under_ready(e, matrix)) {
			continue;
		}
		v->used = e->frames;
		glActiveTexture(GL_TEXTURE0);
		glBindTexture(GL_TEXTURE_2D, v->texture);
		glUseProgram(e->veil_over);
		glUniformMatrix4fv(e->veil_over_matrix, 1, 0, matrix);
		glUniform4fv(e->veil_over_colours, 5, v->colours);
		glEnable(GL_BLEND);
		glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
		veil_arrays(&s, true);
		given_draw(e);
		veil_arrays(&s, false);
		under_done(e);
	}
	e->colour = group;
	e->framebuffer = framebuffer;
	glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, e->veil_screen.texture);
	glUseProgram(e->veil_put);
	glUniformMatrix4fv(e->veil_put_matrix, 1, 0, matrix);
	glEnable(GL_BLEND);
	glBlendFuncSeparate((GLenum)s.func[0], (GLenum)s.func[1], (GLenum)s.func[2], (GLenum)s.func[3]);
	veil_arrays(&s, true);
	given_draw(e);
	veil_arrays(&s, false);
	veil_leave(e, &s);
}

/* A group with a veil is about to be drawn: its veil goes first. `into`: the group it is drawn into, or NULL. */
static void
veil_lay(struct eagl *e, unsigned function, struct group_texture *into)
{
	static unsigned laid;
	struct veil_state s;
	GLfloat matrix[16];
	GLfloat texmat[4] = { 1, 1, 0, 0 };
	GLint width = 0, height = 0;
	bool over, up, plain = false;

	if (e->program == 0 || e->bound[0] == e->colour || !veiled(e, e->bound[0]) || !under_wanted(e) || !group_programs(e)) {
		return;
	}
	veil_enter(&s);
	/* over a picture; and, where that is a group with nothing behind yet, on to its own veil (a copy of a group, too) */
	over = s.blend && s.func[0] == GL_ONE && (into == NULL || into->state != GROUP_FRESH);
	up = into != NULL && (s.blend ? s.func[0] == GL_ONE && into->nothing : function == 1 || function == 3);
	if ((!over && !up) || !group_uniform(e, "vertex_matrix", matrix)) {
		veil_leave(e, &s);
		return;
	}
	if (over) {
		glActiveTexture(GL_TEXTURE0);
		glBindTexture(GL_TEXTURE_2D, e->colour);
		glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &width);
		glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &height);
		glBindTexture(GL_TEXTURE_2D, e->bound[0]);
		glActiveTexture(GL_TEXTURE0 + e->unit);
		plain = (function == 1 || function == 3) && group_programs(e);
		over = plain || veil_ready(e, width, height);
	}
	if (plain && !group_uniform(e, "texmat0", texmat)) {
		texmat[0] = texmat[1] = 1;
		texmat[2] = texmat[3] = 0;
	}
	for (unsigned i = 0; i < VEILS; i++) {
		struct veil *v = &e->veils[i], *to;

		if (v->of != e->bound[0]) {
			continue;
		}
		v->used = e->frames;
		if (up && (to = veil_for(e, e->colour, v->colours, true)) != NULL) {
			glActiveTexture(GL_TEXTURE0);
			glBindTexture(GL_TEXTURE_2D, v->texture);
			glBindFramebuffer(GL_FRAMEBUFFER, to->framebuffer);
			(s.blend ? glEnable : glDisable)(GL_BLEND);
			glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
			given_draw(e);
			veil_leave(e, &s);
		}
		if (!over) {
			continue;
		}
		if (plain) {
			/* (Stage 10C.46) the group as it is, by the colour: the veil too, straight over what is there */
			if (under_ready(e, matrix)) {
				glActiveTexture(GL_TEXTURE0);
				glBindTexture(GL_TEXTURE_2D, v->texture);
				glUseProgram(e->group_over);
				glUniformMatrix4fv(e->group_over_matrix, 1, 0, matrix);
				glUniform4fv(e->group_over_texmat, 1, texmat);
				glUniform4fv(e->group_over_colours, 5, v->colours);
				glEnable(GL_BLEND);
				glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
				veil_arrays(&s, true);
				given_draw(e);
				veil_arrays(&s, false);
				under_done(e);
				veil_short++;
			}
			veil_leave(e, &s);
			continue;
		}
		/* CoreAnimation's program, the veil in the group's place */
		glBindFramebuffer(GL_FRAMEBUFFER, e->veil_screen.framebuffer);
		veil_screen_empty(e);
		glActiveTexture(GL_TEXTURE0);
		glBindTexture(GL_TEXTURE_2D, v->texture);
		glDisable(GL_BLEND);
		given_draw(e);
		glBindFramebuffer(GL_FRAMEBUFFER, e->framebuffer);
		if (under_ready(e, matrix)) {
			glActiveTexture(GL_TEXTURE0);
			glBindTexture(GL_TEXTURE_2D, e->veil_screen.texture);
			glUseProgram(e->veil_over);
			glUniformMatrix4fv(e->veil_over_matrix, 1, 0, matrix);
			glUniform4fv(e->veil_over_colours, 5, v->colours);
			glEnable(GL_BLEND);
			glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
			veil_arrays(&s, true);
			given_draw(e);
			veil_arrays(&s, false);
			under_done(e);
		}
		veil_leave(e, &s);
	}
	if (up && !s.blend) {
		into->nothing = true;
	}
	laid++;
	if (laid <= 4 || (laid & (laid - 1)) == 0) {
		say("poplar-gl: [10C.44] group %u with boxes laid by function %u (\"%s\") into %u%s%s, time %u; so far %u boxes kept, "
		    "%u draws took away, %u done in one draw\n", e->bound[0], function, census_name(function), e->colour, over ? ", over what is there" : "",
		    up ? ", on to the next group" : "", laid, veil_covered, veil_taken, veil_short);
	}
}

/*
 * Before a draw: is it one of the above, and if so, set up for it (the draw itself is CoreAnimation's,
 * with its arrays). Returns 0 for a draw left as it is, 1 for one of ours (group_draw_end() after it).
 */
static bool folder_wanted;              /* a group with boxes was met: the next picture's draws are said (folder_frame()) */

static int
group_draw_begin(struct eagl *e, GLint enabled[4])
{
	static const GLfloat identity[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
	static uint8_t said[90];
	unsigned function = ca_context != NULL ? *(*(uint8_t **)((char *)ca_context + 0x10) + 0x10) : 90;
	struct group_texture *into = group_of(e, e->colour), *from = NULL;
	const GLfloat *colours = NULL;
	GLfloat matrix[16], texmat[4] = { 1, 1, 0, 0 };
	bool cover;

	if (!group_vibrant_on || e->colour == 0 || e->framebuffer == 0) {
		return 0;
	}
	if (e->program == 0 && function == FUNCTION_VIBRANT_MATRIX && ((fetch_offered && driver_has_fb_fetch()) || under_wanted(e)) && function_given[function] == 20 &&
	    e->bound[0] != 0 && e->bound[0] != e->colour && into != NULL && (into->state == GROUP_FRESH ||
	    (into->state == GROUP_VIBRANT && memcmp(into->colours, function_values[function], sizeof(into->colours)) == 0))) {
		/* a vibrant layer drawn into a group with nothing in it: its coverage */
		GLint width = 1, height = 1;

		glActiveTexture(GL_TEXTURE0);
		glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &width);
		glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &height);
		glActiveTexture(GL_TEXTURE0 + e->unit);
		texmat[0] = 1.f / (GLfloat)(width > 0 ? width : 1);
		texmat[1] = 1.f / (GLfloat)(height > 0 ? height : 1);
		memcpy(matrix, e->matrix != NULL ? e->matrix : identity, sizeof(matrix));
		colours = function_values[function];
		cover = true;
	} else if (e->program != 0 && e->bound[0] != 0 && e->bound[0] != e->colour && (from = group_of(e, e->bound[0])) != NULL &&
	    from->state == GROUP_VIBRANT) {
		/* a group that holds a vibrant layer laid over something */
		bool laid = function == 1 || function == 3;    /* ("img", "cim": the picture as it is, by the colour) */

		if (function < 90 && !said[function]) {
			said[function] = 1;
			say("poplar-gl: a group that holds a vibrant layer is drawn with CoreAnimation's function %u (\"%s\"): %s\n",
			    function, census_name(function), laid ? "the layer over what is behind it" : "made what it would have been");
		}
		if (!laid || !group_uniform(e, "vertex_matrix", matrix)) {
			group_flatten(e, e->bound[0], from);
			from = NULL;
		} else {
			if (!group_uniform(e, "texmat0", texmat)) {
				texmat[0] = texmat[1] = 1;
			}
			colours = from->colours;
			cover = into != NULL && (into->state == GROUP_FRESH ||
			    (into->state == GROUP_VIBRANT && memcmp(into->colours, colours, sizeof(into->colours)) == 0));
		}
	}
	if (colours == NULL || !group_programs(e)) {
		/* not one of ours: what it reads is what CoreAnimation drew, and what it draws into is no longer a
		 * vibrant layer's coverage, nor empty */
		for (unsigned unit = 0; unit < 4 && e->groups != NULL; unit++) {
			group_read(e, e->bound[unit]);
		}
		if (into != NULL) {
			if (into->state == GROUP_VIBRANT) {
				veil_keep(e, into);
				group_flatten(e, e->colour, into);
			}
		}
		if (veiled(e, e->bound[0]) && !reads_what_it_writes(e)) {
			clear_now(e);
			veil_lay(e, function, into);
			folder_wanted = true;
		}
		if (into != NULL) {
			if (veiled(e, e->colour)) {
				clear_now(e);
				veil_under(e, function);
			}
			if (e->program == 0 && function == FUNCTION_VIBRANT_MATRIX && under_wanted(e) && function_given[function] == 20 &&
			    e->bound[0] != 0 && e->bound[0] != e->colour && into->nothing) {
				clear_now(e);
				veil_cover(e, function_values[function]);
				folder_wanted = true;
			}
			into->state = GROUP_NONE;
		}
		return 0;
	}
	clear_now(e);
	if (cover) {
		glUseProgram(e->group_cover);
		glUniformMatrix4fv(e->group_cover_matrix, 1, 0, matrix);
		glUniform4fv(e->group_cover_texmat, 1, texmat);
		e->group_blend = glIsEnabled(GL_BLEND);
		glGetIntegerv(GL_BLEND_SRC_RGB, &e->group_blend_func[0]);
		glGetIntegerv(GL_BLEND_DST_RGB, &e->group_blend_func[1]);
		glGetIntegerv(GL_BLEND_SRC_ALPHA, &e->group_blend_func[2]);
		glGetIntegerv(GL_BLEND_DST_ALPHA, &e->group_blend_func[3]);
		glEnable(GL_BLEND);
		glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
		if (into->state != GROUP_VIBRANT) {
			memcpy(into->colours, colours, sizeof(into->colours));
		}
		into->state = GROUP_VIBRANT;
		group_covered++;
	} else {
		if (into != NULL && into->state == GROUP_VIBRANT) {
			veil_keep(e, into);
			group_flatten(e, e->colour, into);      /* (before what is there is copied) */
		}
		if (!driver_has_fb_fetch() && (!under_wanted(e) || !under_ready(e, matrix))) {
			if (into != NULL) {
				into->state = GROUP_NONE;
			}
			for (unsigned unit = 0; unit < 4 && e->groups != NULL; unit++) {
				group_read(e, e->bound[unit]);
			}
			return 0;
		}
		glUseProgram(e->group_over);
		glUniformMatrix4fv(e->group_over_matrix, 1, 0, matrix);
		glUniform4fv(e->group_over_texmat, 1, texmat);
		glUniform4fv(e->group_over_colours, 5, colours);
		e->group_blend = glIsEnabled(GL_BLEND);
		glGetIntegerv(GL_BLEND_SRC_RGB, &e->group_blend_func[0]);
		glGetIntegerv(GL_BLEND_DST_RGB, &e->group_blend_func[1]);
		glGetIntegerv(GL_BLEND_SRC_ALPHA, &e->group_blend_func[2]);
		glGetIntegerv(GL_BLEND_DST_ALPHA, &e->group_blend_func[3]);
		glEnable(GL_BLEND);             /* (as the layer itself would be: see vibrant_fragment) */
		glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
		if (into != NULL) {
			into->state = GROUP_NONE;
		}
		group_laid++;
	}
	for (GLuint i = 0; i < 3; i++) {
		glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &enabled[i]);
		if (!enabled[i]) {
			glEnableVertexAttribArray(i);
		}
	}
	return 1;
}

static void
group_draw_end(struct eagl *e, const GLint enabled[4])
{
	for (GLuint i = 0; i < 3; i++) {
		if (!enabled[i]) {
			glDisableVertexAttribArray(i);
		}
	}
	under_done(e);
	(e->group_blend ? glEnable : glDisable)(GL_BLEND);
	glBlendFuncSeparate((GLenum)e->group_blend_func[0], (GLenum)e->group_blend_func[1], (GLenum)e->group_blend_func[2],
	    (GLenum)e->group_blend_func[3]);
	glUseProgram(e->program);
}

/*
 * Has the first unit a picture? A texture may be bound that was never given one, or whose name was given back:
 * that reads as opaque black. CoreAnimation draws its function 66 ("lub") round the scroll bar as that fades,
 * with whatever texture is left there, mostly none; drawn "as the picture it is given" it was a black bar as
 * wide as the box (Stage 10C.27's log: 30 of 30). It wants no picture, so it is never drawn here.
 */
#define FUNCTION_LUB    66

static bool
has_picture(const struct eagl *e)
{
	GLint width = 0;

	if (e->bound[0] == 0) {
		return false;
	}
	glActiveTexture(GL_TEXTURE0);
	glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &width);
	glActiveTexture(GL_TEXTURE0 + e->unit);
	return width > 0;
}

static bool
plain_draw_begin(struct eagl *e, GLint enabled[4])
{
	static const GLfloat identity[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
	static uint8_t said[90];
	unsigned function = ca_context != NULL ? *(*(uint8_t **)((char *)ca_context + 0x10) + 0x10) : 90;      /* (90: not known yet) */
	GLint rows = 0;
	GLuint program;

	if (e->program == 0) {
		e->line.vrd += function == FUNCTION_VARIABLE_DOWNSAMPLE;
		e->line.vrb += function == FUNCTION_VARIABLE_BLUR;
	}

	if (e->unclear != 0 && reads_what_it_writes(e)) {
		e->unclear = 0;
	}
	clear_now(e);
	if (e->program != 0) {
		return false;
	}
	if (vblur_on && reads_what_it_writes(e) && function_given[FUNCTION_VARIABLE_DOWNSAMPLE] != 0) {
		static unsigned told;

		vblur_level(e, (int)function_values[FUNCTION_VARIABLE_DOWNSAMPLE][0]);
		census_draw(e, function, CENSUS_LEVEL);
		if (told++ < 8) {
			say("poplar-gl: a blur whose radius varies: level %d of texture %u made of level %d\n",
			    (int)function_values[FUNCTION_VARIABLE_DOWNSAMPLE][0] + 1, e->bound[0],
			    (int)function_values[FUNCTION_VARIABLE_DOWNSAMPLE][0]);
		}
		return false;
	}
	/*
	 * Nor is any other draw with no program that would read the very texture it draws into. The
	 * window server's snapshots end with one: function 61 ("edr", by its numbers the display's
	 * headroom, infinite: nothing to change) over the whole picture, with that picture as its
	 * texture. Drawn as the picture it is given, it read what the GPU had not yet written out of
	 * its own memory -- nothing -- and wrote that over everything: every launch image SpringBoard
	 * keeps came out black, and with it the zoom that opens an application the first time.
	 */
	if (!plain_draws || (plain_draws == 1 && (function == FUNCTION_LUB || !has_picture(e))) || reads_what_it_writes(e) ||
	    (e->colour != 0 && e->colour == e->bound[0])) {
		tight.left_out += e->bound[0] != 0 && function == FUNCTION_LUB;
		census_draw(e, function, CENSUS_NOT_DRAWN);
		return false;
	}
	if (function < 90 && !said[function]) {
		said[function] = 1;
		say("poplar-gl: a draw with no program is CoreAnimation's function %u (\"%s\")\n", function, census_name(function));
	}
	if ((int)function == trace_function && --trace_function_after == 0) {
		trace_function_met = 1;
	}
	if (e->bound[0] != 0 && plain_draws != 3 && function < 90 && ((function == FUNCTION_VIBRANT_MATRIX && fetch_offered) ||
	    function == FUNCTION_MATRIX_PREMULTIPLIED) && function_given[function] == 20) {
		bool vibrant = function == FUNCTION_VIBRANT_MATRIX;

		if (vibrant && e->vibrant == 0 && !e->no_vibrant) {
			if (!driver_has_fb_fetch() && !under_wanted(e)) {
				e->no_vibrant = true;
			} else {
				GLint good = 0;

				e->vibrant = plain_program(under_wanted(e) ? vibrant_under_fragment : vibrant_fragment,
				    "a colour matrix over what is behind");
				glGetProgramiv(e->vibrant, GL_LINK_STATUS, &good);
				e->no_vibrant = !good;          /* (a library without the extension: Mesa's software one) */
				e->vibrant_matrix = glGetUniformLocation(e->vibrant, "vertex_matrix");
				e->vibrant_colours = glGetUniformLocation(e->vibrant, "colours");
				if (good && under_wanted(e)) {
					under_unit(e->vibrant);
				}
			}
		} else if (!vibrant && e->masking == 0) {
			e->masking = plain_program(masking_fragment, "a colour matrix over premultiplied pixels");
			e->masking_matrix = glGetUniformLocation(e->masking, "vertex_matrix");
			e->masking_colours = glGetUniformLocation(e->masking, "colours");
		}
		if (vibrant && (e->no_vibrant || (!driver_has_fb_fetch() &&
		    (!under_wanted(e) || !under_ready(e, e->matrix != NULL ? e->matrix : identity))))) {
			census_draw(e, function, CENSUS_NOT_DRAWN);     /* better nothing than the mask as a picture */
			return false;
		}
		census_draw(e, function, vibrant ? CENSUS_VIBRANT : CENSUS_MASKING);
		program = vibrant ? e->vibrant : e->masking;
		glUseProgram(program);
		glUniformMatrix4fv(vibrant ? e->vibrant_matrix : e->masking_matrix, 1, 0, e->matrix != NULL ? e->matrix : identity);
		glUniform4fv(vibrant ? e->vibrant_colours : e->masking_colours, 5, function_values[function]);
		for (GLuint i = 0; i < 3; i++) {
			glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &enabled[i]);
			if (!enabled[i]) {
				glEnableVertexAttribArray(i);
			}
		}
		return true;
	}
	if (vblur_on && e->bound[0] != 0 && e->bound[1] != 0 && function == FUNCTION_VARIABLE_BLUR && function_given[function] >= 2) {
		struct vblur_chain *chain = vblur_chain_of(e, e->bound[0], false);

		if (chain != NULL && chain->made > 0 && vblur_draw_begin(e, chain, enabled)) {
			census_draw(e, function, CENSUS_VBLUR);
			return true;
		}
	}
	if (e->bound[0] != 0 && plain_draws != 3 && function == FUNCTION_DOWNSAMPLE_8 && function_given[function] == 8) {
		if (e->box == 0) {
			e->box = plain_program(box_fragment, "eight times smaller, sixteen samples");
			e->box_matrix = glGetUniformLocation(e->box, "vertex_matrix");
			e->box_places = glGetUniformLocation(e->box, "places");
		}
		census_draw(e, function, CENSUS_BOX);
		glUseProgram(e->box);
		glUniformMatrix4fv(e->box_matrix, 1, 0, e->matrix != NULL ? e->matrix : identity);
		glUniform2fv(e->box_places, 4, function_values[function]);
		for (GLuint i = 0; i < 3; i++) {
			glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &enabled[i]);
			if (!enabled[i]) {
				glEnableVertexAttribArray(i);
			}
		}
		return true;
	}
	if (e->bound[0] != 0 && e->bound[1] != 0) {
		glActiveTexture(GL_TEXTURE0 + 1);
		glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &rows);
		glActiveTexture(GL_TEXTURE0 + e->unit);
	}
	if (rows == 1) {
		if (e->lookup == 0) {
			e->lookup = plain_program(table_fragment, "through a table");
			e->lookup_matrix = glGetUniformLocation(e->lookup, "vertex_matrix");
			glUseProgram(e->lookup);
			glUniform1i(glGetUniformLocation(e->lookup, "table"), 1);
		}
		program = e->lookup;
	} else {
		if (e->plain == 0) {
			e->plain = plain_program(plain_fragment, "as they are");
			e->plain_matrix = glGetUniformLocation(e->plain, "vertex_matrix");
			e->plain_textured = glGetUniformLocation(e->plain, "textured");
		}
		program = e->plain;
	}
	census_draw(e, function, rows == 1 ? CENSUS_TABLE : CENSUS_PLAIN);
	glUseProgram(program);
	glUniformMatrix4fv(program == e->plain ? e->plain_matrix : e->lookup_matrix, 1, 0, e->matrix != NULL ? e->matrix : identity);
	if (program == e->plain) {
		glUniform1f(e->plain_textured, e->bound[0] != 0 ? 1 : 0);
	}
	for (GLuint i = 0; i < 3; i++) {
		glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &enabled[i]);
		if (!enabled[i]) {
			glEnableVertexAttribArray(i);
		}
	}
	if (eagl_tracing || e->plain_said < 4) {
		const GLfloat *position = e->arrays[0].pointer, *where = e->arrays[2].pointer;

		e->plain_said++;
		say("poplar-gl: a draw with no program, into framebuffer %u: texture %u on the first unit%s; arrays %d %d %d; first "
		    "corner %g %g, texture coordinates %g %g\n", e->framebuffer, e->bound[0], rows == 1 ? ", a table on the second" : "",
		    enabled[0], enabled[1], enabled[2], position ? (double)position[0] : 0, position ? (double)position[1] : 0,
		    where ? (double)where[0] : 0, where ? (double)where[1] : 0);
	}
	return true;
}

static void
plain_draw_end(struct eagl *e, const GLint enabled[4])
{
	for (GLuint i = 0; i < 4; i++) {
		if (!enabled[i]) {
			glDisableVertexAttribArray(i);
		}
	}
	if (e->vblur_bound) {
		/* the textures of units 2 to 5 back as CoreAnimation had them */
		for (unsigned k = 2; k < 6; k++) {
			glActiveTexture(GL_TEXTURE0 + k);
			glBindTexture(GL_TEXTURE_2D, e->bound[k]);
		}
		glActiveTexture(GL_TEXTURE0 + e->unit);
		e->vblur_bound = false;
	}
	under_done(e);
	glUseProgram(0);
}

/*
 * Stage 10C.30: every draw of some size of a picture is said, into whichever target. Stage 10C.44: of a picture with a
 * group that has boxes in it (veil_lay()); two such pictures at most (Stage 10C.48), and no other costs any time.
 */
#define FOLDER_LINES    60
static struct {
	unsigned lines, groups;
	bool listing;
	uint64_t at;
	uint32_t programs[8];                   /* a bit for each whose uniforms were said */
} folder;

static void
folder_frame(const struct eagl *e)
{
	if (folder.listing) {
		say("poplar-gl: [10C.30] list %u ends, frame %u\n", folder.groups, e->frames);
	}
	folder.listing = false;
	if (folder_wanted && folder.groups < 2 && now_us() - folder.at > 3000000) {
		folder.listing = true;
		folder.groups++;
		folder.lines = 0;
		folder.at = now_us();
		say("poplar-gl: [10C.44] a group with boxes, %u: every large draw of the picture after frame %u\n", folder.groups, e->frames);
	}
	folder_wanted = false;
}

static void
folder_uniforms(const struct eagl *e)
{
	uint32_t *word = &folder.programs[e->program / 32 % 8], bit = 1u << e->program % 32;
	char text[200] = "";
	size_t used = 0;
	GLint count = 0;

	if (e->program == 0 || (*word & bit) != 0) {
		return;
	}
	*word |= bit;
	glGetProgramiv(e->program, 0x8b86 /* GL_ACTIVE_UNIFORMS */, &count);
	for (GLint i = 0; i < count && used < sizeof(text) - 40; i++) {
		char name[32] = "";
		GLsizei length = 0;
		GLint size = 0;
		GLenum type = 0;

		glGetActiveUniform(e->program, (GLuint)i, sizeof(name), &length, &size, &type, name);
		used += (size_t)snprintf(text + used, sizeof(text) - used, " %s", name);
	}
	say("poplar-gl: [10C.30] program %u takes%s\n", e->program, text);
}

/* After a draw. */
static void
folder_draw(struct eagl *e, GLenum mode, GLenum type, const void *indices, GLint first, GLsizei count, bool drawn)
{
	static const GLfloat identity[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
	const struct placing *p = &e->placings[e->program % PLACINGS];
	const GLfloat *matrix = e->program == 0 ? (e->matrix != NULL ? e->matrix : identity) :
	    p->program == e->program && p->known ? p->matrix : NULL;
	GLint boxes[READ_BOXES][4], view[4] = { 0 }, all[4], blend[2] = { 0 }, size[2] = { 0 };
	uint8_t colour[4] = { 0 };
	unsigned function;
	int found;

	if (!folder.listing || folder.lines >= FOLDER_LINES) {
		return;
	}
	glGetIntegerv(GL_VIEWPORT, view);
	found = draw_boxes_by(e, matrix, mode, type, indices, first, count, boxes);
	if (found <= 0) {
		if (found < 0) {
			folder.lines++;
			say("poplar-gl: [10C.30] draw %u: where is not known; p%u t%u into %u\n", e->draws, e->program, e->bound[0], e->colour);
		}
		return;
	}
	memcpy(all, boxes[0], sizeof(all));
	for (int i = 1; i < found; i++) {
		all[0] = boxes[i][0] < all[0] ? boxes[i][0] : all[0];
		all[1] = boxes[i][1] < all[1] ? boxes[i][1] : all[1];
		all[2] = boxes[i][2] > all[2] ? boxes[i][2] : all[2];
		all[3] = boxes[i][3] > all[3] ? boxes[i][3] : all[3];
	}
	GLint wide = all[2] - all[0], high = all[3] - all[1];
	if (wide * 8 < view[2] || high * 24 < view[3]) {
		return;
	}
	folder.lines++;
	function = ca_context != NULL ? *(*(uint8_t **)((char *)ca_context + 0x10) + 0x10) : 90;
	glGetIntegerv(GL_BLEND_SRC_RGB, &blend[0]);
	glGetIntegerv(GL_BLEND_DST_RGB, &blend[1]);
	if (e->bound[0] != 0) {
		glActiveTexture(GL_TEXTURE0);
		glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &size[0]);
		glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &size[1]);
		glActiveTexture(GL_TEXTURE0 + e->unit);
	}
	if (type == 0 || indices != NULL) {
		unsigned vertex = type == 0 ? (unsigned)first : type == GL_UNSIGNED_SHORT ? *(const uint16_t *)indices :
		    type == GL_UNSIGNED_BYTE ? *(const uint8_t *)indices : *(const uint32_t *)indices;

		if (e->arrays[1].type == GL_HALF_FLOAT && e->arrays[1].pointer != NULL && e->arrays[1].size == 4 && e->array_buffer == 0) {
			uint16_t halves[4];

			memcpy(halves, (const uint8_t *)e->arrays[1].pointer + (size_t)vertex * (e->arrays[1].stride != 0 ?
			    (size_t)e->arrays[1].stride : 8), sizeof(halves));
			for (unsigned i = 0; i < 4; i++) {
				float value = half_float(halves[i]);
				colour[i] = value >= 1 ? 255 : value > 0 ? (uint8_t)(value * 255) : 0;
			}
		} else {
			bar_colour(e, vertex, colour);
		}
	}
	say("poplar-gl: [10C.30] draw %u: %d,%d %dx%d into %u %dx%d; f%u %s p%u%s t%u %dx%d t%u; %02x%02x%02x%02x; blend %d %x %x\n",
	    e->draws, all[0], all[1], wide, high, e->colour, view[2], view[3], function,
	    census_name(function), e->program, drawn ? "" : " NOT DRAWN", e->bound[0], size[0], size[1], e->bound[1], colour[0], colour[1],
	    colour[2], colour[3], glIsEnabled(GL_BLEND), (unsigned)blend[0], (unsigned)blend[1]);
	folder_uniforms(e);
}

static void
my_glUseProgram(void *context, GLuint program)
{
	struct eagl *e = context;

	EAGL_ENTER(e, 0x12c8);
	if (eagl_tracing) {
		eagl_trace("glUseProgram(%u)\n", program);
	}
	e->program = program;
	glUseProgram(program);
	EAGL_LEAVE(e, 0x12c8);
}

static void
my_glActiveTexture(void *context, GLenum unit)
{
	struct eagl *e = context;

	EAGL_ENTER(e, 0xab8);
	if (eagl_tracing) {
		eagl_trace("glActiveTexture(%#x)\n", unit);
	}
	e->unit = unit - 0x84c0;
	glActiveTexture(unit);
	EAGL_LEAVE(e, 0xab8);
}

static void
my_glUniformMatrix4fv(void *context, GLint location, GLsizei count, GLboolean transpose, const GLfloat *value)
{
	struct eagl *e = context;

	EAGL_ENTER(e, 0x1368);
	if (eagl_tracing) {
		eagl_trace("glUniformMatrix4fv(%d, %d, %d, %p)\n", location, count, transpose, (const void *)value);
		eagl_trace_floats(value, 16);
	}
	e->matrix = value;
	read_matrix(e, location, count, transpose, value);
	glUniformMatrix4fv(location, count, transpose, value);
	EAGL_LEAVE(e, 0x1368);
}

static void
my_glVertexAttribPointer(void *context, GLuint index, GLint size, GLenum type, GLboolean normalized, GLsizei stride,
    const void *pointer)
{
	struct eagl *e = context;

	EAGL_ENTER(e, 0x1000);
	if (eagl_tracing) {
		eagl_trace("glVertexAttribPointer(%u, %d, %#x, %d, %d, %p)\n", index, size, type, normalized, stride, pointer);
	}
	if (index == 0) {
		glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &e->array_buffer);
	}
	if (index < 8) {
		e->arrays[index].pointer = pointer;
		e->arrays[index].stride = stride;
		e->arrays[index].size = size;
		e->arrays[index].type = type;
	}
	glVertexAttribPointer(index, size, type, normalized, stride, pointer);
	EAGL_LEAVE(e, 0x1000);
}

static void
my_glDrawArrays(void *context, GLenum mode, GLint first, GLsizei count)
{
	struct eagl *e = context;
	GLint enabled[4] = { 1, 1, 1, 1 };
	bool plain;

	EAGL_ENTER(e, 0x210);
	drawing(e);
	count_spans(e, mode, count);
	e->draws++;
	e->triangles += triangles_of(mode, count);
	if (eagl_tracing) {
		eagl_trace("glDrawArrays(%#x, %d, %d)\n", mode, first, count);
		trace_draw(e, 0, NULL, first, count);
	}
	if (trace_placing || probe_layer(e, false)) {
		trace_placed_draw(e, mode, 0, NULL, first, count);
	}
	read_before_draw(e, mode, 0, NULL, first, count);
	struct badge_draw *noted = badge.on ? badge_before_draw(e, mode, 0, NULL, first, count) : NULL;
	e->given.mode = mode;
	e->given.type = 0;
	e->given.indices = NULL;
	e->given.first = first;
	e->given.count = count;
	if (covering_draw(e)) {
		if (noted != NULL) {
			noted->made = 'c';
		}
		EAGL_LEAVE(e, 0x210);
		return;
	}
	if (group_draw_begin(e, enabled)) {
		if (noted != NULL) {
			noted->made = 'g';
		}
		trace_effective(e, mode, count, first, 0, NULL);
		struct narrow narrow = narrow_begin(e, mode, 0, NULL, first, count);
		glDrawArrays(mode, first, count);
		narrow_end(&narrow);
		nothing_done(e);
		group_draw_end(e, enabled);
		folder_draw(e, mode, 0, NULL, first, count, true);
	} else {
		plain = plain_draw_begin(e, enabled);
		if (noted != NULL && plain) {
			noted->made = 'p';
		}
		if (plain || e->program != 0) {
			trace_effective(e, mode, count, first, 0, NULL);
			struct draw_cost c = draw_begins(e);
			struct kept kept = keep_begin(e, mode, 0, NULL, first, count);
			glDrawArrays(mode, first, count);
			keep_end(&kept);
			veil_take(e);
			nothing_done(e);
			draw_ends(&c);
		}
		if (plain) {
			plain_draw_end(e, enabled);
		}
		folder_draw(e, mode, 0, NULL, first, count, plain || e->program != 0);
	}
	if (trace_listed) {
		trace_placed_look(e);
	} else {
		trace_follow(e);
	}
	EAGL_LEAVE(e, 0x210);
	if (eagl_tracing) {
		trace_pixels(e);
	}
}

static void
my_glDrawElements(void *context, GLenum mode, GLsizei count, GLenum type, const void *indices)
{
	struct eagl *e = context;
	GLint enabled[4] = { 1, 1, 1, 1 };
	bool plain;

	EAGL_ENTER(e, 0x220);
	drawing(e);
	count_spans(e, mode, count);
	e->draws++;
	e->triangles += triangles_of(mode, count);
	if (eagl_tracing) {
		eagl_trace("glDrawElements(%#x, %d, %#x, %p)\n", mode, count, type, indices);
		trace_draw(e, type, indices, 0, count);
	}
	if (trace_placing || probe_layer(e, true)) {
		trace_placed_draw(e, mode, type, indices, 0, count);
	}
	read_before_draw(e, mode, type, indices, 0, count);
	struct badge_draw *noted = badge.on ? badge_before_draw(e, mode, type, indices, 0, count) : NULL;
	e->given.mode = mode;
	e->given.type = type;
	e->given.indices = indices;
	e->given.first = 0;
	e->given.count = count;
	if (covering_draw(e)) {
		if (noted != NULL) {
			noted->made = 'c';
		}
		EAGL_LEAVE(e, 0x220);
		return;
	}
	if (group_draw_begin(e, enabled)) {
		if (noted != NULL) {
			noted->made = 'g';
		}
		trace_effective(e, mode, count, 0, type, indices);
		struct narrow narrow = narrow_begin(e, mode, type, indices, 0, count);
		glDrawElements(mode, count, type, indices);
		narrow_end(&narrow);
		nothing_done(e);
		group_draw_end(e, enabled);
		folder_draw(e, mode, type, indices, 0, count, true);
	} else {
		plain = plain_draw_begin(e, enabled);
		if (noted != NULL && plain) {
			noted->made = 'p';
		}
		if (plain || e->program != 0) {
			trace_effective(e, mode, count, 0, type, indices);
			struct draw_cost c = draw_begins(e);
			struct kept kept = keep_begin(e, mode, type, indices, 0, count);
			glDrawElements(mode, count, type, indices);
			keep_end(&kept);
			veil_take(e);
			nothing_done(e);
			draw_ends(&c);
		}
		if (plain) {
			plain_draw_end(e, enabled);
		}
		folder_draw(e, mode, type, indices, 0, count, plain || e->program != 0);
	}
	if (trace_listed) {
		trace_placed_look(e);
	} else {
		trace_follow(e);
	}
	EAGL_LEAVE(e, 0x220);
	if (eagl_tracing) {
		trace_pixels(e);
	}
}

static void
my_glFinish(void *context)
{
	struct eagl *e = context;

	EAGL_ENTER(e, 0x2d0);
	if (eagl_tracing) {
		eagl_trace("glFinish()\n");
	}
	clear_now(e);
	uint64_t start = now_us();
	glFinish();
	read_pushed(e);
	uint64_t elapsed = now_us() - start;
	e->finishing += elapsed;
	if (elapsed > 10000) say("poplar-gl: [d14g17] glFinish frame=%u draws=%u us=%llu\n",
	    e->frames+1, e->draws, (unsigned long long)elapsed);
	frame_end(e, true);
	EAGL_LEAVE(e, 0x2d0);
}

static void
my_glFlush(void *context)
{
	struct eagl *e = context;
	uint64_t began;

	EAGL_ENTER(e, 0x2d8);
	if (eagl_tracing) {
		eagl_trace("glFlush()\n");
	}
	if (!fresh_pictures || e->colour == e->bound[0]) {
		clear_now(e);
	}
	if (read_flush(e, __builtin_return_address(0))) {
		/* (a clear that waits goes on waiting: see nothing_read(); read_settle() makes it) */
		EAGL_LEAVE(e, 0x2d8);
		return;
	}
	clear_now(e);
	badge_flushed(e);
	began = now_us();
	glFlush();
	read_pushed(e);
	e->flushing += now_us() - began;
	frame_end(e, false);
	EAGL_LEAVE(e, 0x2d8);
}

/*
 * APPLE_fence: wait for one object to be done with. Everything is done with after glFinish.
 * CoreAnimation waits so in the middle of a picture as well (for a layer's surface), and that is not
 * the end of a frame: handed on then, the display's surface held a picture half drawn, its menus
 * missing. Only what it waits for is handed on; the rest is when the frame ends.
 */
static void
my_glFinishObjectAPPLE(void *context, GLenum object, GLint name)
{
	struct eagl *e = context;

	EAGL_ENTER(e, 0xeb8);
	clear_now(e);
	uint64_t start = now_us();
	glFinish();
	read_pushed(e);
	uint64_t elapsed = now_us() - start;
	e->finishing += elapsed;
	static __thread unsigned long_waits;
	long_waits += elapsed > 10000;
	if (elapsed > 10000 && long_waits <= 12) say("poplar-gl: [d14g17] glFinishObjectAPPLE frame=%u draws=%u object=%x name=%d us=%llu\n",
	    e->frames+1, e->draws, object, name, (unsigned long long)elapsed);
	struct image *image = object == GL_TEXTURE ? image_of(e, (GLuint)name) : NULL;
	if (object == GL_TEXTURE && elapsed > 10000 && long_waits <= 12) {
		say("poplar-gl: [d14g18] texture wait frame=%u name=%d sid=%u dst=%u bound=%u,%u,%u target=%d shared=%d mirror=%u dirty=%d\n",
		    e->frames+1, name, image ? IOSurfaceGetID(image->surface) : 0, e->colour,
		    e->bound[0], e->bound[1], e->bound[2], image && image->target,
		    image && image->shared, image ? image->mirror : 0, image && image->drawn);
	}
	if (object != GL_TEXTURE || (image != NULL && image->target && image->drawn)) {
		frame_end(e, true);
	} else {
		static __thread unsigned kept;
		unsigned unfinished = 0;

		for (unsigned i = 0; i < e->image_count; i++) {
			unfinished += e->images[i].target && e->images[i].drawn;
		}
		if (unfinished != 0 && (++kept <= 12 || kept % 240 == 0)) {
			say("poplar-gl: [10C.5] a wait inside frame %u after %u draws: %u unfinished pictures kept back, count=%u\n",
			    e->frames + 1, e->draws, unfinished, kept);
		}
	}
	EAGL_LEAVE(e, 0xeb8);
}

static void
my_glDeleteTextures(void *context, GLsizei n, const GLuint *textures)
{
	struct eagl *e = context;

	EAGL_ENTER(e, 0x1e0);
	clear_now(e);
	for (GLsizei i = 0; i < n; i++) {
		image_forget(e, textures[i]);
		vblur_forget(e, textures[i]);
		group_forget(e, textures[i]);
		if (textures[i] == e->colour) {
			e->colour = 0;          /* (a texture that is deleted leaves the framebuffer bound) */
		}
	}
	glDeleteTextures(n, textures);
	EAGL_LEAVE(e, 0x1e0);
}

static const GLubyte *
my_glGetString(void *context, GLenum name)
{
	struct eagl *e = context;
	const GLubyte *string;

	EAGL_ENTER(e, 0x3b0);
	/* 0x8a1e is no name of OpenGL ES's; iOS's library answers it (the constructor of CA::OGL::GLESContext asks) */
	string = name == 0x8a1e ? (const GLubyte *)"" : glGetString(name);
	if (name == GL_EXTENSIONS && string != NULL && !fetch_offered) {
		static char without[8192];      /* (the list less that extension: see fetch_offered) */
		size_t used = 0;

		for (const char *word = (const char *)string; *word != 0;) {
			size_t length = strcspn(word, " ");

			if (strncmp(word, "GL_EXT_shader_framebuffer_fetch", 31) != 0 && used + length + 2 < sizeof(without)) {
				memcpy(without + used, word, length);
				used += length;
				without[used++] = ' ';
			}
			word += length + (word[length] == ' ');
		}
		without[used] = 0;
		string = (const GLubyte *)without;
	}
	say("poplar-gl: asked for string %#x: %.900s\n", name, string ? (const char *)string : "(none)");
	EAGL_LEAVE(e, 0x3b0);
	return string;
}

static void
my_glGetIntegerv(void *context, GLenum name, GLint *values)
{
	struct eagl *e = context;
	static unsigned said;

	EAGL_ENTER(e, 0x348);
	glGetIntegerv(name, values);
	if (said < 40) {
		said++;
		say("poplar-gl: asked for number %#x: %d\n", name, values[0]);
	}
	EAGL_LEAVE(e, 0x348);
}

static void
my_glTexImage2D(void *context, GLenum target, GLint level, GLint internal, GLsizei width, GLsizei height, GLint border,
    GLenum format, GLenum type, const void *pixels)
{
	struct eagl *e = context;

	EAGL_ENTER(e, 0x970);
	if (level == 0) {
		note_format(pixels ? "filled" : "empty", (GLenum)internal, format, type, width, height);
	}
	if (eagl_tracing) {
		eagl_trace("glTexImage2D(%#x, %d, %#x, %d, %d, %d, %#x, %#x, %p)\n", target, level, internal, width, height, border,
		    format, type, pixels);
		if (pixels != NULL && type == 0x140b && format == GL_RGBA) {            /* half floats: the first and the last pixel */
			const uint16_t *half = pixels;

			eagl_trace("    half floats: %#x %#x %#x %#x ... %#x %#x %#x %#x\n", half[0], half[1], half[2], half[3],
			    half[4 * (width - 1)], half[4 * (width - 1) + 1], half[4 * (width - 1) + 2], half[4 * (width - 1) + 3]);
		}
	}
	clear_now(e);
	if (target == GL_TEXTURE_2D && e->unit < 8) {
		group_forget(e, e->bound[e->unit]);
	}
	picture_given("whole", e, level, (GLenum)internal, format, type, width, height, pixels);
	uint64_t began = slow_calls_us != 0 ? now_us() : 0;
	glTexImage2D(target, level, (GLint)internal_format((GLenum)internal, format), width, height, border, format, type, pixels);
	if (began != 0 && now_us() - began >= slow_calls_us) {
		/* (with glslow=US: which pictures take long to hand over) */
		say("tl: slow-tex %dx%d level %d format %#x type %#x%s %llu at %llu\n", width, height, level, format, type,
		    pixels ? "" : " (empty)", now_us() - began, began);
	}
	EAGL_LEAVE(e, 0x970);
}

/* An upload into part of a texture: a group with a vibrant layer in it is made what it would have been first. */
static void
my_glTexSubImage2D(void *context, GLenum target, GLint level, GLint x, GLint y, GLsizei width, GLsizei height, GLenum format,
    GLenum type, const void *pixels)
{
	struct eagl *e = context;

	EAGL_ENTER(e, 0x9a0);
	if (eagl_tracing) {
		eagl_trace("glTexSubImage2D(%#x, %d, %d, %d, %d, %d, %#x, %#x, %p)\n", target, level, x, y, width, height, format, type,
		    pixels);
	}
	clear_now(e);
	if (target == GL_TEXTURE_2D && e->unit < 8 && e->groups != NULL) {
		group_read(e, e->bound[e->unit]);
		group_forget(e, e->bound[e->unit]);
	}
	picture_given("part", e, level, 0, format, type, width, height, pixels);
	glTexSubImage2D(target, level, x, y, width, height, format, type, pixels);
	EAGL_LEAVE(e, 0x9a0);
}

/* A copy of what is drawn into a texture: both made what they would have been first (see group_draw_begin()). */
static void
my_glCopyTexSubImage2D(void *context, GLenum target, GLint level, GLint x0, GLint y0, GLint x, GLint y, GLsizei width,
    GLsizei height)
{
	struct eagl *e = context;

	EAGL_ENTER(e, 0x1c8);
	if (eagl_tracing) {
		eagl_trace("glCopyTexSubImage2D(%#x, %d, %d, %d, %d, %d, %d, %d)\n", target, level, x0, y0, x, y, width, height);
	}
	clear_now(e);
	if (e->groups != NULL) {
		group_read(e, e->colour);
		if (target == GL_TEXTURE_2D && e->unit < 8) {
			group_read(e, e->bound[e->unit]);
			group_forget(e, e->bound[e->unit]);
		}
	}
	if (badge.on) {
		struct badge_draw *d = badge_note(e, 'T');
		if (d != NULL) {
			/* (into the texture that is bound, from the picture that is drawn into) */
			d->into = e->unit < 8 ? e->bound[e->unit] : 0;
			d->read[0] = e->colour;
			d->box[0] = x0;
			d->box[1] = y0;
			d->box[2] = x0 + width;
			d->box[3] = y0 + height;
		}
	}
	glCopyTexSubImage2D(target, level, x0, y0, x, y, width, height);
	EAGL_LEAVE(e, 0x1c8);
}

static void
probe_astc(const uint8_t blocks[64], GLsizei width, GLsizei height)
{
	GLint pack, row, skip, active, old, draw, read, prog, view[4], sampler;
	GLint row_length = 0;
	glGetIntegerv(0x0d02, &row_length);
	if (row_length) return;
	glGetIntegerv(0x88ed, &pack);
	glGetIntegerv(0x0d03, &row);
	glGetIntegerv(0x0d04, &skip);
	glGetIntegerv(0x8919, &sampler);
	if (pack || row || skip || sampler || glIsEnabled(0x8c89)) return;
	glGetIntegerv(0x84e0, &active);
	glGetIntegerv(GL_TEXTURE_BINDING_2D, &old);
	glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw);
	glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read);
	glGetIntegerv(0x8b8d, &prog);
	glGetIntegerv(GL_VIEWPORT, view);
	GLuint shader = vblur_program(
	    "#version 300 es\nvoid main(){gl_Position=vec4(gl_VertexID==1?3.:-1.,gl_VertexID==2?3.:-1.,0.,1.);}",
	    "#version 300 es\nprecision highp int;uniform highp sampler2D src;uniform int fullSize;out highp vec4 c;\n"
	    "void main(){ivec2 p=ivec2(gl_FragCoord.xy);if(fullSize==2){"
	    "int i=p.x/4;c=textureLod(src,vec2(1+2*(i%2),1+2*(i/2))/4.,0.);return;}"
	    "if(fullSize!=0){int i=p.x/4;"
	    "ivec2 blocks=(textureSize(src,0)+3)/4;ivec2 q=ivec2(1+2*(i%2),1+2*(i/2));"
	    "p=4*((blocks*q)/4)+ivec2(p.x%4,p.y);}c=texelFetch(src,p,0);}",
	    "ASTC probe");
	if (!shader) return;
	GLboolean mask[4], enabled[6];
	GLenum caps[] = {GL_SCISSOR_TEST, GL_BLEND, 0x0b44, 0x0b71, 0x0b90, 0x0bd0};
	glGetBooleanv(0x0c23, mask);
	for (int i=0;i<6;i++) {
		enabled[i]=glIsEnabled(caps[i]);
		glDisable(caps[i]);
	}
	glColorMask(1,1,1,1);
	GLuint tex[2], fb;
	glGenTextures(2,tex);
	glGenFramebuffers(1,&fb);
	glBindFramebuffer(GL_FRAMEBUFFER,fb);
	glBindTexture(GL_TEXTURE_2D,tex[0]);
	glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA,16,4,0,GL_RGBA,GL_UNSIGNED_BYTE,NULL);
	glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,tex[0],0);
	glBindTexture(GL_TEXTURE_2D,tex[1]);
	glTexParameteri(GL_TEXTURE_2D,0x2801,0x2600);
	glTexParameteri(GL_TEXTURE_2D,0x2800,0x2600);
	glCompressedTexImage2D(GL_TEXTURE_2D,0,0x93b0,16,4,0,64,blocks);
	glUseProgram(shader);
	glUniform1i(glGetUniformLocation(shader,"src"),active-GL_TEXTURE0);
	glViewport(0,0,16,4);
	glDrawArrays(GL_TRIANGLES,0,3);
	uint32_t pixels[64]={0}, full[64]={0};
	glReadPixels(0,0,16,4,GL_RGBA,GL_UNSIGNED_BYTE,pixels);
	/* Use a non-mipmapped sampler without modifying the original texture. */
	GLuint probe_sampler = 0;
	glGenSamplers(1,&probe_sampler);
	glSamplerParameteri(probe_sampler,0x2801,0x2600);
	glSamplerParameteri(probe_sampler,0x2800,0x2600);
	glBindSampler(active-GL_TEXTURE0,probe_sampler);
	glBindTexture(GL_TEXTURE_2D,old);
	glUniform1i(glGetUniformLocation(shader,"fullSize"),1);
	glDrawArrays(GL_TRIANGLES,0,3);
	glReadPixels(0,0,16,4,GL_RGBA,GL_UNSIGNED_BYTE,full);
	glSamplerParameteri(probe_sampler, GL_TEXTURE_MIN_FILTER, 0x2601);
	glSamplerParameteri(probe_sampler, GL_TEXTURE_MAG_FILTER, 0x2601);
	glUniform1i(glGetUniformLocation(shader, "fullSize"), 2);
	glDrawArrays(GL_TRIANGLES, 0, 3);
	uint32_t filtered[16] = {0};
	glReadPixels(0, 0, 16, 1, GL_RGBA, GL_UNSIGNED_BYTE, filtered);
	say("gl-at: [d14g17] ASTC linear lod=0 tex=%d size=%dx%d abgr=%08x,%08x,%08x,%08x\n",
	    old, width, height, filtered[0], filtered[4], filtered[8], filtered[12]);
	glBindSampler(active-GL_TEXTURE0,0);
	glDeleteSamplers(1,&probe_sampler);
	for (unsigned i=0;i<4;i++) {
		char hex[33];
		for (unsigned j=0;j<16;j++) snprintf(hex+2*j,3,"%02x",blocks[i*16+j]);
		say("gl-at: [d14g15] ASTC ref=%s gpu_abgr=%08x,%08x,%08x,%08x\n",hex,
		    pixels[i*4],pixels[17+i*4],pixels[34+i*4],pixels[51+i*4]);
		unsigned differences=0;
		for (unsigned y=0;y<4;y++)
			for (unsigned x=0;x<4;x++) {
				unsigned j=y*16+i*4+x;
				differences += pixels[j]!=full[j];
			}
		say("gl-at: [d14g16] full tex=%d size=%dx%d block=%u diff=%u ASTC ref=%s gpu_abgr=%08x,%08x,%08x,%08x\n",
		    old,width,height,i,differences,hex,full[i*4],full[17+i*4],full[34+i*4],full[51+i*4]);
	}
	glUseProgram(prog);
	glDeleteProgram(shader);
	glBindTexture(GL_TEXTURE_2D,old);
	glBindFramebuffer(GL_DRAW_FRAMEBUFFER,draw);
	glBindFramebuffer(GL_READ_FRAMEBUFFER,read);
	glDeleteFramebuffers(1,&fb);
	glDeleteTextures(2,tex);
	glViewport(view[0],view[1],view[2],view[3]);
	glColorMask(mask[0],mask[1],mask[2],mask[3]);
	for (int i=0;i<6;i++) if (enabled[i]) glEnable(caps[i]);
}

/* The compressed picture that is bound, as the GPU reads it, for the log. Everything set is set back. */
static void
say_compressed(void)
{
	GLint pack = 0, length = 0, row = 0, skip = 0, sampler = 0, active = 0, old = 0, draw = 0, read = 0, program = 0, view[4];
	const GLenum caps[] = { GL_SCISSOR_TEST, GL_BLEND, 0x0b44, 0x0b71, 0x0b90, 0x0bd0 };
	uint8_t points[PICTURE_DOWN * PICTURE_ACROSS][4];
	GLboolean enabled[sizeof(caps) / sizeof(caps[0])], mask[4];
	GLuint shader, target = 0, framebuffer = 0;

	glGetIntegerv(0x88ed, &pack);           /* PIXEL_PACK_BUFFER_BINDING, PACK_ROW_LENGTH, _SKIP_ROWS, _SKIP_PIXELS */
	glGetIntegerv(0x0d02, &length);
	glGetIntegerv(0x0d03, &row);
	glGetIntegerv(0x0d04, &skip);
	glGetIntegerv(0x8919, &sampler);
	if (pack != 0 || length != 0 || row != 0 || skip != 0 || sampler != 0 || glIsEnabled(0x8c89)) {
		return;
	}
	glGetIntegerv(0x84e0, &active);
	glGetIntegerv(GL_TEXTURE_BINDING_2D, &old);
	glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw);
	glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read);
	glGetIntegerv(0x8b8d, &program);
	glGetIntegerv(GL_VIEWPORT, view);
	shader = vblur_program(
	    "#version 300 es\nvoid main(){gl_Position=vec4(gl_VertexID==1?3.:-1.,gl_VertexID==2?3.:-1.,0.,1.);}",
	    "#version 300 es\nprecision highp float;precision highp int;uniform highp sampler2D src;out highp vec4 c;\n"
	    "void main(){c=texelFetch(src,textureSize(src,0)*(2*ivec2(gl_FragCoord.xy)+1)/ivec2(36,78),0);}",
	    "a small copy for the log");
	if (shader == 0) {
		return;
	}
	glGetBooleanv(0x0c23, mask);
	for (unsigned i = 0; i < sizeof(caps) / sizeof(caps[0]); i++) {
		enabled[i] = glIsEnabled(caps[i]);
		glDisable(caps[i]);
	}
	glColorMask(1, 1, 1, 1);
	glGenTextures(1, &target);
	glGenFramebuffers(1, &framebuffer);
	glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
	glBindTexture(GL_TEXTURE_2D, target);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, PICTURE_ACROSS, PICTURE_DOWN, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target, 0);
	glBindTexture(GL_TEXTURE_2D, (GLuint)old);
	glUseProgram(shader);
	glUniform1i(glGetUniformLocation(shader, "src"), active - GL_TEXTURE0);
	glViewport(0, 0, PICTURE_ACROSS, PICTURE_DOWN);
	/* (its own sampler: whatever the texture asks for, levels it has not got are not looked for) */
	glGenSamplers(1, (GLuint *)&sampler);
	glSamplerParameteri((GLuint)sampler, GL_TEXTURE_MIN_FILTER, 0x2600);
	glSamplerParameteri((GLuint)sampler, GL_TEXTURE_MAG_FILTER, 0x2600);
	glBindSampler((GLuint)(active - GL_TEXTURE0), (GLuint)sampler);
	glDrawArrays(GL_TRIANGLES, 0, 3);
	memset(points, 0, sizeof(points));
	glReadPixels(0, 0, PICTURE_ACROSS, PICTURE_DOWN, GL_RGBA, GL_UNSIGNED_BYTE, points);
	glBindSampler((GLuint)(active - GL_TEXTURE0), 0);
	glDeleteSamplers(1, (GLuint *)&sampler);
	glUseProgram((GLuint)program);
	glDeleteProgram(shader);
	glBindFramebuffer(GL_DRAW_FRAMEBUFFER, (GLuint)draw);
	glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)read);
	glDeleteFramebuffers(1, &framebuffer);
	glDeleteTextures(1, &target);
	glViewport(view[0], view[1], view[2], view[3]);
	glColorMask(mask[0], mask[1], mask[2], mask[3]);
	for (unsigned i = 0; i < sizeof(caps) / sizeof(caps[0]); i++) {
		if (enabled[i]) {
			glEnable(caps[i]);
		}
	}
	say_picture("compressed, texture", (unsigned)old, points, false);
}

static void
my_glCompressedTexImage2D(void *context, GLenum target, GLint level, GLenum internal, GLsizei width, GLsizei height,
    GLint border, GLsizei size, const void *data)
{
	struct eagl *e = context;

	EAGL_ENTER(e, 0xbe8);
	glCompressedTexImage2D(target, level, internal, width, height, border, size, data);
	if (level == 0) {
		if (layer_probe && target == GL_TEXTURE_2D && width >= 700 && height >= 700) {
			GLint tex = 0;
			glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex);
			wallpaper.context = e;
			wallpaper.texture = (GLuint)tex;
			if (wallpaper.uploads++ < 24)
				say("gl-at: [d14g14] compressed tex=%d fmt=%x %dx%d bytes=%d astc4_expected=%u\n",
				    tex, internal, width, height, size, internal == 0x93b0 ? ((unsigned)width+3)/4*(((unsigned)height+3)/4)*16 : 0);
		}
		if (layer_probe && internal == 0x93b0 && data && width >= 700 && height >= 700 && size > 0) {
			GLint unpack = 0;
			glGetIntegerv(0x88ef, &unpack); /* PIXEL_UNPACK_BUFFER_BINDING */
			uint64_t blocksX = ((uint64_t)(unsigned)width + 3) / 4;
			uint64_t blocksY = ((uint64_t)(unsigned)height + 3) / 4;
			static unsigned astcReports;
			if (!unpack && blocksX * blocksY * 16 <= (uint64_t)size && astcReports++ < 12) {
				if (astcReports <= 6) {
					for (unsigned y = 0; y < 8; y++) {
						char row[12 * 9 + 1];
						for (unsigned x = 0; x < 12; x++) {
							const uint8_t *block = (const uint8_t *)data + 16 *
							    ((blocksY * (2*y+1) / 16) * blocksX + blocksX * (2*x+1) / 24);
							unsigned mode = block[0] | ((unsigned)block[1] << 8);
							char *cell = row + 9*x;
							if ((mode & 0x3ff) == 0x1fc)
								snprintf(cell, 10, " %02x%02x%02x%02x", block[9], block[11], block[13], block[15]);
							else memcpy(cell, " ........", 9);
						}
						row[sizeof(row)-1] = 0;
						say("gl-at: [d14g18] ASTC thumbnail tex=%u row=%u%s\n", wallpaper.texture, y, row);
					}
				}
				uint8_t blocks[64];
				uint32_t sum[4] = {2166136261u,2166136261u,2166136261u,2166136261u};
				for (unsigned i=0; i<4; i++) {
					size_t block = (size_t)((blocksY * (i & 2 ? 3 : 1) / 4) * blocksX +
					    blocksX * (i & 1 ? 3 : 1) / 4);
					const uint8_t *p = (const uint8_t *)data + block * 16;
					for (unsigned j=0; j<16; j++) sum[i] = (sum[i] ^ p[j]) * 16777619u;
					memcpy(blocks+i*16,p,16);
				}
				if (target == GL_TEXTURE_2D && astcReports <= 3) probe_astc(blocks,width,height);
				say("gl-at: [d14g14] ASTC blocks %08x,%08x,%08x,%08x\n", sum[0],sum[1],sum[2],sum[3]);
			}
		}
		if (target == GL_TEXTURE_2D && picture_wanted(width, height)) {
			say_compressed();
		}
		note_format("compressed", internal, 0, 0, width, height);
	}
	EAGL_LEAVE(e, 0xbe8);
}

static void
my_glBindFramebuffer(void *context, GLenum target, GLuint framebuffer)
{
	struct eagl *e = context;

	EAGL_ENTER(e, 0x1508);
	if (eagl_tracing) {
		eagl_trace("glBindFramebuffer(%#x, %u)\n", target, framebuffer);
	}
	clear_now(e);                   /* (a clear put off is of what was drawn into until now) */
	read_settle(e);
	glBindFramebuffer(target, framebuffer);
	if (target == GL_READ_FRAMEBUFFER) {
		EAGL_LEAVE(e, 0x1508);
		return;                 /* (not what is drawn into) */
	}
	/*
	 * What is drawn into from here on is asked of the library, not kept by the framebuffer's
	 * name: CoreAnimation makes a framebuffer for every frame and the names do not come back,
	 * so there is no end of them (a table of 4096 was past its end six minutes into a tour,
	 * and from then on no frame was known to have been drawn into anything, or waited for).
	 */
	e->framebuffer = framebuffer;
	e->colour = 0;
	if (framebuffer != 0) {
		GLint kind = 0, name = 0;

		glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
		    GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &kind);
		if (kind == GL_TEXTURE) {
			glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
			    GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &name);
			e->colour = (GLuint)name;
		}
	}
	EAGL_LEAVE(e, 0x1508);
}

static void
my_glFramebufferTexture2D(void *context, GLenum target, GLenum attachment, GLenum to, GLuint texture, GLint level)
{
	struct eagl *e = context;

	EAGL_ENTER(e, 0x1530);
	clear_now(e);
	read_settle(e);
	if (attachment == GL_COLOR_ATTACHMENT0 && target != GL_READ_FRAMEBUFFER) {
		e->colour = texture;
	}
	if (eagl_tracing) {
		eagl_trace("glFramebufferTexture2D(%#x, %#x, %#x, %u, %d)\n", target, attachment, to, texture, level);
	}
	glFramebufferTexture2D(target, attachment, to, texture, level);
	EAGL_LEAVE(e, 0x1530);
}

static void
my_glDeleteFramebuffers(void *context, GLsizei n, const GLuint *framebuffers)
{
	struct eagl *e = context;

	EAGL_ENTER(e, 0x1510);
	clear_now(e);
	for (GLsizei i = 0; i < n; i++) {
		if (framebuffers[i] == e->framebuffer) {
			e->framebuffer = e->colour = 0;
		}
	}
	glDeleteFramebuffers(n, framebuffers);
	EAGL_LEAVE(e, 0x1510);
}

/* A private entry of iOS's library (CA::OGL::GLESContext::set_surface calls it); nobody else has it. */
static void
my_glFramebufferParameteriAPPLE(void *context, GLenum target, GLenum name, GLint value)
{
	struct eagl *e = context;

	EAGL_ENTER(e, 0x2008);
	if (slot_calls[0x2008 / 8] <= 4) {
		say("poplar-gl: glFramebufferParameteriAPPLE(%#x, %#x, %d): nothing done\n", target, name, value);
	}
}

/* EXT_debug_marker: names for a debugger's list of calls. */
static void
my_glInsertEventMarkerEXT(void *context, GLsizei length, const GLchar *marker)
{
	(void)length;
	(void)marker;
	EAGL_ENTER(context, 0x1988);
}

static void
my_glPushGroupMarkerEXT(void *context, GLsizei length, const GLchar *marker)
{
	(void)length;
	(void)marker;
	EAGL_ENTER(context, 0x1990);
}

static void
my_glPopGroupMarkerEXT(void *context)
{
	EAGL_ENTER(context, 0x1998);
}

/*
 * CoreAnimation's shaders are in the first version of the shading language, with one thing of
 * Apple's own in them: sampler2DRect and texture2DRect(), a texture read at coordinates counted in
 * its pixels (what it shows of IOSurfaces is read so). The language has no such thing, and in
 * its first version no way to make one, since a shader cannot ask how big a texture is. In
 * version 3.00 it can. So every shader is handed on as a 3.00 one: the words of the first
 * version that 3.00 dropped are defined back, and texture2DRect() divides by textureSize().
 * (All of a program's shaders must be of one version, so all are treated alike.)
 */
/*
 * CoreAnimation's shaders say "lowp" and "mediump" for nearly everything, as shaders written for
 * Apple's GPUs do. On an Adreno mediump is a float of sixteen bits, eleven of them the number: a
 * place in a texture of 1024 rows worked out so is right to half a row, and the table CoreAnimation
 * looks a gradient's colours up in (32 x 1024, a cube of colour laid out flat; its fragment shader
 * with "c_st") then gives sixty-odd shades where it has thousands. The Weather widget's sky was
 * drawn in horizontal bands by that. Everything is computed in full precision instead (the two
 * words are defined away, in vertex shaders as well: a uniform must be the same in both).
 * Boot-arg glprecision=0: as the shaders say.
 */
static int full_precision = 1;
static const char all_highp[] =
    "#define lowp highp\n"
    "#define mediump highp\n";

static const char fragment_start[] =
    "#define varying in\n"
    "#define texture2D texture\n"
    "#define texture2DProj textureProj\n"
    "#define texture2DLod textureLod\n"
    "#define textureCube texture\n"
    "#define sampler2DRect sampler2D\n"
    "#define texture2DRect(s, c) texture(s, (c) / vec2(textureSize(s, 0)))\n"
    "highp vec4 redwood_data[1];\n"
    "#define gl_FragData redwood_data\n"
    "#define gl_FragColor redwood_data[0]\n";
/*
 * What a fragment shader of the first version writes to (gl_FragData), and with the extension a
 * GPU's driver offers and CoreAnimation then uses (EXT_shader_framebuffer_fetch) reads what is
 * there already from (gl_LastFragData), are in 3.00 one variable of the shader's own, declared
 * "out" or "inout". The shader's main() is given another name and called from one that reads
 * that variable before and writes it after.
 */
static const char fragment_plain[] =
    "layout(location = 0) out highp vec4 redwood_colour;\n"
    "#define main redwood_main\n"
    "#line 1\n";
static const char fragment_plain_end[] =
    "\n#undef main\n"
    "void main() { redwood_main(); redwood_colour = redwood_data[0]; }\n";
static const char fragment_fetch[] =
    "layout(location = 0) inout highp vec4 redwood_colour;\n"
    "highp vec4 redwood_last[1];\n"
    "#define gl_LastFragData redwood_last\n"
    "#define main redwood_main\n"
    "#line 1\n";
static const char fragment_fetch_end[] =
    "\n#undef main\n"
    "void main() { redwood_last[0] = redwood_colour; redwood_main(); redwood_colour = redwood_data[0]; }\n";
static const char vertex_start[] =
    "#define attribute in\n"
    "#define varying out\n"
    "#define texture2D texture\n"
    "#define texture2DLod textureLod\n"
    "#line 1\n";

/*
 * Stage 10C.41: a shader of CoreAnimation's own that no compiler takes. Where a menu's corners are cut, what was
 * behind them is put back with "color * s0 * (1.0 - s1.a)", and the text that is made for it keeps the second picture's
 * coordinates within coord_arg without ever declaring that. The program did not link, nothing was put back, and the
 * corners stayed black. It is declared here; if CoreAnimation gives it no value (all 0), it keeps them within the picture.
 */
static const char coord_arg_missing[] =
    "uniform highp vec4 coord_arg;\n"
    "highp vec4 poplar_coord_arg() { return coord_arg == vec4(0.) ? vec4(0., 0., 1., 1.) : coord_arg; }\n"
    "#define coord_arg poplar_coord_arg()\n";

/* Does the text use the name without a "uniform" line that has it? */
static bool
undeclared(const char *text, const char *name)
{
	bool used = false;

	for (const char *at = text; (at = strstr(at, name)) != NULL; at++) {
		const char *line = at;

		while (line > text && line[-1] != '\n' && line[-1] != ';') {
			line--;
		}
		line += strspn(line, " \t");
		if (strncmp(line, "uniform", 7) == 0) {
			return false;
		}
		used = true;
	}
	return used;
}

static GLuint
my_glCreateShader(void *context, GLenum type)
{
	struct eagl *e = context;
	GLuint shader;

	EAGL_ENTER(e, 0x1298);
	shader = glCreateShader(type);
	e->fragment[shader % 64] = type == GL_FRAGMENT_SHADER;
	EAGL_LEAVE(e, 0x1298);
	return shader;
}

/*
 * CoreAnimation does not ask whether its shaders compiled. Here it is asked, and what the
 * compiler said is written down with the shader's text.
 */
static void
my_glShaderSource(void *context, GLuint shader, GLsizei count, const GLchar *const *strings, const GLint *lengths)
{
	struct eagl *e = context;
	bool fragment = e->fragment[shader % 64], fetch;
	const GLchar *parts[6] = { "#version 300 es\n", fragment ? fragment_start : vertex_start, "", NULL, "",
		                   full_precision ? all_highp : "" };
	size_t size = 1, extensions = 0;
	char *text, *line, *head;

	EAGL_ENTER(e, 0x12a0);
	for (GLsizei i = 0; i < count; i++) {
		size += lengths != NULL && lengths[i] >= 0 ? (size_t)lengths[i] : strlen(strings[i]);
	}
	if ((text = calloc(1, 2 * size + 64)) == NULL) {
		glShaderSource(shader, count, strings, lengths);
		return;
	}
	for (GLsizei i = 0; i < count; i++) {
		strncat(text, strings[i], lengths != NULL && lengths[i] >= 0 ? (size_t)lengths[i] : strlen(strings[i]));
	}
	/* "#extension" lines must stay ahead of everything that is not the preprocessor's: they move to the top */
	head = text + size;
	strcpy(head, parts[0]);
	for (line = text; (line = strstr(line, "#extension")) != NULL; line += 2) {
		size_t length = strcspn(line, "\n");

		strncat(head, line, length);
		strcat(head, "\n");
		line[0] = line[1] = '/';
		extensions++;
	}
	parts[0] = head;
	parts[3] = text;
	if (fragment) {
		fetch = strstr(text, "gl_LastFragData") != NULL;
		parts[2] = fetch ? fragment_fetch : fragment_plain;
		parts[4] = fetch ? fragment_fetch_end : fragment_plain_end;
	}
	free((void *)e->sources[shader % 64]);
	e->sources[shader % 64] = text;
	glShaderSource(shader, 7, (const GLchar *const[7]){ parts[0], parts[5], parts[1],
	    fragment && undeclared(text, "coord_arg") ? coord_arg_missing : "", parts[2], parts[3], parts[4] }, NULL);
	EAGL_LEAVE(e, 0x12a0);
}

static void
say_long(const char *what, const char *text)
{
	say("poplar-gl: %s:\n", what);
	for (size_t at = 0, length = strlen(text); at < length; at += 900) {
		write(2, text + at, length - at < 900 ? length - at : 900);
	}
	say("\n");
}

static void
my_glCompileShader(void *context, GLuint shader)
{
	struct eagl *e = context;
	GLint good = 0;
	char said[1024] = "";

	EAGL_ENTER(e, 0x12a8);
	glCompileShader(shader);
	glGetShaderiv(shader, GL_COMPILE_STATUS, &good);
	e->shaders++;
	if (!good) {
		glGetShaderInfoLog(shader, sizeof(said), NULL, said);
		say("poplar-gl: A SHADER DOES NOT COMPILE (shader %u): %s\n", shader, said);
		if (e->sources[shader % 64] != NULL) {
			say_long("its text", e->sources[shader % 64]);
		}
	} else if ((e->shaders <= 2 || all_shaders) && e->sources[shader % 64] != NULL) {
		say("poplar-gl: shader %u:\n", shader);
		say_long(all_shaders ? "a shader" : "the first shaders, for the record", e->sources[shader % 64]);
	}
	EAGL_LEAVE(e, 0x12a8);
}

static void
my_glLinkProgram(void *context, GLuint program)
{
	struct eagl *e = context;
	GLint good = 0;
	char said[1024] = "";

	EAGL_ENTER(e, 0x12c0);
	glLinkProgram(program);
	read_forget(e, program);
	glGetProgramiv(program, GL_LINK_STATUS, &good);
	e->programs++;
	if (!good) {
		glGetProgramInfoLog(program, sizeof(said), NULL, said);
		say("poplar-gl: A PROGRAM DOES NOT LINK (program %u): %s\n", program, said);
	}
	EAGL_LEAVE(e, 0x12c0);
}

/* iOS's library has one entry for deleting a program and deleting a shader. */
static void
my_glDeleteProgram(void *context, GLuint name)
{
	struct eagl *e = context;

	EAGL_ENTER(e, 0x1280);
	if (glIsProgram(name)) {
		glDeleteProgram(name);
		read_forget(e, name);
	} else {
		glDeleteShader(name);
	}
	EAGL_LEAVE(e, 0x1280);
}

#define EAGL_GEN_TABLE
#include "eagl_gen.h"
#undef EAGL_GEN_TABLE

_Static_assert(EAGL_TABLE_SIZE <= SLOTS * 8, "the table has grown");

/* ---- EAGLContext ---------------------------------------------------------------------------------- */

static id
my_initWithAPI(id self, SEL selector, unsigned long api, id properties)
{
	struct eagl *e;
	unsigned place;

	(void)selector;
	(void)properties;
	for (place = 0; place < sizeof(contexts) / sizeof(contexts[0]) && contexts[place] != NULL; place++) {
	}
	if (api < 2 || api > 3 || place == sizeof(contexts) / sizeof(contexts[0]) || (e = calloc(1, sizeof(*e))) == NULL) {
		say("poplar-gl: no context of API %lu\n", api);
		return nil;
	}
	if ((e->gl = poplar_gl_create((int)api)) == NULL || !poplar_gl_make_current(e->gl)) {
		say("poplar-gl: %s gives no OpenGL ES %lu context\n", poplar_gl_library(), api);
		free(e);
		return nil;
	}
	current = e;
	e->object = self;
	e->api = api;
	e->table[0] = e;
	eagl_fill_table(e->table);
	contexts[place] = e;
	say("poplar-gl: an OpenGL ES %lu context for CoreAnimation, by %s: %s; %s; shaders %s\n", api, poplar_gl_library(),
	    (const char *)glGetString(GL_VERSION), (const char *)glGetString(GL_RENDERER),
	    (const char *)glGetString(GL_SHADING_LANGUAGE_VERSION));
	return self;
}

static unsigned long
my_API(id self, SEL selector)
{
	struct eagl *e = context_of(self);

	(void)selector;
	return e ? e->api : 0;
}

static unsigned long
my_setParameter(id self, SEL selector, unsigned parameter, const int32_t *values)
{
	(void)self;
	(void)selector;
	say("poplar-gl: -setParameter:%#x to:%d: noted\n", parameter, values ? values[0] : 0);
	return 0;
}

static void *
my_getMacroContextPrivate(id self, SEL selector)
{
	struct eagl *e = context_of(self);

	(void)selector;
	return e ? e->table : NULL;
}

/* (the types are the method's own: the last three arrive on the stack, where sizes matter) */
static BOOL
my_texImageIOSurface(id self, SEL selector, IOSurfaceRef surface, unsigned long target, unsigned long internal,
    GLsizei width, GLsizei height, unsigned long format, unsigned long type, uint32_t plane, BOOL invert)
{
	static unsigned shown;
	struct eagl *e = context_of(self);
	struct image *image;
	GLint texture = 0;
	uint64_t began;

	(void)selector;
	if (e == NULL || surface == NULL) {
		return NO;
	}
	eagl_enter(e, 0);
	clear_now(e);
	glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture);
	if (target != GL_TEXTURE_2D || texture == 0 || (image = image_new(e, (GLuint)texture, surface)) == NULL) {
		say("poplar-gl: -texImageIOSurface: target %#lx, texture %d: not done\n", target, texture);
		return NO;
	}
	image->to = (GLenum)target;
	image->internal = (GLenum)internal;
	image->format = (GLenum)format;
	image->type = (GLenum)type;
	image->plane = plane;
	image->invert = invert;
	image->width = width;
	image->height = height;
	note_format(invert ? "IOSurface shown, inverted" : "IOSurface shown", image->internal, image->format, image->type, width,
	    height);
	if (shown++ < 24) {
		say("poplar-gl: -texImageIOSurface: surface %u ('%.4s' %zu x %zu, %zu planes) as texture %d: %d x %d, plane %u%s\n",
		    IOSurfaceGetID(surface), (const char *)&(uint32_t){ __builtin_bswap32(IOSurfaceGetPixelFormat(surface)) },
		    IOSurfaceGetWidth(surface), IOSurfaceGetHeight(surface), IOSurfaceGetPlaneCount(surface), texture, width,
		    height, plane, invert ? ", inverted" : "");
	}
	image->wrapped = IOSurfaceGetPixelFormat(surface) == 0;
	began = now_us();
	if (!surface_shared(e, image)) {
		surface_changed(e, image);              /* (what it adds up to now) */
		surface_to_texture(e, image);
	}
	e->attaching += now_us() - began;
	if (IOSurfaceGetPlaneCount(surface) == 0) {
		picture_said("surface", IOSurfaceGetID(surface), (GLenum)internal, IOSurfaceGetPixelFormat(surface), (GLenum)type, width,
		    height, NULL, IOSurfaceGetBytesPerRow(surface), IOSurfaceGetPixelFormat(surface) == 0x42475241 /* 'BGRA' */, surface);
	}
	static unsigned videos, backgrounds;
	size_t planes = IOSurfaceGetPlaneCount(surface);
	if ((planes > 1 && videos++ < 64) || (!planes && layer_probe && width >= 700 && height >= 700 && backgrounds++ < 24)) {
		say("poplar-gl: [d14g14] surface bind id=%u fmt=%x plane=%u/%zu tex=%u %dx%d row=%zu seed=%u shared=%d us=%llu\n",
		    IOSurfaceGetID(surface), IOSurfaceGetPixelFormat(surface), (unsigned)plane, planes, texture, width, height,
		    plane < planes ? IOSurfaceGetBytesPerRowOfPlane(surface, plane) : IOSurfaceGetBytesPerRow(surface),
		    IOSurfaceGetSeed(surface), image->shared, (unsigned long long)(now_us()-began));
	}
	eagl_leave(e, 0x970);
	return YES;
}

/* (the "image" is the target, GL_TEXTURE_2D, and means the texture bound to it) */
static BOOL
my_attachImage(id self, SEL selector, unsigned long target, IOSurfaceRef surface, BOOL inverted)
{
	struct eagl *e = context_of(self);
	static unsigned attached;
	struct image *image;
	GLint texture = 0;
	uint32_t pixels;
	uint64_t began;

	(void)selector;
	if (e == NULL || surface == NULL) {
		return NO;
	}
	eagl_enter(e, 0);
	clear_now(e);
	glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture);
	pixels = IOSurfaceGetPixelFormat(surface);
	if (target != GL_TEXTURE_2D || texture == 0 || (pixels != 'BGRA' && pixels != 0) ||
	    IOSurfaceGetBytesPerElement(surface) != 4 || IOSurfaceGetPlaneCount(surface) != 0 ||
	    (image = image_new(e, (GLuint)texture, surface)) == NULL) {
		say("poplar-gl: -attachImage: target %#lx, texture %d, an IOSurface of '%.4s': not done\n", target, texture,
		    (const char *)&(uint32_t){ __builtin_bswap32(pixels) });
		return NO;
	}
	image->target = true;
	image->to = GL_TEXTURE_2D;
	image->invert = inverted;
	image->width = (GLsizei)IOSurfaceGetWidth(surface);
	image->height = (GLsizei)IOSurfaceGetHeight(surface);
	image->internal = image->format = GL_BGRA;
	image->type = GL_UNSIGNED_BYTE;
	/*
	 * A surface with no pixel format is memory CoreAnimation has made a surface around: a
	 * picture to be shown, as an application has drawn it. Those that come this way are mostly
	 * the signs applications draw to be tinted -- black, so nothing but opacity -- and their
	 * memory is opacity first, then blue, green, red (seen: the first byte of every four is all
	 * there is in the black ones, and the one sign with colours in it, blue in the software
	 * renderer's picture, comes out orange if red is taken to follow the opacity). Read
	 * blue-first, like the surfaces that are drawn into, the black ones have no opacity at all
	 * and are not seen. iOS's library has the order from the surface; here it is taken from
	 * there being no pixel format.
	 */
	image->wrapped = image->alpha_first = pixels == 0;
	note_format("IOSurface attached", GL_BGRA, GL_BGRA, GL_UNSIGNED_BYTE, image->width, image->height);
	/*
	 * What is attached is as often read as drawn into (a picture CoreAnimation has made a surface
	 * around, to be shown): a texture that is not the surface's memory starts with what the surface holds.
	 */
	began = now_us();
	if (surface_mirrored(e, image)) {
		mirror_to_target(e, image);
	} else if (!surface_shared(e, image)) {
		static __thread unsigned copied_targets;
		if (image->width >= 700 && image->height >= 700 && copied_targets++ < 24)
			say("poplar-gl: [d14g18] IOSurface target copy sid=%u tex=%u pitch=%zu pixel=%x inverted=%d alpha_first=%d share=%d blit=%d\n",
			    IOSurfaceGetID(surface), image->texture, IOSurfaceGetBytesPerRow(surface), pixels,
			    image->invert, image->alpha_first, share_surfaces, blit_targets);
		surface_changed(e, image);              /* (what it adds up to now) */
		surface_to_texture(e, image);
	}
	e->attaching += now_us() - began;
	if (attached++ < 24) {
		say("poplar-gl: -attachImage: texture %d is IOSurface %u ('%.4s' %d x %d, %zu bytes a row)%s%s\n", texture,
		    IOSurfaceGetID(surface), (const char *)&(uint32_t){ __builtin_bswap32(pixels) }, image->width, image->height,
		    IOSurfaceGetBytesPerRow(surface), inverted ? ", drawn inverted" : "", image->shared ? ": its memory" :
		    image->mirror != 0 ? ": a texture, copied into its memory by the GPU" : ": a copy");
	}
	eagl_leave(e, 0x970);
	return YES;
}

static void
my_dealloc(id self, SEL selector)
{
	struct objc_super super = { self, class_getSuperclass(objc_getClass("EAGLContext")) };
	struct eagl *e = context_of(self);

	if (e != NULL) {
		say("poplar-gl: the context goes\n");
		summary(e);
		for (unsigned i = 0; i < sizeof(contexts) / sizeof(contexts[0]); i++) {
			if (contexts[i] == e) {
				contexts[i] = NULL;
			}
		}
		if (e->panel_of[0] != NULL || e->panel_of[1] != NULL) {
			for (int i = 0; i < 2; i++) {
				if (e->panel_of[i] != NULL) {
					panel_tell(e->panel_of[i], 0);
					CFRelease(e->panel_of[i]);
				}
			}
			shrink_targets = 0;     /* (backboardd's own context stays; another would have to ask anew) */
		}
		if (current == e) {
			poplar_gl_make_current(NULL);
			current = NULL;
		}
		poplar_gl_destroy(e->gl);
		free(e->images);
		free(e->image_names);
		free(e);
	}
	((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&super, selector);
}

/* Does the display's driver wait for the GPU before it shows a surface (iokit/Kernel/MiniIOMobileFramebuffer.cpp)? */
static bool
display_waits(void)
{
	io_service_t display = IOServiceGetMatchingService(0, IOServiceMatching("IOMobileFramebuffer"));
	CFTypeRef says;
	bool waits;

	if (display == 0) {
		return false;
	}
	says = IORegistryEntryCreateCFProperty(display, CFSTR("PoplarWaitsForGPU"), kCFAllocatorDefault, 0);
	if (says == NULL) {
		says = IORegistryEntryCreateCFProperty(display, CFSTR("RedwoodWaitsForGPU"), kCFAllocatorDefault, 0);
	}
	waits = says == kCFBooleanTrue;
	if (says != NULL) {
		CFRelease(says);
	}
	IOObjectRelease(display);
	return waits;
}

/* The buffers of the panel's size that the kernel has for backboardd to shrink the picture into, if it has. */
static void
panels_find(void)
{
	io_service_t display;
	CFTypeRef ids;
	const char *name = getprogname();

	if (name == NULL || strcmp(name, "backboardd") != 0 ||
	    (display = IOServiceGetMatchingService(0, IOServiceMatching("IOMobileFramebuffer"))) == 0) {
		return;
	}
	ids = IORegistryEntryCreateCFProperty(display, CFSTR("PoplarPanels"), kCFAllocatorDefault, 0);
	if (ids != NULL && CFGetTypeID(ids) == CFArrayGetTypeID() && CFArrayGetCount(ids) == 2) {
		shrink_targets = 1;
		for (int i = 0; i < 2; i++) {
			CFTypeRef number = CFArrayGetValueAtIndex(ids, i);

			if (CFGetTypeID(number) != CFNumberGetTypeID() || !CFNumberGetValue(number, kCFNumberSInt32Type, &panel_ids[i])) {
				shrink_targets = 0;
			}
		}
	}
	if (ids != NULL) {
		CFRelease(ids);
	}
	IOObjectRelease(display);
	say("poplar-gl: [10C.15] the panel's buffers: %u, %u: the picture is shrunk by the %s\n", panel_ids[0], panel_ids[1],
	    shrink_targets ? "GPU" : "CPU");
}

__attribute__((constructor)) static void
install(void)
{
	static const struct {
		const char *name;
		IMP ours;
	} methods[] = {
		{ "initWithAPI:properties:", (IMP)my_initWithAPI },
		{ "API", (IMP)my_API },
		{ "setParameter:to:", (IMP)my_setParameter },
		{ "getMacroContextPrivate", (IMP)my_getMacroContextPrivate },
		{ "texImageIOSurface:target:internalFormat:width:height:format:type:plane:invert:", (IMP)my_texImageIOSurface },
		{ "attachImage:toCoreSurface:invertedRender:", (IMP)my_attachImage },
		{ "dealloc", (IMP)my_dealloc },
	};
	Class class = objc_getClass("EAGLContext");
	unsigned replaced = 0;
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	const char *argument;

	/* the kernel's boot-args are where a run is told things */
	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0) {
		if ((argument = strstr(arguments, "gltrace=")) != NULL) {
			trace_last = trace_first = (unsigned)strtoul(argument + 8, (char **)&argument, 10);
			if (*argument == '-') {
				trace_last = (unsigned)strtoul(argument + 1, NULL, 10);
			}
		}
		if ((argument = strstr(arguments, "gltrace_at=")) != NULL) {
			trace_at = now_us() + strtoull(argument + 11, NULL, 10) * 1000000;
		}
		if ((argument = strstr(arguments, "gltrace_draws=")) != NULL) {
			trace_draws = (unsigned)strtoul(argument + 14, NULL, 10);
		}
		if ((argument = strstr(arguments, "gltrace_function=")) != NULL) {
			trace_function = (int)strtoul(argument + 17, (char **)&argument, 10);
			trace_function_after = *argument == ',' ? (int)strtoul(argument + 1, NULL, 10) : 1;
		}
		if ((argument = strstr(arguments, "gltrace_frames=")) != NULL) {
			trace_frames = (unsigned)strtoul(argument + 15, NULL, 10);
		}
		trace_lit = strstr(arguments, "gltrace_lit=1") != NULL;
		layer_probe = strstr(arguments, "gllayers=1") != NULL;
		if (layer_probe) {
			trace_place[0] = trace_place[1] = -4096;
			trace_place[2] = trace_place[3] = 4096;
		}
		trace_look = layer_probe || strstr(arguments, "gltrace_look=1") != NULL;
		fetch_offered = strstr(arguments, "glfetch=0") == NULL;
		group_vibrant_on = strstr(arguments, "glgroup=0") == NULL;
		if ((argument = strstr(arguments, "gltrace_place=")) != NULL) {
			char *end = (char *)argument + 14;

			for (unsigned i = 0; i < 4; i++) {
				trace_place[i] = strtof(end, &end);
				end += *end == ',';
			}
			trace_placed = 1;
		}
		all_shaders = strstr(arguments, "glshaders=1") != NULL;
		census_on = strstr(arguments, "glcensus=1") != NULL;
		frame_lines = strstr(arguments, "glframes=1") != NULL;
		latency_lines = strstr(arguments, "touch_lat=1") != NULL;
		if ((argument = strstr(arguments, "glslow=")) != NULL) {
			slow_calls_us = strtoull(argument + 7, NULL, 10);
		}
		full_precision = strstr(arguments, "glprecision=0") == NULL;
		vblur_on = strstr(arguments, "vblur=0") != NULL ? 0 : strstr(arguments, "vblur=2") != NULL ? 2 : 1;
		if ((argument = strstr(arguments, "glplain=")) != NULL) {
			plain_draws = (int)strtoul(argument + 8, NULL, 10);
		}
		if ((argument = strstr(arguments, "glshow=")) != NULL) {
			shown_texture = (GLuint)strtoul(argument + 7, NULL, 10);
		}
		share_surfaces = strstr(arguments, "glcopy=1") == NULL;
		blit_targets = strstr(arguments, "glblit=0") == NULL;
		target_rgba = strstr(arguments, "gltarget_bgra=1") == NULL;
		sync_frames = strstr(arguments, "glsync=0") == NULL;
		samples.off = strstr(arguments, "glsamples=1") == NULL;
		tight_draws = strstr(arguments, "gltight=0") == NULL;
		fresh_pictures = strstr(arguments, "glfresh=0") == NULL;
		if (getprogname() != NULL && strcmp(getprogname(), "backboardd") == 0 && strstr(arguments, "gltrial=1") != NULL) {
			trials = fresh_pictures + 1;
		}
		if (getprogname() != NULL && strcmp(getprogname(), "backboardd") == 0 && strstr(arguments, "badge=1") != NULL) {
			badge.frames = calloc(BADGE_FRAMES, sizeof(*badge.frames));
			badge.on = badge.frames != NULL;
		}
		under_copies = strstr(arguments, "glunder=0") == NULL;
		picture_reads = strstr(arguments, "glreads=0") != NULL ? 0 : strstr(arguments, "glreads=1") != NULL ? 1 : 2;
		panels_find();
		if (strstr(arguments, "glwait=0") != NULL || (strstr(arguments, "glwait=1") == NULL && display_waits())) {
			wait_for_frames = 0;
		}
		say("poplar-gl: a frame is waited for %s\n", wait_for_frames ? "here, before it is handed to the display" :
		    "by the display's driver, not here");
		for (argument = arguments; (argument = strstr(argument, "glenv=")) != NULL; argument += 6) {
			char setting[128];
			size_t length = strcspn(argument + 6, " ");
			char *value;

			if (length < sizeof(setting)) {
				memcpy(setting, argument + 6, length);
				setting[length] = 0;
				if ((value = strchr(setting, '=')) != NULL) {
					*value = 0;
					setenv(setting, value + 1, 1);
					say("poplar-gl: in the environment: %s=%s\n", setting, value + 1);
				}
			}
		}
	}

	if (class == Nil) {
		say("poplar-gl: this program has no EAGLContext: nothing to do\n");
		return;
	}
	for (unsigned i = 0; i < sizeof(methods) / sizeof(methods[0]); i++) {
		SEL selector = sel_registerName(methods[i].name);
		Method method = class_getInstanceMethod(class, selector);

		if (method == NULL) {
			say("poplar-gl: EAGLContext has no -%s\n", methods[i].name);
			continue;
		}
		say("poplar-gl: -[EAGLContext %s] (%s) replaced\n", methods[i].name, method_getTypeEncoding(method));
		if (method == class_getInstanceMethod(class_getSuperclass(class), selector)) {
			/* inherited: the class gets one of its own, the one it inherits is everybody's */
			class_addMethod(class, selector, methods[i].ours, method_getTypeEncoding(method));
		} else {
			method_setImplementation(method, methods[i].ours);
		}
		replaced++;
	}
	say("poplar-gl: %u of %zu methods of EAGLContext are ours; OpenGL ES by %s\n", replaced,
	    sizeof(methods) / sizeof(methods[0]), poplar_gl_library());
}
