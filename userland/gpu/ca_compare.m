/*
 * gl_test --ca gl, then gl_test --ca metal (Stage 10C.49; boot argument "cart", see late_tests_thread() in poplar_inject.c):
 * what would the screen cost if CoreAnimation drew it with Metal?
 *
 * CoreAnimation draws the same layers into a surface of memory, never shown, once with its OpenGL ES renderer
 * (libpoplar-gl, what backboardd draws the screen with) and once with its Metal renderer (PoplarMetal), each in a
 * process of its own. For every scene: the first picture, which has the shaders to compile, and the middle one of
 * those that follow -- how long the processor worked on it, and how long the GPU was then waited for. The first
 * process leaves its pictures in /tmp; the second compares its own with them and takes them away.
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include <IOSurface/IOSurfaceRef.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

int ca_compare(const char *way);

#define WIDTH   750
#define HEIGHT  1334
#define ROW     3072            /* bytes: what the GPU can step by */
#define FRAMES  24
#define WARM    4               /* of these, not counted */

/* the places in EAGLContext's table (eagl_slots.txt) */
enum {
	GL_BIND_TEXTURE = 0x30, GL_FINISH = 0x2d0, GL_GEN_TEXTURES = 0x318, GL_VIEWPORT = 0xa80,
	GL_BIND_FRAMEBUFFER = 0x1508, GL_GEN_FRAMEBUFFERS = 0x1518, GL_CHECK_FRAMEBUFFER = 0x1520,
	GL_FRAMEBUFFER_TEXTURE = 0x1530,
};
#define TEXTURE_2D      0x0de1
#define FRAMEBUFFER     0x8d40
#define COLOR0          0x8ce0
#define COMPLETE        0x8cd5
#define GL(table, slot) (*(void **)((char *)(table) + (slot)))

static const char *way_name;

/* one line, one write: the kernel keeps lines that begin so (bsd/dev/mem.c) */
static void
say(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void
say(const char *format, ...)
{
	char line[400];
	int at = snprintf(line, sizeof(line), "poplar-why: [10C.51] %s: ", way_name);
	va_list list;

	va_start(list, format);
	at += vsnprintf(line + at, sizeof(line) - (size_t)at, format, list);
	va_end(list);
	if (at > (int)sizeof(line) - 2) {
		at = sizeof(line) - 2;
	}
	line[at++] = '\n';
	(void)write(STDERR_FILENO, line, (size_t)at);
}

static uint64_t
clock_us(clockid_t which)
{
	return clock_gettime_nsec_np(which) / 1000;
}

/* ---- the layers ----------------------------------------------------------------------------------- */

static CGColorRef
color(CGFloat red, CGFloat green, CGFloat blue, CGFloat alpha)
{
	CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
	CGColorRef made = CGColorCreate(space, (CGFloat[]){ red, green, blue, alpha });

	CGColorSpaceRelease(space);
	return (CGColorRef)CFAutorelease(made);
}

/* A picture that is the same in both processes: a slope of colours, with a grain when it is the wallpaper's. */
static id
picture(unsigned width, unsigned height, unsigned seed, bool grain, bool letters)
{
	CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
	CGContextRef context = CGBitmapContextCreate(NULL, width, height, 8, width * 4, space,
	    kCGImageAlphaPremultipliedFirst | (CGBitmapInfo)kCGBitmapByteOrder32Little);
	uint8_t *pixels = CGBitmapContextGetData(context);
	uint32_t noise = seed * 2654435761u + 1;

	for (unsigned y = 0; y < height; y++) {
		for (unsigned x = 0; x < width; x++) {
			uint8_t *pixel = pixels + (y * width + x) * 4;

			noise = noise * 1664525 + 1013904223;
			unsigned add = grain ? noise >> 29 : 0;
			if (letters) {
				/* strokes with soft edges, as text has: white, more or less of it */
				unsigned stroke = (x * 7 + seed * 13) % 23, alpha = y < 3 || y + 3 > height ? 0 : stroke < 8 ? 255 :
				    stroke < 11 ? 120 : 0;
				pixel[0] = pixel[1] = pixel[2] = pixel[3] = (uint8_t)alpha;
			} else {
				pixel[0] = (uint8_t)(40 + (x * 150 / width + seed * 37) % 200 + add);
				pixel[1] = (uint8_t)(30 + (y * 170 / height + seed * 71) % 200 + add);
				pixel[2] = (uint8_t)(20 + ((x + y) * 160 / (width + height) + seed * 113) % 200 + add);
				pixel[3] = 255;
			}
		}
	}
	CGImageRef image = CGBitmapContextCreateImage(context);
	CGContextRelease(context);
	CGColorSpaceRelease(space);
	return [(id)image autorelease];
}

static CALayer *
box(CALayer *in, CGFloat x, CGFloat y, CGFloat width, CGFloat height)
{
	CALayer *layer = [CALayer layer];

	layer.frame = CGRectMake(x, y, width, height);
	[in addSublayer:layer];
	return layer;
}

static id
filter(NSString *type, NSString *key, id value)
{
	id made = ((id (*)(id, SEL, id))objc_msgSend)((id)objc_getClass("CAFilter"), sel_registerName("filterWithType:"), type);

	[made setValue:value forKey:key];
	return made;
}

/* `layer` shows what is under it, blurred, as docks, folders and menus do */
static void
blurred(CALayer *in, CGFloat x, CGFloat y, CGFloat width, CGFloat height, CGFloat corner)
{
	Class backdrop = objc_getClass("CABackdropLayer");
	CALayer *layer = [backdrop layer];

	if (layer == nil) {
		say("there is no CABackdropLayer");
		return;
	}
	layer.frame = CGRectMake(x, y, width, height);
	layer.cornerRadius = corner;
	layer.masksToBounds = YES;
	[layer setValue:@0.25 forKey:@"scale"];
	layer.filters = @[ filter(@"gaussianBlur", @"inputRadius", @30), filter(@"colorSaturate", @"inputAmount", @1.8) ];
	[in addSublayer:layer];
}

static void
icons(CALayer *in, bool corners, bool labels)
{
	for (unsigned i = 0; i < 24; i++) {
		CGFloat x = 54 + (i % 4) * 174, y = 60 + (i / 4) * 176;
		CALayer *icon = box(in, x, y, 120, 120);

		icon.contents = picture(120, 120, i + 1, false, false);
		if (corners) {
			icon.cornerRadius = 27;
			icon.cornerCurve = kCACornerCurveContinuous;
			icon.masksToBounds = YES;
		}
		if (labels) {
			box(in, x + 10, y + 128, 100, 22).contents = picture(100, 22, i, false, true);
		}
	}
}

static void
shadows(CALayer *in)
{
	for (unsigned i = 0; i < 3; i++) {
		CALayer *card = box(in, 75, 120 + i * 380, 600, 300);
		CGPathRef path = CGPathCreateWithRoundedRect(CGRectMake(0, 0, 600, 300), 40, 40, NULL);

		card.backgroundColor = color(0.95, 0.95, 0.97, 1);
		card.cornerRadius = 40;
		card.shadowOpacity = 0.5f;
		card.shadowRadius = 24;
		card.shadowOffset = CGSizeMake(0, 12);
		card.shadowColor = color(0, 0, 0, 1);
		card.shadowPath = path;
		CGPathRelease(path);
	}
}

/* folders: drawn as one, then shown at part of their strength */
static void
groups(CALayer *in)
{
	for (unsigned i = 0; i < 4; i++) {
		CALayer *folder = box(in, 60 + (i % 2) * 330, 200 + (i / 2) * 400, 300, 300);

		folder.backgroundColor = color(1, 1, 1, 0.35);
		folder.cornerRadius = 60;
		folder.masksToBounds = YES;
		folder.allowsGroupOpacity = YES;
		folder.opacity = 0.7f;
		for (unsigned j = 0; j < 9; j++) {
			CALayer *small = box(folder, 30 + (j % 3) * 84, 30 + (j / 3) * 84, 72, 72);

			small.contents = picture(72, 72, i * 9 + j, false, false);
			small.cornerRadius = 16;
			small.masksToBounds = YES;
		}
	}
}

static void
shapes(CALayer *in)
{
	CAGradientLayer *slope = [CAGradientLayer layer];
	slope.frame = CGRectMake(40, 60, 670, 400);
	slope.colors = @[ (id)color(0.9, 0.2, 0.3, 1), (id)color(0.2, 0.3, 0.9, 0.2) ];
	[in addSublayer:slope];
	for (unsigned i = 0; i < 6; i++) {
		CAShapeLayer *shape = [CAShapeLayer layer];
		CGMutablePathRef path = CGPathCreateMutable();

		CGPathMoveToPoint(path, NULL, 10, 100);
		CGPathAddCurveToPoint(path, NULL, 60, -60, 140, 260, 190, 100);
		CGPathAddLineToPoint(path, NULL, 100, 190);
		CGPathCloseSubpath(path);
		shape.frame = CGRectMake(50 + (i % 3) * 220, 560 + (i / 3) * 300, 200, 200);
		shape.path = path;
		shape.fillColor = color(0.1 * i, 0.8, 0.4, 0.8);
		shape.strokeColor = color(1, 1, 1, 1);
		shape.lineWidth = 6;
		CGPathRelease(path);
		[in addSublayer:shape];
	}
}

static const char *const scenes[] = { "wallpaper", "icons", "corners", "shadows", "groups", "shapes", "blur", "home" };
enum { SCENES = sizeof(scenes) / sizeof(scenes[0]) };

/* The scene's layers; what is returned is moved a little for every picture, as a page is by a finger. */
static CALayer *
scene(CALayer *root, unsigned which)
{
	CALayer *page;

	root.contents = picture(WIDTH, HEIGHT, 5, true, false);
	root.contentsGravity = kCAGravityResize;
	page = box(root, 0, 0, WIDTH, HEIGHT);
	switch (which) {
	case 1:
		icons(page, false, true);
		break;
	case 2:
		icons(page, true, true);
		break;
	case 3:
		shadows(page);
		break;
	case 4:
		groups(page);
		break;
	case 5:
		shapes(page);
		break;
	case 6:
		icons(page, false, false);
		blurred(root, 60, 300, 630, 700, 60);
		break;
	case 7:
		icons(page, true, true);
		groups(page);
		blurred(root, 20, 1130, 710, 184, 60);
		break;
	}
	return page;
}

/* ---- the two renderers ---------------------------------------------------------------------------- */

static IOSurfaceRef surface;

static struct {
	CARenderer *renderer;
	void **table;                   /* OpenGL ES: EAGLContext's functions, and ours to draw into */
	uint32_t framebuffer;
	id<MTLCommandQueue> queue;      /* Metal */
} draw;

static id
no_context(id self, SEL name)
{
	(void)self; (void)name;
	return nil;
}

static BOOL
any_context(id self, SEL name, id context)
{
	(void)self; (void)name; (void)context;
	return YES;
}

static bool
begin_gl(void)
{
	(void)dlopen("/System/Library/Frameworks/OpenGLES.framework/OpenGLES", RTLD_NOW | RTLD_GLOBAL);
	void *library = dlopen("/poplar/lib/libpoplar-gl.dylib", RTLD_NOW | RTLD_GLOBAL);
	void *inject = dlopen("/poplar/lib/libpoplar-inject.dylib", RTLD_NOW);
	void (*fixes)(void *) = inject ? (void (*)(void *))dlsym(inject, "poplar_gles_fixes") : NULL;
	Class class = objc_getClass("EAGLContext");

	if (library == NULL || fixes == NULL || class == Nil) {
		say("not possible: library %s, fixes %s, EAGLContext %s", library ? "found" : "MISSING", fixes ? "found" : "MISSING",
		    class ? "found" : "MISSING");
		return false;
	}
	fixes(library);
	/*
	 * CARenderer makes its context the current one around every picture. iOS's own +setCurrentContext: looks into
	 * the parts of the object that only its own -init fills; ours is always current.
	 */
	Method get = class_getClassMethod(class, sel_registerName("currentContext"));
	Method set = class_getClassMethod(class, sel_registerName("setCurrentContext:"));
	if (get == NULL || set == NULL) {
		say("not possible: EAGLContext has no current context");
		return false;
	}
	method_setImplementation(get, (IMP)no_context);
	method_setImplementation(set, (IMP)any_context);

	id context = ((id (*)(id, SEL, unsigned long, id))objc_msgSend)([class alloc],
	    sel_registerName("initWithAPI:properties:"), 3, nil);
	if (context == nil) {
		say("no OpenGL ES context");
		return false;
	}
	void **t = draw.table = ((void **(*)(id, SEL))objc_msgSend)(context, sel_registerName("getMacroContextPrivate"));
	uint32_t texture = 0;
	((void (*)(void *, int, uint32_t *))GL(t, GL_GEN_TEXTURES))(t[0], 1, &texture);
	((void (*)(void *, uint32_t, uint32_t))GL(t, GL_BIND_TEXTURE))(t[0], TEXTURE_2D, texture);
	BOOL attached = ((BOOL (*)(id, SEL, unsigned long, IOSurfaceRef, BOOL))objc_msgSend)(context,
	    sel_registerName("attachImage:toCoreSurface:invertedRender:"), TEXTURE_2D, surface, NO);
	((void (*)(void *, int, uint32_t *))GL(t, GL_GEN_FRAMEBUFFERS))(t[0], 1, &draw.framebuffer);
	((void (*)(void *, uint32_t, uint32_t))GL(t, GL_BIND_FRAMEBUFFER))(t[0], FRAMEBUFFER, draw.framebuffer);
	((void (*)(void *, uint32_t, uint32_t, uint32_t, uint32_t, int))GL(t, GL_FRAMEBUFFER_TEXTURE))(t[0], FRAMEBUFFER,
	    COLOR0, TEXTURE_2D, texture, 0);
	uint32_t status = ((uint32_t (*)(void *, uint32_t))GL(t, GL_CHECK_FRAMEBUFFER))(t[0], FRAMEBUFFER);
	((void (*)(void *, int, int, int, int))GL(t, GL_VIEWPORT))(t[0], 0, 0, WIDTH, HEIGHT);
	draw.renderer = ((id (*)(id, SEL, id, id))objc_msgSend)((id)[CARenderer class],
	    sel_registerName("rendererWithEAGLContext:options:"), context, nil);
	[draw.renderer retain];
	say("renderer %s, surface %s, framebuffer %#x", draw.renderer ? "made" : "NOT MADE", attached ? "attached" : "NOT ATTACHED",
	    status);
	return draw.renderer != nil && attached && status == COMPLETE;
}

static bool
begin_metal(void)
{
	id<MTLDevice> device = MTLCreateSystemDefaultDevice();
	MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
	    width:WIDTH height:HEIGHT mipmapped:NO];

	d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
	draw.queue = [device newCommandQueue];
	id<MTLTexture> texture = [device newTextureWithDescriptor:d iosurface:surface plane:0];
	if (texture != nil && draw.queue != nil) {
		draw.renderer = [[CARenderer rendererWithMTLTexture:texture
		    options:@{ kCARendererMetalCommandQueue : draw.queue }] retain];
	}
	say("device %s, queue %s, texture %s, renderer %s", device ? device.name.UTF8String : "MISSING", draw.queue ? "made" : "MISSING",
	    texture ? "made" : "NOT MADE", draw.renderer ? "made" : "NOT MADE");
	return draw.renderer != nil;
}

struct cost {
	uint64_t whole, wait, thread, process;   /* us */
};

static struct cost
one_picture(void)
{
	uint64_t began = clock_us(CLOCK_UPTIME_RAW), thread = clock_us(CLOCK_THREAD_CPUTIME_ID),
	    process = clock_us(CLOCK_PROCESS_CPUTIME_ID), drawn;

	[CATransaction flush];
	if (draw.table != NULL) {
		((void (*)(void *, uint32_t, uint32_t))GL(draw.table, GL_BIND_FRAMEBUFFER))(draw.table[0], FRAMEBUFFER, draw.framebuffer);
		((void (*)(void *, int, int, int, int))GL(draw.table, GL_VIEWPORT))(draw.table[0], 0, 0, WIDTH, HEIGHT);
	}
	[draw.renderer beginFrameAtTime:CACurrentMediaTime() timeStamp:NULL];
	[draw.renderer addUpdateRect:draw.renderer.bounds];
	[draw.renderer render];
	[draw.renderer endFrame];
	drawn = clock_us(CLOCK_UPTIME_RAW);
	if (draw.table != NULL) {
		((void (*)(void *))GL(draw.table, GL_FINISH))(draw.table[0]);
	} else {
		/* (a queue's command buffers end in their order: this one after the renderer's) */
		id<MTLCommandBuffer> last = [draw.queue commandBuffer];

		[last commit];
		[last waitUntilCompleted];
	}
	return (struct cost){
		.whole = clock_us(CLOCK_UPTIME_RAW) - began, .wait = clock_us(CLOCK_UPTIME_RAW) - drawn,
		.thread = clock_us(CLOCK_THREAD_CPUTIME_ID) - thread, .process = clock_us(CLOCK_PROCESS_CPUTIME_ID) - process,
	};
}

static int
smaller(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;

	return x < y ? -1 : x > y;
}

static uint64_t
middle(const struct cost *costs, size_t field)
{
	uint64_t values[FRAMES - WARM];

	for (unsigned i = 0; i < FRAMES - WARM; i++) {
		values[i] = *(const uint64_t *)((const char *)&costs[WARM + i] + field);
	}
	qsort(values, FRAMES - WARM, sizeof(values[0]), smaller);
	return values[(FRAMES - WARM) / 2];
}

/* ---- the pictures --------------------------------------------------------------------------------- */

static void
picture_file(char *path, size_t size, unsigned which)
{
	snprintf(path, size, "/tmp/.poplar_ca_%u", which);
}

/* How far `ours` is from `theirs`, whose rows may run the other way (OpenGL counts them from below). */
static void
differ(const uint8_t *ours, const uint8_t *theirs, bool turned, const char *name)
{
	unsigned some = 0, many = 0, most = 0, left = WIDTH, top = HEIGHT, right = 0, bottom = 0;
	uint64_t sum = 0;

	for (unsigned y = 0; y < HEIGHT; y++) {
		const uint8_t *a = ours + y * WIDTH * 4, *b = theirs + (turned ? HEIGHT - 1 - y : y) * WIDTH * 4;

		for (unsigned x = 0; x < WIDTH; x++, a += 4, b += 4) {
			unsigned worst = 0;

			for (unsigned i = 0; i < 3; i++) {
				unsigned d = (unsigned)abs(a[i] - b[i]);

				worst = d > worst ? d : worst;
			}
			sum += worst;
			some += worst > 2;
			most = worst > most ? worst : most;
			if (worst > 16) {
				many++;
				left = x < left ? x : left;
				right = x > right ? x : right;
				top = y < top ? y : top;
				bottom = y > bottom ? y : bottom;
			}
		}
	}
	say("%s against OpenGL%s: %u pixels of %u differ by more than 2, %u by more than 16, most %u, on average %llu.%02llu%s", name,
	    turned ? " turned over" : "", some, WIDTH * HEIGHT, many, most, sum / (WIDTH * HEIGHT),
	    sum * 100 / (WIDTH * HEIGHT) % 100, many ? "" : "; THE SAME PICTURE");
	if (many != 0) {
		say("%s: those lie in %u,%u to %u,%u; the middle of them: Metal %02x%02x%02x, OpenGL %02x%02x%02x", name, left, top, right,
		    bottom, ours[((top + bottom) / 2 * WIDTH + (left + right) / 2) * 4 + 2],
		    ours[((top + bottom) / 2 * WIDTH + (left + right) / 2) * 4 + 1], ours[((top + bottom) / 2 * WIDTH + (left + right) / 2) * 4],
		    theirs[((turned ? HEIGHT - 1 - (top + bottom) / 2 : (top + bottom) / 2) * WIDTH + (left + right) / 2) * 4 + 2],
		    theirs[((turned ? HEIGHT - 1 - (top + bottom) / 2 : (top + bottom) / 2) * WIDTH + (left + right) / 2) * 4 + 1],
		    theirs[((turned ? HEIGHT - 1 - (top + bottom) / 2 : (top + bottom) / 2) * WIDTH + (left + right) / 2) * 4]);
	}
}

/* the rows' order the two agree on best: the sum of differences of every 16th pixel */
static bool
is_turned(const uint8_t *ours, const uint8_t *theirs)
{
	uint64_t as_is = 0, turned = 0;

	for (unsigned y = 0; y < HEIGHT; y += 4) {
		for (unsigned x = 0; x < WIDTH * 4; x += 16) {
			as_is += (uint64_t)abs(ours[y * WIDTH * 4 + x] - theirs[y * WIDTH * 4 + x]);
			turned += (uint64_t)abs(ours[y * WIDTH * 4 + x] - theirs[(HEIGHT - 1 - y) * WIDTH * 4 + x]);
		}
	}
	return turned < as_is;
}

static void
keep_or_compare(unsigned which)
{
	size_t size = WIDTH * HEIGHT * 4;
	uint8_t *pixels = malloc(size), *other = malloc(size);
	char path[64];
	FILE *file;

	picture_file(path, sizeof(path), which);
	if (pixels == NULL || other == NULL || IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL) != 0) {
		say("%s: the picture cannot be read", scenes[which]);
		goto out;
	}
	uint64_t red = 0, green = 0, blue = 0;
	for (unsigned y = 0; y < HEIGHT; y++) {
		memcpy(pixels + y * WIDTH * 4, (const uint8_t *)IOSurfaceGetBaseAddress(surface) + y * IOSurfaceGetBytesPerRow(surface),
		    WIDTH * 4);
		for (unsigned x = 0; x < WIDTH; x++) {
			blue += pixels[(y * WIDTH + x) * 4];
			green += pixels[(y * WIDTH + x) * 4 + 1];
			red += pixels[(y * WIDTH + x) * 4 + 2];
		}
	}
	IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
	say("%s: the picture is %llu,%llu,%llu on average", scenes[which], red / (WIDTH * HEIGHT), green / (WIDTH * HEIGHT),
	    blue / (WIDTH * HEIGHT));
	file = fopen(path, draw.table != NULL ? "wb" : "rb");
	if (file == NULL) {
		say("%s: no picture of the other renderer's", scenes[which]);
		goto out;
	}
	if (draw.table != NULL) {
		if (fwrite(pixels, 1, size, file) != size) {
			say("%s: the picture was not written", scenes[which]);
		}
	} else if (fread(other, 1, size, file) == size) {
		differ(pixels, other, is_turned(pixels, other), scenes[which]);
	} else {
		say("%s: OpenGL's picture is cut short", scenes[which]);
	}
	fclose(file);
	if (draw.table == NULL) {
		unlink(path);
	}
out:
	free(pixels);
	free(other);
}

/* rwa_fetch_counts() of air_metal.h: what Metal's shaders read back of what they draw into, by copies. All 0 with OpenGL. */
struct copies {
	uint64_t made, kept, pixels;
};

static struct copies
count_copies(void)
{
	void *library = dlopen("/poplar/lib/libpoplar-metal-air.dylib", RTLD_NOW | RTLD_NOLOAD);
	void (*ask)(struct copies *) = library ? (void (*)(struct copies *))dlsym(library, "rwa_fetch_counts") : NULL;
	struct copies counts = { 0, 0, 0 };

	if (ask != NULL) {
		ask(&counts);
	}
	if (library != NULL) {
		dlclose(library);
	}
	return counts;
}

int
ca_compare(const char *way)
{
	bool metal = strcmp(way, "metal") == 0;

	way_name = metal ? "Metal" : "OpenGL";
	@autoreleasepool {
		surface = IOSurfaceCreate((CFDictionaryRef)@{
			(id)kIOSurfaceWidth : @WIDTH, (id)kIOSurfaceHeight : @HEIGHT, (id)kIOSurfaceBytesPerElement : @4,
			(id)kIOSurfaceBytesPerRow : @ROW, (id)kIOSurfacePixelFormat : @0x42475241 });
		if (surface == NULL) {
			say("no surface");
			return 1;
		}
		if (!(metal ? begin_metal() : begin_gl())) {
			return 1;
		}
	}
	for (unsigned which = 0; which < SCENES; which++) {
		@autoreleasepool {
			struct cost costs[FRAMES];
			CALayer *root = [CALayer layer], *page;

			/* named before it is drawn: if a scene ends the process, the log says which */
			say("%s: begins", scenes[which]);
			[CATransaction begin];
			[CATransaction setDisableActions:YES];
			root.frame = CGRectMake(0, 0, WIDTH, HEIGHT);
			page = scene(root, which);
			draw.renderer.layer = root;
			draw.renderer.bounds = root.bounds;
			[CATransaction commit];
			struct copies before = count_copies();
			for (unsigned i = 0; i < FRAMES; i++) {
				@autoreleasepool {
					[CATransaction begin];
					[CATransaction setDisableActions:YES];
					page.position = CGPointMake(WIDTH / 2 - (CGFloat)((FRAMES - 1 - i) * 6), HEIGHT / 2);
					[CATransaction commit];
					costs[i] = one_picture();
				}
			}
			say("%s: first %llu us (processor %llu), then %llu us: this thread %llu, the process %llu, waiting for the GPU %llu",
			    scenes[which], costs[0].whole, costs[0].process, middle(costs, offsetof(struct cost, whole)),
			    middle(costs, offsetof(struct cost, thread)), middle(costs, offsetof(struct cost, process)),
			    middle(costs, offsetof(struct cost, wait)));
			struct copies after = count_copies();
			if (after.made != before.made) {
				say("%s: read back in %u pictures: %llu copies of %llu pixels in all, %llu draws took the one before", scenes[which],
				    (unsigned)FRAMES, after.made - before.made, after.pixels - before.pixels, after.kept - before.kept);
			}
			keep_or_compare(which);
			draw.renderer.layer = nil;
			[CATransaction flush];
		}
	}
	say("done");
	return 0;
}
