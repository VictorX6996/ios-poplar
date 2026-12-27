/*
 * gl_test: standalone OpenGL ES 3.0 Adreno 540 smoke test for Sony Xperia XZ1 (poplar).
 *
 * Uses /poplar/lib/libOSMesa.8.dylib (Mesa 25.0.7 freedreno fd5 + softpipe fallback):
 *  - Creates an OSMESA_ES_PROFILE (3.0) context and logs GL_VENDOR / GL_RENDERER / GL_VERSION / GLSL.
 *  - Compiles a #version 300 es vertex + fragment shader, draws an RGB triangle into a 1080x1920 FBO,
 *    verifies 4 sample pixels via glReadPixels (red, green, blue corners + dark background),
 *  - Times N full-frame 1080x1920 draws (default 4, or argv[1]),
 *  - Optionally blits the rendered BGRA buffer once to the panel via PoplarGPU selector 0x7f
 *    unless --no-show is passed.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach_time.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct osmesa_context *OSMesaContext;
extern OSMesaContext OSMesaCreateContextAttribs(const int *attributes, OSMesaContext share);
extern unsigned char OSMesaMakeCurrent(OSMesaContext context, void *buffer, unsigned type, int width, int height);
extern void OSMesaDestroyContext(OSMesaContext context);

extern const unsigned char *glGetString(unsigned name);
extern unsigned glGetError(void);
extern void glGenTextures(int n, unsigned *names);
extern void glBindTexture(unsigned target, unsigned texture);
extern void glTexImage2D(unsigned target, int level, int internal, int width, int height, int border, unsigned format,
    unsigned type, const void *pixels);
extern void glTexParameteri(unsigned target, unsigned name, int value);
extern void glGenFramebuffers(int n, unsigned *names);
extern void glBindFramebuffer(unsigned target, unsigned framebuffer);
extern void glFramebufferTexture2D(unsigned target, unsigned attachment, unsigned textarget, unsigned texture, int level);
extern unsigned glCheckFramebufferStatus(unsigned target);
extern void glViewport(int x, int y, int width, int height);
extern void glClearColor(float red, float green, float blue, float alpha);
extern void glClear(unsigned mask);
extern unsigned glCreateShader(unsigned type);
extern void glShaderSource(unsigned shader, int count, const char *const *strings, const int *lengths);
extern void glCompileShader(unsigned shader);
extern void glGetShaderiv(unsigned shader, unsigned name, int *value);
extern void glGetShaderInfoLog(unsigned shader, int maxLength, int *length, char *infoLog);
extern unsigned glCreateProgram(void);
extern void glAttachShader(unsigned program, unsigned shader);
extern void glBindAttribLocation(unsigned program, unsigned index, const char *name);
extern void glLinkProgram(unsigned program);
extern void glGetProgramiv(unsigned program, unsigned name, int *value);
extern void glGetProgramInfoLog(unsigned program, int maxLength, int *length, char *infoLog);
extern void glUseProgram(unsigned program);
extern void glVertexAttribPointer(unsigned index, int size, unsigned type, unsigned char normalized, int stride,
    const void *pointer);
extern void glEnableVertexAttribArray(unsigned index);
extern void glDrawArrays(unsigned mode, int first, int count);
extern void glFinish(void);
extern void glReadPixels(int x, int y, int width, int height, unsigned format, unsigned type, void *pixels);

#define OSMESA_BGRA                     0x0001
#define OSMESA_RGBA                     0x1908
#define OSMESA_FORMAT                   0x22
#define OSMESA_DEPTH_BITS               0x30
#define OSMESA_STENCIL_BITS             0x31
#define OSMESA_PROFILE                  0x33
#define OSMESA_CONTEXT_MAJOR_VERSION    0x36
#define OSMESA_CONTEXT_MINOR_VERSION    0x37
#define OSMESA_ES_PROFILE               0x38

#define GL_TRIANGLES                    0x0004
#define GL_TEXTURE_2D                   0x0de1
#define GL_UNSIGNED_BYTE                0x1401
#define GL_FLOAT                        0x1406
#define GL_RGBA                         0x1908
#define GL_VENDOR                       0x1f00
#define GL_RENDERER                     0x1f01
#define GL_VERSION                      0x1f02
#define GL_NEAREST                      0x2600
#define GL_TEXTURE_MAG_FILTER           0x2800
#define GL_TEXTURE_MIN_FILTER           0x2801
#define GL_COLOR_BUFFER_BIT             0x4000
#define GL_BGRA_EXT                     0x80e1
#define GL_FRAGMENT_SHADER              0x8b30
#define GL_VERTEX_SHADER                0x8b31
#define GL_COMPILE_STATUS               0x8b81
#define GL_LINK_STATUS                  0x8b82
#define GL_SHADING_LANGUAGE_VERSION     0x8b8c
#define GL_FRAMEBUFFER_COMPLETE         0x8cd5
#define GL_COLOR_ATTACHMENT0            0x8ce0
#define GL_FRAMEBUFFER                  0x8d40

#define POPLAR_GPU_SHOW                 0x7f

struct poplar_show {
	uint64_t address;
	uint32_t width, height, row_bytes, pad;
};

static uint64_t
now_us(void)
{
	static mach_timebase_info_data_t base;

	if (base.denom == 0) {
		mach_timebase_info(&base);
	}
	return mach_absolute_time() * base.numer / base.denom / 1000;
}

static unsigned
compile_shader(unsigned type, const char *src)
{
	unsigned sh = glCreateShader(type);
	int ok = 0;

	glShaderSource(sh, 1, &src, NULL);
	glCompileShader(sh);
	glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char log[512] = "";
		glGetShaderInfoLog(sh, (int)sizeof(log), NULL, log);
		fprintf(stderr, "SWEET GLTEST: [d14c] shader 0x%x compile failed: %s\n", type, log);
		return 0;
	}
	return sh;
}

static io_connect_t
open_poplar_gpu(void)
{
	io_service_t svc = IOServiceGetMatchingService(0, IOServiceMatching("PoplarGPU"));
	io_connect_t conn = 0;

	if (svc == 0) {
		svc = IOServiceGetMatchingService(0, IOServiceMatching("RedwoodGPU"));
	}
	if (svc == 0) {
		return 0;
	}
	if (IOServiceOpen(svc, mach_task_self(), 0, &conn) != 0) {
		conn = 0;
	}
	IOObjectRelease(svc);
	return conn;
}

extern int OSMesaPoplarAIRTest(int argc, char **argv);
extern int metal_surface_test(void);
extern int metal_device_test(void);
extern int ca_compare(const char *way);           /* ca_compare.m */
extern int video_test(void);                      /* ../video/video_test.c */

static int
metal_bundle_test(void)
{
	CFURLRef url = CFURLCreateWithFileSystemPath(NULL,
	    CFSTR("/poplar/lib/PoplarMetal.bundle"), kCFURLPOSIXPathStyle, true);
	CFBundleRef bundle = url ? CFBundleCreate(NULL, url) : NULL;
	if (url) CFRelease(url);
	if (!bundle) {
		fprintf(stderr, "STAGE10B: PoplarMetal.bundle missing\n");
		return 1;
	}
	CFErrorRef error = NULL;
	if (!CFBundleLoadExecutableAndReturnError(bundle, &error)) {
		fprintf(stderr, "STAGE10B: PoplarMetal.bundle load failed code=%ld\n",
		    error ? (long)CFErrorGetCode(error) : -1L);
		if (error) CFRelease(error);
		CFRelease(bundle);
		return 1;
	}
	int (*probe)(void) = (int (*)(void))
	    CFBundleGetFunctionPointerForName(bundle, CFSTR("PoplarMetalProbe"));
	if (!probe) fprintf(stderr, "STAGE10B: PoplarMetalProbe export missing\n");
	int result = probe ? probe() : 1;
	CFRelease(bundle);
	return result;
}

int
main(int argc, char **argv)
{
	if (argc == 2 && !strcmp(argv[1], "--metal-device")) return metal_device_test();
	if (argc == 2 && !strcmp(argv[1], "--metal-bundle")) return metal_bundle_test();
	if (argc == 2 && !strcmp(argv[1], "--metal-render")) {
		char *args[] = { argv[0], "/poplar/lib/air/tri_flat_fs.bc", NULL };
		return OSMesaPoplarAIRTest(sizeof(args) / sizeof(args[0]) - 1, args);
	}
	if (argc == 2 && !strcmp(argv[1], "--metal-compute")) {
		char *args[] = { argv[0], "--zero", "--block", "16,1,1",
		    "/poplar/lib/air/fill_id.bc", NULL };
		return OSMesaPoplarAIRTest(sizeof(args) / sizeof(args[0]) - 1, args);
	}
	if (argc == 2 && !strcmp(argv[1], "--metal-surface")) return metal_surface_test();
	if (argc == 3 && !strcmp(argv[1], "--ca")) return ca_compare(argv[2]);
	if (argc == 2 && !strcmp(argv[1], "--video")) return video_test();
	static const int attribs[] = {
		OSMESA_FORMAT, OSMESA_BGRA,
		OSMESA_DEPTH_BITS, 24,
		OSMESA_STENCIL_BITS, 8,
		OSMESA_PROFILE, OSMESA_ES_PROFILE,
		OSMESA_CONTEXT_MAJOR_VERSION, 3,
		OSMESA_CONTEXT_MINOR_VERSION, 0,
		0
	};
	static const float verts[] = {
		/* x, y, r, g, b */
		-0.8f, -0.6f, 1.0f, 0.0f, 0.0f,
		 0.8f, -0.6f, 0.0f, 1.0f, 0.0f,
		 0.0f,  0.7f, 0.0f, 0.0f, 1.0f,
	};
	static unsigned char scratch[64 * 64 * 4];
	int frames = 4;
	int width = 1080;
	int height = 1920;
	bool show_panel = true;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--no-show") == 0) {
			show_panel = false;
		} else if (i == 1) {
			int v = atoi(argv[i]);
			if (v > 0 && v <= 120) {
				frames = v;
			}
		} else if (i == 2) {
			int v = atoi(argv[i]);
			if (v >= 64 && v <= 2436) {
				width = v;
			}
		} else if (i == 3) {
			int v = atoi(argv[i]);
			if (v >= 64 && v <= 2436) {
				height = v;
			}
		}
	}

	OSMesaContext ctx = OSMesaCreateContextAttribs(attribs, NULL);
	if (ctx == NULL || !OSMesaMakeCurrent(ctx, scratch, GL_UNSIGNED_BYTE, 64, 64)) {
		fprintf(stderr, "SWEET GLTEST: [d14c] FAIL: OSMesaCreateContextAttribs(ES 3.0) failed\n");
		return 1;
	}

	const char *vendor = (const char *)glGetString(GL_VENDOR);
	const char *renderer = (const char *)glGetString(GL_RENDERER);
	const char *version = (const char *)glGetString(GL_VERSION);
	const char *glsl = (const char *)glGetString(GL_SHADING_LANGUAGE_VERSION);
	fprintf(stderr, "SWEET GLTEST: [d14c] vendor='%s' renderer='%s' version='%s' glsl='%s'\n",
	    vendor ? vendor : "?", renderer ? renderer : "?",
	    version ? version : "?", glsl ? glsl : "?");

	unsigned tex = 0, fbo = 0;
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);

	glGenFramebuffers(1, &fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
	unsigned status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
	if (status != GL_FRAMEBUFFER_COMPLETE) {
		fprintf(stderr, "SWEET GLTEST: [d14c] FAIL: FBO incomplete (0x%x)\n", status);
		OSMesaDestroyContext(ctx);
		return 1;
	}

	unsigned vs = compile_shader(GL_VERTEX_SHADER,
	    "#version 300 es\n"
	    "in vec2 a_pos;\n"
	    "in vec3 a_col;\n"
	    "out vec3 v_col;\n"
	    "void main() { gl_Position = vec4(a_pos, 0.0, 1.0); v_col = a_col; }\n");
	unsigned fs = compile_shader(GL_FRAGMENT_SHADER,
	    "#version 300 es\n"
	    "precision mediump float;\n"
	    "in vec3 v_col;\n"
	    "out vec4 o_col;\n"
	    "void main() { o_col = vec4(v_col, 1.0); }\n");
	if (vs == 0 || fs == 0) {
		OSMesaDestroyContext(ctx);
		return 1;
	}

	unsigned prog = glCreateProgram();
	int linked = 0;
	glAttachShader(prog, vs);
	glAttachShader(prog, fs);
	glBindAttribLocation(prog, 0, "a_pos");
	glBindAttribLocation(prog, 1, "a_col");
	glLinkProgram(prog);
	glGetProgramiv(prog, GL_LINK_STATUS, &linked);
	if (!linked) {
		char log[512] = "";
		glGetProgramInfoLog(prog, (int)sizeof(log), NULL, log);
		fprintf(stderr, "SWEET GLTEST: [d14c] FAIL: program link failed: %s\n", log);
		OSMesaDestroyContext(ctx);
		return 1;
	}

	glUseProgram(prog);
	glViewport(0, 0, width, height);
	glClearColor(0.10f, 0.12f, 0.20f, 1.0f);
	glVertexAttribPointer(0, 2, GL_FLOAT, 0, 5 * (int)sizeof(float), verts);
	glVertexAttribPointer(1, 3, GL_FLOAT, 0, 5 * (int)sizeof(float), verts + 2);
	glEnableVertexAttribArray(0);
	glEnableVertexAttribArray(1);

	uint64_t t0 = now_us();
	for (int f = 0; f < frames; f++) {
		glClear(GL_COLOR_BUFFER_BIT);
		glDrawArrays(GL_TRIANGLES, 0, 3);
		glFinish();
	}
	uint64_t draw_us = now_us() - t0;

	size_t nbytes = (size_t)width * (size_t)height * 4;
	uint8_t *rgba = malloc(nbytes);
	uint8_t *bgra = malloc(nbytes);
	if (rgba == NULL || bgra == NULL) {
		fprintf(stderr, "SWEET GLTEST: [d14c] FAIL: malloc(%zu) failed\n", nbytes);
		free(rgba);
		free(bgra);
		OSMesaDestroyContext(ctx);
		return 1;
	}
	memset(rgba, 0x55, nbytes);
	uint64_t r0 = now_us();
	glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
	uint64_t read_us = now_us() - r0;
	unsigned gl_err = glGetError();

	unsigned coloured = 0;
	for (int y = 0; y < height; y++) {
		const uint8_t *src = rgba + (size_t)(height - 1 - y) * (size_t)width * 4;
		uint8_t *dst = bgra + (size_t)y * (size_t)width * 4;
		for (int x = 0; x < width; x++) {
			dst[4 * x + 0] = src[4 * x + 2];
			dst[4 * x + 1] = src[4 * x + 1];
			dst[4 * x + 2] = src[4 * x + 0];
			dst[4 * x + 3] = 255;
			if (src[4 * x + 0] > 60 || src[4 * x + 1] > 60 || src[4 * x + 2] > 60) {
				coloured++;
			}
		}
	}

	const uint8_t *bg = rgba + ((size_t)2 * (size_t)width + 2) * 4;
	const uint8_t *pr = rgba + ((size_t)(height * 22 / 100) * (size_t)width + (size_t)(width * 15 / 100)) * 4;
	const uint8_t *pg = rgba + ((size_t)(height * 22 / 100) * (size_t)width + (size_t)(width * 85 / 100)) * 4;
	const uint8_t *pb = rgba + ((size_t)(height * 80 / 100) * (size_t)width + (size_t)(width / 2)) * 4;
	unsigned pct = (unsigned)((uint64_t)coloured * 100 / ((uint64_t)width * (uint64_t)height));

	bool pixels_ok = (gl_err == 0) &&
	    (bg[0] < 45 && bg[1] < 45 && bg[2] > 35 && bg[2] < 75) &&
	    (pr[0] > 140 && pr[0] > pr[1] && pr[0] > pr[2]) &&
	    (pg[1] > 140 && pg[1] > pg[0] && pg[1] > pg[2]) &&
	    (pb[2] > 140 && pb[2] > pb[0] && pb[2] > pb[1]) &&
	    (pct >= 20 && pct <= 35);

	fprintf(stderr,
	    "SWEET GLTEST: [d14c] %s %dx%d x%d draw=%llu us (%.2f ms/frame) read=%llu us err=0x%x "
	    "bg=(%u,%u,%u,%u) red=(%u,%u,%u) grn=(%u,%u,%u) blu=(%u,%u,%u) lit=%u%%\n",
	    pixels_ok ? "PASS" : "FAIL",
	    width, height, frames,
	    (unsigned long long)draw_us, (double)draw_us / (1000.0 * (double)frames),
	    (unsigned long long)read_us, gl_err,
	    bg[0], bg[1], bg[2], bg[3],
	    pr[0], pr[1], pr[2],
	    pg[0], pg[1], pg[2],
	    pb[0], pb[1], pb[2],
	    pct);

	if (show_panel && pixels_ok) {
		io_connect_t conn = open_poplar_gpu();
		if (conn != 0) {
			struct poplar_show s = {
				.address = (uint64_t)(uintptr_t)bgra,
				.width = (uint32_t)width,
				.height = (uint32_t)height,
				.row_bytes = (uint32_t)width * 4,
				.pad = 0,
			};
			kern_return_t kr = IOConnectCallStructMethod(conn, POPLAR_GPU_SHOW, &s, sizeof(s), NULL, NULL);
			fprintf(stderr, "SWEET GLTEST: [d14c] panel blit 0x7f -> 0x%x\n", (unsigned)kr);
			IOObjectRelease(conn);
		} else {
			fprintf(stderr, "SWEET GLTEST: [d14c] panel blit skipped (no PoplarGPU connection)\n");
		}
	}

	free(rgba);
	free(bgra);
	OSMesaDestroyContext(ctx);
	return pixels_ok ? 0 : 1;
}
