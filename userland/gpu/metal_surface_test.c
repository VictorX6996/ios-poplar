#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurfaceRef.h>
#include <OpenGLES/ES3/gl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef void *OSMesaContext;
extern OSMesaContext OSMesaCreateContextAttribs(const int *, OSMesaContext);
extern unsigned char OSMesaMakeCurrent(OSMesaContext, void *, unsigned, int, int);
extern void OSMesaDestroyContext(OSMesaContext);
extern void (*OSMesaGetProcAddress(const char *))(void);

int
metal_surface_test(void)
{
	const int attributes[] = { 0x22, GL_RGBA, 0x33, 0x38, 0x36, 3, 0x37, 0, 0 };
	uint8_t framebuffer[64 * 64 * 4];
	OSMesaContext context = OSMesaCreateContextAttribs(attributes, NULL);
	IOSurfaceRef surface = NULL;
	int result = 1;
	const char *step = "context";
	if (!context || !OSMesaMakeCurrent(context, framebuffer, GL_UNSIGNED_BYTE, 64, 64))
		goto out;
	const char *renderer = (const char *)glGetString(GL_RENDERER);
	step = "FD540 selection";
	if (!renderer || strcmp(renderer, "FD540")) goto out;

	step = "IOSurface allocation";
	const CFStringRef keys[] = { CFSTR("IOSurfaceWidth"), CFSTR("IOSurfaceHeight"),
	    CFSTR("IOSurfaceBytesPerElement"), CFSTR("IOSurfaceBytesPerRow"), CFSTR("IOSurfacePixelFormat") };
	const int values[] = { 64, 64, 4, 256, 0x42475241 };
	CFMutableDictionaryRef props = CFDictionaryCreateMutable(NULL, 0,
	    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	if (!props) goto out;
	for (unsigned i = 0; i < sizeof(values)/sizeof(values[0]); i++) {
		CFNumberRef number = CFNumberCreate(NULL, kCFNumberIntType, &values[i]);
		if (!number) {
			CFRelease(props);
			goto out;
		}
		CFDictionarySetValue(props, keys[i], number);
		CFRelease(number);
	}
	surface = IOSurfaceCreate(props);
	CFRelease(props);
	if (!surface || IOSurfaceLock(surface, 0, NULL)) goto out;
	memset(IOSurfaceGetBaseAddress(surface), 0x55, IOSurfaceGetBytesPerRow(surface) * 64);
	if (IOSurfaceUnlock(surface, 0, NULL)) goto out;

	step = "IOSurface GPU import";
	void (*import)(GLenum, void *) = (void (*)(GLenum, void *))OSMesaGetProcAddress("glEGLImageTargetTexture2DOES");
	if (!import) goto out;
	GLuint tex, fbo;
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	import(GL_TEXTURE_2D, (void *)(uintptr_t)IOSurfaceGetID(surface));
	if (glGetError() != GL_NO_ERROR) goto out;
	glGenFramebuffers(1, &fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
	if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) goto out;
	uint8_t before[4] = {0};
	step = "CPU to imported texture";
	glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, before);
	if (memcmp(before, (uint8_t[]){0x55, 0x55, 0x55, 0x55}, sizeof(before))) goto out;
	glClearColor(1, 0, 0, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	step = "GPU fence";
	GLsync fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
	if (!fence) goto out;
	GLenum wait = glClientWaitSync(fence, GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ull);
	glDeleteSync(fence);
	if (wait != GL_ALREADY_SIGNALED && wait != GL_CONDITION_SATISFIED) goto out;
	step = "GPU to IOSurface CPU read";
	if (IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL)) goto out;
	const uint8_t *pixel = (const uint8_t *)IOSurfaceGetBaseAddress(surface) +
	    32 * IOSurfaceGetBytesPerRow(surface) + 32 * 4;
	bool match = !memcmp(pixel, (uint8_t[]){0, 0, 255, 255}, 4);
	if (!IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL) && match) result = 0;
out:
	if (context) OSMesaDestroyContext(context);
	if (surface) CFRelease(surface);
	if (!result) fprintf(stderr, "STAGE10A: IOSurface PASS FD540\n");
	else fprintf(stderr, "STAGE10A: IOSurface FAIL at %s\n", step);
	return result;
}
