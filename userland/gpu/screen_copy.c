/*
 * The screen's picture into another surface, as large as that one is and in its colours (Stage 10C.64), for Sony Xperia XZ1
 * (poplar / Adreno 540).
 *
 * Screen recording mirrors the screen onto a display that is none. CoreAnimation makes each picture of it with Apple's scaler
 * ("AppleM2ScalerCSCDriver", IOSurfaceAccelerator), which this phone does not have, and gives up without it. poplar_inject.c puts
 * poplar_screen_copy() in the place of CA::WindowServer::IOSurface::copy_iosurface(), which nothing but such a copy calls.
 *
 * The GPU does the work, with a context apart from CoreAnimation's. The memory it draws into is slow to read for the processor, so a
 * video's picture is made in the video's own layout: four bytes of it are one pixel here, and 3 MB are read instead of 8.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurfaceRef.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "poplar_gl.h"

typedef unsigned int GLenum, GLbitfield, GLuint;
typedef int GLint, GLsizei;
typedef unsigned char GLboolean;
typedef float GLfloat;
typedef char GLchar;

#define GL_TRIANGLES                    0x0004
#define GL_PACK_ROW_LENGTH              0x0d02
#define GL_PACK_ALIGNMENT               0x0d05
#define GL_TEXTURE_2D                   0x0de1
#define GL_UNSIGNED_BYTE                0x1401
#define GL_RGBA                         0x1908
#define GL_NEAREST                      0x2600
#define GL_LINEAR                       0x2601
#define GL_TEXTURE_MAG_FILTER           0x2800
#define GL_TEXTURE_MIN_FILTER           0x2801
#define GL_TEXTURE_WRAP_S               0x2802
#define GL_TEXTURE_WRAP_T               0x2803
#define GL_RGBA8                        0x8058
#define GL_CLAMP_TO_EDGE                0x812f
#define GL_FRAGMENT_SHADER              0x8b30
#define GL_VERTEX_SHADER                0x8b31
#define GL_LINK_STATUS                  0x8b82
#define GL_COLOR_ATTACHMENT0            0x8ce0
#define GL_FRAMEBUFFER_COMPLETE         0x8cd5
#define GL_FRAMEBUFFER                  0x8d40

extern void glAttachShader(GLuint program, GLuint shader);
extern void glBindFramebuffer(GLenum target, GLuint framebuffer);
extern void glBindTexture(GLenum target, GLuint texture);
extern GLenum glCheckFramebufferStatus(GLenum target);
extern void glCompileShader(GLuint shader);
extern GLuint glCreateProgram(void);
extern GLuint glCreateShader(GLenum type);
extern void glDeleteTextures(GLsizei n, const GLuint *textures);
extern void glDrawArrays(GLenum mode, GLint first, GLsizei count);
extern void glFramebufferTexture2D(GLenum target, GLenum attachment, GLenum textarget, GLuint texture, GLint level);
extern void glGenFramebuffers(GLsizei n, GLuint *framebuffers);
extern void glGenTextures(GLsizei n, GLuint *textures);
extern GLenum glGetError(void);
extern void glGetProgramiv(GLuint program, GLenum name, GLint *value);
extern void glGetShaderInfoLog(GLuint shader, GLsizei size, GLsizei *length, GLchar *log);
extern GLint glGetUniformLocation(GLuint program, const GLchar *name);
extern void glLinkProgram(GLuint program);
extern void glPixelStorei(GLenum name, GLint value);
extern void glReadPixels(GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLenum type, void *pixels);
extern void glShaderSource(GLuint shader, GLsizei count, const GLchar *const *text, const GLint *length);
extern void glTexImage2D(GLenum target, GLint level, GLint internal, GLsizei width, GLsizei height, GLint border, GLenum format,
    GLenum type, const void *pixels);
extern void glTexParameteri(GLenum target, GLenum name, GLint value);
extern void glUniform1i(GLint location, GLint value);
extern void glUniform2f(GLint location, GLfloat x, GLfloat y);
extern void glUniform3f(GLint location, GLfloat x, GLfloat y, GLfloat z);
extern void glUniform4f(GLint location, GLfloat x, GLfloat y, GLfloat z, GLfloat w);
extern void glUseProgram(GLuint program);
extern void glViewport(GLint x, GLint y, GLsizei width, GLsizei height);

#define COPY_LEFT               1u      /* CoreAnimation's flags: the picture turned over from left to right, */
#define COPY_OVER               2u      /* ... upside down, */
#define COPY_TURNED             4u      /* ... and then turned by a quarter, clockwise */
#define COPY_NEAREST            0x200u
#define COPY_FIT                0x4000u /* all of it, as wide as high, in the middle */

enum { MAKE_PIXELS, MAKE_LIGHT, MAKE_COLOUR };

/* One triangle over everything; a pixel's place is the place in memory, row by row from the top, on both sides. */
static const char vertex_text[] =
    "#version 300 es\n"
    "void main() {\n"
    "  gl_Position = vec4(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0, 0.0, 1.0);\n"
    "}\n";

static const char fragment_text[] =
    "#version 300 es\n"
    "precision highp float;\n"
    "precision highp int;\n"
    "uniform highp sampler2D picture;\n"
    "uniform int make, turn;\n"
    "uniform vec4 part;\n"                      /* of the picture, what is taken: from, size (0 to 1) */
    "uniform vec4 place;\n"                     /* where it goes: from, size, in the other's pixels */
    "uniform vec3 weight;\n"                    /* how light red, green and blue are */
    "uniform vec4 range;\n"                     /* light: least, how much; colour: how much for blue, for red */
    "out vec4 result;\n"
    "vec3 at(vec2 where) {\n"
    "  vec2 p = (where - place.xy) / place.zw;\n"
    "  if (p.x < 0.0 || p.y < 0.0 || p.x > 1.0 || p.y > 1.0) return vec3(0.0);\n"
    "  if ((turn & 4) != 0) p = vec2(p.y, 1.0 - p.x);\n"
    "  if ((turn & 1) != 0) p.x = 1.0 - p.x;\n"
    "  if ((turn & 2) != 0) p.y = 1.0 - p.y;\n"
    "  return texture(picture, part.xy + p * part.zw).rgb;\n"
    "}\n"
    "float light(vec2 where) {\n"
    "  return range.x + range.y * dot(at(where), weight);\n"
    "}\n"
    "vec2 colour(vec2 where) {\n"
    "  vec3 c = at(where);\n"
    "  float y = dot(c, weight);\n"
    "  return vec2(128.0 / 255.0) + vec2((c.b - y) * range.z, (c.r - y) * range.w);\n"
    "}\n"
    "void main() {\n"
    "  vec2 p = floor(gl_FragCoord.xy);\n"
    "  if (make == 1) {\n"
    "    vec2 q = vec2(p.x * 4.0 + 0.5, p.y + 0.5);\n"
    "    result = vec4(light(q), light(q + vec2(1.0, 0.0)), light(q + vec2(2.0, 0.0)), light(q + vec2(3.0, 0.0)));\n"
    "  } else if (make == 2) {\n"
    "    vec2 q = p * vec2(4.0, 2.0) + 1.0;\n"  /* (between four pixels: their mean) */
    "    result = vec4(colour(q), colour(q + vec2(2.0, 0.0)));\n"
    "  } else {\n"
    "    result = vec4(at(p + 0.5).bgr, 1.0);\n"
    "  }\n"
    "}\n";

static struct {
	pthread_mutex_t lock;
	struct poplar_gl *gl;
	bool tried;
	GLuint program, framebuffer, sheet[2];  /* what is drawn into, for each plane */
	GLsizei width[2], height[2];
	GLint make, turn, part, place, weight, range;
	unsigned copies, failures;
	uint64_t drawing, longest;              /* us */
} copier = { .lock = PTHREAD_MUTEX_INITIALIZER };

static uint64_t
copy_us(void)
{
	static mach_timebase_info_data_t base;

	if (base.denom == 0) {
		mach_timebase_info(&base);
	}
	return mach_absolute_time() * base.numer / base.denom / 1000;
}

static bool
copier_make(void)
{
	const GLchar *const texts[2] = { vertex_text, fragment_text };
	char said[300] = "";
	GLint good = 0;

	copier.program = glCreateProgram();
	for (unsigned i = 0; i < 2; i++) {
		GLuint shader = glCreateShader(i == 0 ? GL_VERTEX_SHADER : GL_FRAGMENT_SHADER);

		glShaderSource(shader, 1, &texts[i], NULL);
		glCompileShader(shader);
		glGetShaderInfoLog(shader, (GLsizei)(sizeof(said) - strlen(said)), NULL, said + strlen(said));
		glAttachShader(copier.program, shader);
	}
	glLinkProgram(copier.program);
	glGetProgramiv(copier.program, GL_LINK_STATUS, &good);
	copier.make = glGetUniformLocation(copier.program, "make");
	copier.turn = glGetUniformLocation(copier.program, "turn");
	copier.part = glGetUniformLocation(copier.program, "part");
	copier.place = glGetUniformLocation(copier.program, "place");
	copier.weight = glGetUniformLocation(copier.program, "weight");
	copier.range = glGetUniformLocation(copier.program, "range");
	glGenFramebuffers(1, &copier.framebuffer);
	fprintf(stderr, "poplar-why: [10C.64] screen copy: its program is %s %s\n", good ? "made" : "NOT MADE", said);
	return good;
}

/* One plane of `picture': drawn, and read into the surface's memory, whose rows are `row' bytes long. */
static bool
copy_plane(GLuint picture, unsigned plane, int make, GLsizei width, GLsizei height, uint8_t *to, size_t row)
{
	if (to == NULL || width <= 0 || height <= 0 || row % 4 != 0 || row < (size_t)width * 4) {
		return false;
	}
	glBindFramebuffer(GL_FRAMEBUFFER, copier.framebuffer);
	if (copier.sheet[plane] == 0 || copier.width[plane] != width || copier.height[plane] != height) {
		if (copier.sheet[plane] != 0) {
			glDeleteTextures(1, &copier.sheet[plane]);
		}
		glGenTextures(1, &copier.sheet[plane]);
		glBindTexture(GL_TEXTURE_2D, copier.sheet[plane]);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		copier.width[plane] = width;
		copier.height[plane] = height;
	}
	glBindTexture(GL_TEXTURE_2D, picture);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, copier.sheet[plane], 0);
	if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
		return false;
	}
	glViewport(0, 0, width, height);
	glUniform1i(copier.make, make);
	glDrawArrays(GL_TRIANGLES, 0, 3);
	glPixelStorei(GL_PACK_ALIGNMENT, 4);
	glPixelStorei(GL_PACK_ROW_LENGTH, (GLint)(row / 4));
	glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, to);
	return glGetError() == 0;
}

/* The numbers that make a video's light and colour of red, green and blue: BT.709, or BT.601 where the surface says so. */
static void
colours_set(IOSurfaceRef to, bool full)
{
	CFTypeRef matrix = IOSurfaceCopyValue(to, CFSTR("CVImageBufferYCbCrMatrix"));
	const bool old = matrix != NULL && CFEqual(matrix, CFSTR("ITU_R_601_4"));
	const float red = old ? 0.299f : 0.2126f, blue = old ? 0.114f : 0.0722f, most = full ? 1.0f : 224.0f / 255.0f;

	if (matrix != NULL) {
		CFRelease(matrix);
	}
	glUniform3f(copier.weight, red, 1.0f - red - blue, blue);
	glUniform4f(copier.range, full ? 0.0f : 16.0f / 255.0f, full ? 1.0f : 219.0f / 255.0f, most / (2.0f * (1.0f - blue)),
	    most / (2.0f * (1.0f - red)));
}

static const char *
copy_now(IOSurfaceRef from, IOSurfaceRef to, uint32_t flags, const double *part)
{
	const uint32_t kind = IOSurfaceGetPixelFormat(to);
	const bool video = kind == '420v' || kind == '420f';
	const size_t width = IOSurfaceGetWidth(to), height = IOSurfaceGetHeight(to);
	const float across = (float)IOSurfaceGetWidth(from), down = (float)IOSurfaceGetHeight(from);
	float x = 0, y = 0, w = (float)width, h = (float)height, wide = part != NULL ? (float)part[2] : across, high = part != NULL ? (float)part[3] : down;
	const char *wrong = NULL;
	GLuint picture = 0;

	if ((!video && kind != 'BGRA') || (video && IOSurfaceGetPlaneCount(to) != 2)) {
		return "NOT A KIND THAT CAN BE MADE";
	}
	if (width == 0 || height == 0 || width > 4096 || height > 4096 || !(across > 0) || !(down > 0) || !(wide > 0) || !(high > 0)) {
		return "NO SIZE";
	}
	if (copier.program == 0 && !copier_make()) {
		return "NO PROGRAM";
	}
	glUseProgram(copier.program);
	while (glGetError() != 0) {
	}
	glGenTextures(1, &picture);
	glBindTexture(GL_TEXTURE_2D, picture);
	if (!poplar_gl_surface_texture(copier.gl, IOSurfaceGetID(from))) {
		glDeleteTextures(1, &picture);
		return "THE GPU CANNOT READ THE PICTURE";
	}
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, (flags & COPY_NEAREST) != 0 ? GL_NEAREST : GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, (flags & COPY_NEAREST) != 0 ? GL_NEAREST : GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	if ((flags & COPY_FIT) != 0) {
		const float a = (flags & COPY_TURNED) != 0 ? high : wide, b = (flags & COPY_TURNED) != 0 ? wide : high;
		const float times = w / a < h / b ? w / a : h / b;

		x = (float)(int)((w - a * times) / 2);
		y = (float)(int)((h - b * times) / 2);
		w = a * times;
		h = b * times;
	}
	glUniform1i(copier.turn, (GLint)(flags & 7));
	glUniform4f(copier.part, part != NULL ? (float)part[0] / across : 0, part != NULL ? (float)part[1] / down : 0, wide / across, high / down);
	glUniform4f(copier.place, x, y, w, h);
	colours_set(to, kind == '420f');

	if (IOSurfaceLock(to, 0, NULL) != 0) {
		wrong = "ITS MEMORY CANNOT BE HAD";
	} else {
		bool good;

		if (video) {
			good = copy_plane(picture, 0, MAKE_LIGHT, (GLsizei)(width + 3) / 4, (GLsizei)height, IOSurfaceGetBaseAddressOfPlane(to, 0),
			    IOSurfaceGetBytesPerRowOfPlane(to, 0)) &&
			    copy_plane(picture, 1, MAKE_COLOUR, (GLsizei)(width + 3) / 4, (GLsizei)(height + 1) / 2, IOSurfaceGetBaseAddressOfPlane(to, 1),
			    IOSurfaceGetBytesPerRowOfPlane(to, 1));
		} else {
			good = copy_plane(picture, 0, MAKE_PIXELS, (GLsizei)width, (GLsizei)height, IOSurfaceGetBaseAddress(to), IOSurfaceGetBytesPerRow(to));
		}
		IOSurfaceUnlock(to, 0, NULL);
		wrong = good ? NULL : "NOT DRAWN OR NOT READ";
	}
	glBindTexture(GL_TEXTURE_2D, 0);
	glDeleteTextures(1, &picture);
	return wrong;
}

/*
 * What `from' shows, into `to'; `part': only that of it, left, top, width, height. false: nothing was copied. Everything is waited for,
 * as whoever gets the surface reads it at once.
 */
__attribute__((visibility("default"))) bool
poplar_screen_copy(IOSurfaceRef from, IOSurfaceRef to, uint32_t flags, const double *part)
{
	const uint64_t began = copy_us();
	const char *wrong = "NO CONTEXT";

	if (from == NULL || to == NULL) {
		return false;
	}
	pthread_mutex_lock(&copier.lock);
	if (!copier.tried) {
		copier.tried = true;
		copier.gl = poplar_gl_create(3);
	}
	if (copier.gl != NULL && poplar_gl_make_current(copier.gl)) {
		wrong = copy_now(from, to, flags, part);
		poplar_gl_make_current(NULL);
	}
	poplar_eagl_left();
	const uint64_t took = copy_us() - began;
	const unsigned n = wrong == NULL ? ++copier.copies : ++copier.failures;
	copier.drawing += took;
	copier.longest = took > copier.longest ? took : copier.longest;
	if (n <= 4 || n % 300 == 0) {
		const uint32_t kind = IOSurfaceGetPixelFormat(to);
		fprintf(stderr, "poplar-why: [10C.64] screen copy %u: %zux%zu to %zux%zu %c%c%c%c, flags %#x%s: %s, %llu us; all %llu ms, longest %llu us, "
		    "%u failed\n", n, IOSurfaceGetWidth(from), IOSurfaceGetHeight(from), IOSurfaceGetWidth(to), IOSurfaceGetHeight(to), (char)(kind >> 24),
		    (char)(kind >> 16), (char)(kind >> 8), (char)kind, flags, part != NULL ? ", a part" : "", wrong != NULL ? wrong : "done",
		    (unsigned long long)took, (unsigned long long)(copier.drawing / 1000), (unsigned long long)copier.longest, copier.failures);
	}
	pthread_mutex_unlock(&copier.lock);
	return wrong == NULL;
}
