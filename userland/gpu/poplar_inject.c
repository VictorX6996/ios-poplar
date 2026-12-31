/*
 * libpoplar-inject.dylib: injected into backboardd, containermanagerd, PosterBoard,
 * MediaRemoteUI and mediaserverd on Sony Xperia XZ1 (poplar / MSM8998 / Adreno 540, iOS 16.7.16).
 *
 * - containermanagerd: disables persona checks (+[MCMUserIdentityCache personasAreSupported]).
 * - PosterBoard: redirects Metal-only MercuryPoster hero wallpaper to CollectionsPoster
 *   with the device default wallpaper when matching selectors are present.
 * - locationd: refuses the FairPlay (Mescal) signer that waits on fairplayd for ever.
 * - replayd: writes down why a screen recording is not saved.
 * - dasd: ignores a widget budget date left behind by a boot that ran in 1970.
 * - backboardd: starts libEDR (EDRServerStartService) eagerly, hooks
 *   -[BLControl findBacklight] to retry -[BLControl findDisplays] on BLControl's
 *   _queue until CAWindowServer brings up CADisplay, waits for PoplarGPU (or
 *   RedwoodGPU), optionally launches /poplar/bin/gl_test once per boot when
 *   poplar_gltest=1 is in kern.bootargs, keeps AppleSoftwareRenderer when gl=0
 *   is in kern.bootargs, and otherwise loads /poplar/lib/libpoplar-gl.dylib and
 *   hooks CA::OGL::GLESContext function_supported / function_uniform vtable slots.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOSurface/IOSurfaceRef.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <execinfo.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <CoreMedia/CoreMedia.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/ucontext.h>
#include <sys/wait.h>
#include <syslog.h>
#include <unistd.h>

extern char **environ;

static const void *
get_shared_cache_range(size_t *length)
{
	typedef const void *(*cache_range_fn)(size_t *);
	cache_range_fn fn = (cache_range_fn)dlsym(RTLD_DEFAULT, "_dyld_get_shared_cache_range");
	return fn != NULL ? fn(length) : NULL;
}

#define POPLAR_GL               "/poplar/lib/libpoplar-gl.dylib"
#define POPLAR_GLTEST           "/poplar/bin/gl_test"
#define POPLAR_GLTEST_MARKER    "/tmp/.poplar_gltest_ran"
#define POPLAR_METAL_BUILD     "Stage 10B.5"

/* iPhone X iOS 16.7.16 (20H392) arm64 dyld shared cache addresses. */
#define CACHE_BASE              0x180000000UL
#define VT_GLES_CONTEXT         0x1d5b2f6e8UL
#define VSLOT(vtable, offset)   ((vtable) + 0x10 + (offset))
#define FN_FUNCTION_SUPPORTED   0x1884b2164UL
#define FN_FUNCTION_UNIFORM     0x1884b21acUL
#define FN_PERSONAS_SUPPORTED   0x1c4c699f8UL
#define VT_WINDOW_SURFACE       0x1d5b2cbe8UL   /* CA::WindowServer::IOSurface */
#define FN_COPY_IOSURFACE       0x18832aa6cUL

#define VS_METAL_BIND_IMAGE     0x1d5b301f0UL   /* CA::OGL::MetalContext's own slot of bind_image_impl() */
#define FN_METAL_BIND_IMAGE     0x18832dc24UL
#define METAL_LIMITS            0xa3cUL         /* in a MetalContext: bits, what its GPU can do */
#define METAL_YCBCR_WHOLE       0x14u           /* ... read a picture of two planes as one texture, of 8 bits (4) and more (16) */

#define VS_DISPLAY_OF           0x1d5b2adb0UL   /* what a renderer asks for the display it draws for; its slot, */
#define FN_DISPLAY_OF           0x1882ffe00UL
#define RA_TURNED               0x188347028UL   /* ... and where set_destination_iosurface()'s question returns to */
#define CA_SAY_DETACHING        0x1e1df772dUL   /* QuartzCore: CA_PRINT_DETACHING */
#define CA_SAY_WITH             0x1dcdfb2d0UL   /* ... its log goes to this function (format, arguments, what is at +0x10) */
#define CA_NO_GENERIC           0x1e1df7762UL   /* QuartzCore: not 0 = the generic Metal shader is not asked for */

static uintptr_t cache_slide;

static bool
bootarg_has(const char *args, const char *token)
{
	size_t tlen = strlen(token);
	const char *p = args;

	if (args == NULL || tlen == 0) {
		return false;
	}
	while (*p != '\0') {
		while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
			p++;
		}
		if (*p == '\0') {
			break;
		}
		const char *start = p;
		while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
			p++;
		}
		if ((size_t)(p - start) == tlen && memcmp(start, token, tlen) == 0) {
			return true;
		}
	}
	return false;
}

static void *
replace_virtual(const char *what, uintptr_t slot, uintptr_t expected, void *replacement)
{
	uintptr_t *entry = (uintptr_t *)(slot + cache_slide);
	vm_address_t page = (vm_address_t)entry & ~(vm_address_t)(vm_page_size - 1);
	void *original;

	if (*entry != expected + cache_slide) {
		fprintf(stderr, "poplar-inject: %s: slot holds %#lx, expected %#lx: left alone\n",
		    what, (unsigned long)(*entry - cache_slide), (unsigned long)expected);
		return NULL;
	}
	if (vm_protect(mach_task_self(), page, vm_page_size, FALSE,
	    VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
		fprintf(stderr, "poplar-inject: %s: vtable page not writable\n", what);
		return NULL;
	}
	original = (void *)*entry;
	*entry = (uintptr_t)replacement;
	vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ);
	return original;
}

static int (*orig_function_supported)(void *context);
static void (*gl_function_refused)(unsigned function);
static void (*orig_function_uniform)(void *context, unsigned index, size_t components, size_t count,
    const float *values);
static void (*gl_function_values)(void *context, unsigned function, unsigned index, size_t components, size_t count,
    const float *values);

static unsigned
context_function(void *context)
{
	return *(*(uint8_t **)((char *)context + 0x10) + 0x10);
}

static int
my_function_supported(void *context)
{
	static uint8_t said[256];
	int supported = orig_function_supported(context);
	unsigned function = context_function(context);

	if (!supported) {
		if (gl_function_refused != NULL) {
			gl_function_refused(function);
		}
		if (!said[function & 255]) {
			said[function & 255] = 1;
			fprintf(stderr, "poplar-inject: CoreAnimation GL renderer has no function %u\n", function);
		}
	}
	return supported;
}

static void
my_function_uniform(void *context, unsigned index, size_t components, size_t count, const float *values)
{
	gl_function_values(context, context_function(context), index, components, count, values);
	orig_function_uniform(context, index, components, count, values);
}

/*
 * Stage 10C.64: CA::WindowServer::IOSurface::copy_iosurface(), which only a display that mirrors another calls: the picture `from' into
 * this one, by Apple's scaler. This phone has none, and screen recording got no picture; libpoplar-gl's screen_copy.c does it instead.
 */
static bool (*screen_copy)(void *from, void *to, uint32_t flags, const double *part);

static bool
my_copy_iosurface(void *surface, void *from, uint32_t flags, uint32_t remap, const double *part, void *statistics, float edges)
{
	void *(*iosurface)(void *) = *(void *(**)(void *))(*(uint8_t **)surface + 0x98);

	(void)remap;
	(void)statistics;
	(void)edges;
	return from != NULL && screen_copy(from, iosurface(surface), flags, part);
}

static void
quartz_core_gles_fixes(void *lib)
{
	size_t length = 0;
	const void *cache = get_shared_cache_range(&length);

	if (cache == NULL || lib == NULL) {
		return;
	}
	cache_slide = (uintptr_t)cache - CACHE_BASE;
	gl_function_refused = (void (*)(unsigned))dlsym(lib, "poplar_gl_function_refused");
	gl_function_values = (void (*)(void *, unsigned, unsigned, size_t, size_t, const float *))dlsym(lib,
	    "poplar_gl_function_values");
	orig_function_supported = replace_virtual("function_supported", VSLOT(VT_GLES_CONTEXT, 0x378),
	    FN_FUNCTION_SUPPORTED, my_function_supported);
	if (gl_function_values != NULL) {
		orig_function_uniform = replace_virtual("function_uniform", VSLOT(VT_GLES_CONTEXT, 0x388),
		    FN_FUNCTION_UNIFORM, my_function_uniform);
	}
	screen_copy = (bool (*)(void *, void *, uint32_t, const double *))dlsym(lib, "poplar_screen_copy");
	const bool copies = screen_copy != NULL && replace_virtual("copy_iosurface", VSLOT(VT_WINDOW_SURFACE, 0xa0), FN_COPY_IOSURFACE,
	    my_copy_iosurface) != NULL;
	fprintf(stderr, "poplar-inject: GLESContext hooks: function_supported %s, function_uniform %s; [10C.64] screen copy %s\n",
	    orig_function_supported ? "on" : "OFF", orig_function_uniform ? "on" : "OFF", copies ? "on" : "OFF");
}

/*
 * Stage 10C.67, boot argument metal_ca=1: an experiment, CoreAnimation draws the whole screen with Metal and not with OpenGL ES.
 * It takes Metal if there is a device when backboardd starts, and our driver has one here only if POPLAR_METAL_CA says so
 * (metal_driver.m, rw_metal_wanted_here()). A file is written first, and one that is there means OpenGL and is taken away: so
 * the two take turns from start to start, and after a crash or a black screen the next start is OpenGL's.
 *
 * CoreAnimation draws a layer whose own shader is not ready with one that has every feature in it, which is more than this
 * phone can compile. With the byte at CA_NO_GENERIC set, it waits for the layer's own.
 */
/*
 * Stage 10C.68. CoreAnimation takes it from the GPU's family that a picture in luma and chroma can be read as one texture
 * (MTLPixelFormat 500 and up), which this one cannot: the wallpaper came out in the wrong colours. Without those bits it asks
 * for each plane and has its own shader put them together, as it does with OpenGL ES. Every picture comes through here first.
 */
static uint64_t (*orig_metal_bind_image)(void *context, uint64_t unit, void *texture, uint64_t flags, uint64_t smaller, uint64_t larger,
    float bias, uint64_t edge, float *scale, const char *label);

static uint64_t
my_metal_bind_image(void *context, uint64_t unit, void *texture, uint64_t flags, uint64_t smaller, uint64_t larger,
    float bias, uint64_t edge, float *scale, const char *label)
{
	uint32_t *limits = (uint32_t *)((uintptr_t)context + METAL_LIMITS);

	if (*limits & METAL_YCBCR_WHOLE) {
		fprintf(stderr, "poplar-why: [10C.68] pictures of two planes are read plane by plane (%#x)\n", *limits);
		*limits &= ~METAL_YCBCR_WHOLE;
	}
	return orig_metal_bind_image(context, unit, texture, flags, smaller, larger, bias, edge, scale, label);
}

/*
 * Stage 10C.86. When what is shown lies on its side (a video on the whole screen), CoreAnimation has the GPU take the
 * screen's picture as one that is turned, 2001x1125, which Apple's can and this one cannot: the picture stood still and the
 * processor copied for 30 to 45 ms. Where the screen's pictures are compressed it does not do that but turns what it draws
 * itself, as with OpenGL. It asks for the display first: without one, nothing is turned. Everyone else is told as before.
 * metal_turned=1: as before.
 */
static void *(*orig_display_of)(void *self);

__attribute__((noinline)) static void *
my_display_of(void *self)
{
	if ((uintptr_t)__builtin_return_address(0) == RA_TURNED + cache_slide) {
		return NULL;
	}
	return orig_display_of(self);
}

/*
 * Stage 10C.86: why does no video get a layer of the display's own, with nothing to draw for backboardd? CoreAnimation has a
 * word for each refusal. It is asked for one second in twenty, until enough different ones are known.
 */
#define DETACH_LINES    48

static pthread_mutex_t detach_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { const char *format, *why; uint32_t pixels; } detach_seen[DETACH_LINES];
static unsigned detach_lines, detach_asked;

static void
detach_say(const char *format, va_list args, void *context)
{
	va_list own;

	(void)context;
	if (format == NULL || strstr(format, "detach result") == NULL) {
		return;
	}
	va_copy(own, args);
	const uint32_t id = va_arg(own, uint32_t);
	const char *why = va_arg(own, const char *);
	va_end(own);
	IOSurfaceRef surface = id != 0 ? IOSurfaceLookup(id) : NULL;
	const uint32_t pixels = surface != NULL ? IOSurfaceGetPixelFormat(surface) : 0;
	const size_t width = surface != NULL ? IOSurfaceGetWidth(surface) : 0, height = surface != NULL ? IOSurfaceGetHeight(surface) : 0;

	if (surface != NULL) {
		CFRelease(surface);
	}
	pthread_mutex_lock(&detach_lock);
	unsigned i = 0;
	while (i < detach_lines && (detach_seen[i].format != format || detach_seen[i].why != why || detach_seen[i].pixels != pixels)) {
		i++;
	}
	detach_asked++;
	const bool say = i == detach_lines && i < DETACH_LINES;
	if (say) {
		detach_seen[i].format = format;
		detach_seen[i].why = why;
		detach_seen[i].pixels = pixels;
		detach_lines++;
	}
	pthread_mutex_unlock(&detach_lock);
	if (say) {
		fprintf(stderr, "poplar-why: [10C.86] own layer, %.9s surface %u %zux%zu %#x: %s\n", format, id, width, height, pixels,
		    why != NULL ? why : "?");
	}
}

static void *
detach_thread(void *arg)
{
	volatile uint8_t *wanted = (volatile uint8_t *)(CA_SAY_DETACHING + cache_slide);
	void (*volatile *with)(const char *, va_list, void *) = (void (*volatile *)(const char *, va_list, void *))(CA_SAY_WITH +
	    cache_slide);

	(void)arg;
	if (*with != NULL || *wanted != 0) {
		return NULL;            /* (somebody else's) */
	}
	for (unsigned turn = 1; turn <= 90; turn++) {
		sleep(19);
		*with = detach_say;
		*wanted = 1;
		sleep(1);
		*wanted = 0;
		*with = NULL;
		pthread_mutex_lock(&detach_lock);
		const unsigned lines = detach_lines, asked = detach_asked;
		pthread_mutex_unlock(&detach_lock);
		if (turn % 15 == 0 || lines == DETACH_LINES) {
			fprintf(stderr, "poplar-why: [10C.86] own layer: %u answers, %u different\n", asked, lines);
		}
		if (lines == DETACH_LINES) {
			break;
		}
	}
	return NULL;
}

static const char *const metal_turns[] = { "/private/var/tmp/.poplar_metal_ca", "/private/var/mobile/Library/Caches/.poplar_metal_ca" };

static void *
metal_steady_thread(void *arg)
{
	(void)arg;
	sleep(60);
	fprintf(stderr, "poplar-why: [10C.67] Metal: this backboardd has been there for 60 s\n");
	return NULL;
}

static void
metal_turn(const char *args)
{
	const unsigned places = sizeof(metal_turns) / sizeof(metal_turns[0]);
	unsigned there = 0, written = 0;
	pthread_t thread;

	unsetenv("POPLAR_METAL_CA");
	if (!bootarg_has(args, "metal_ca=1")) {
		return;
	}
	for (unsigned i = 0; i < places; i++) {
		if (access(metal_turns[i], F_OK) == 0) {
			there++;
			if (unlink(metal_turns[i]) != 0) {
				fprintf(stderr, "poplar-why: [10C.67] %s stays (errno %d): OpenGL from now on\n", metal_turns[i], errno);
			}
		}
	}
	if (there != 0) {
		fprintf(stderr, "poplar-why: [10C.67] the screen is drawn by OPENGL: the start before this one was Metal's\n");
		return;
	}
	if (orig_function_supported == NULL) {
		fprintf(stderr, "poplar-why: [10C.67] the screen is drawn by OPENGL: this is not the QuartzCore that is known\n");
		return;
	}
	for (unsigned i = 0; i < places; i++) {
		int fd = open(metal_turns[i], O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0644);

		if (fd < 0) {
			fprintf(stderr, "poplar-why: [10C.67] %s: errno %d\n", metal_turns[i], errno);
			continue;
		}
		/* (the phone may hang: it must be on the disk before) */
		written += write(fd, "1\n", 2) == 2 && (fcntl(fd, F_FULLFSYNC) == 0 || fsync(fd) == 0);
		close(fd);
	}
	if (written == 0) {
		fprintf(stderr, "poplar-why: [10C.67] the screen is drawn by OPENGL: there would be no way back from Metal\n");
		return;
	}
	volatile uint8_t *no_generic = (volatile uint8_t *)(CA_NO_GENERIC + cache_slide);
	const uint8_t was = *no_generic;
	*no_generic = 1;
	orig_metal_bind_image = (uint64_t (*)(void *, uint64_t, void *, uint64_t, uint64_t, uint64_t, float, uint64_t, float *,
	    const char *))replace_virtual("metal bind_image", VS_METAL_BIND_IMAGE, FN_METAL_BIND_IMAGE, my_metal_bind_image);
	if (!bootarg_has(args, "metal_turned=1")) {
		orig_display_of = (void *(*)(void *))replace_virtual("display of", VS_DISPLAY_OF, FN_DISPLAY_OF, my_display_of);
	}
	fprintf(stderr, "poplar-why: [10C.86] the screen's picture is %s\n", orig_display_of != NULL ? "never turned by the GPU" :
	    "turned as CoreAnimation likes");
	setenv("POPLAR_METAL_CA", "1", 1);
	fprintf(stderr, "poplar-why: [10C.67] THE SCREEN IS DRAWN BY METAL (generic shader switch %u -> 1); the next start is OpenGL's\n", was);
	if (pthread_create(&thread, NULL, metal_steady_thread, NULL) == 0) {
		pthread_detach(thread);
	}
	if (pthread_create(&thread, NULL, detach_thread, NULL) == 0) {
		pthread_detach(thread);
	}
}

/* for ca_compare.m, whose process has the same OpenGL ES renderer and nothing else of this */
__attribute__((visibility("default"))) void poplar_gles_fixes(void *lib);
void
poplar_gles_fixes(void *lib)
{
	quartz_core_gles_fixes(lib);
}

static void
poplar_where(const char *what, void *addr)
{
	Dl_info info;

	if (dladdr(addr, &info) && info.dli_fname != NULL) {
		fprintf(stderr, "poplar-crash: %s %p = %s+0x%lx (%s)\n", what, addr, info.dli_fname,
		    (unsigned long)((char *)addr - (char *)info.dli_fbase), info.dli_sname ? info.dli_sname : "?");
	} else {
		fprintf(stderr, "poplar-crash: %s %p (no image)\n", what, addr);
	}
}

static void
poplar_crash(int sig, siginfo_t *si, void *uc_)
{
	ucontext_t *uc = (ucontext_t *)uc_;
	void *frames[16];
	int n;

	fprintf(stderr, "poplar-crash: signal %d at address %p\n", sig, si ? si->si_addr : NULL);
	if (uc != NULL && uc->uc_mcontext != NULL) {
		if (sig == SIGBUS || sig == SIGSEGV) {
			const uint64_t *x = uc->uc_mcontext->__ss.__x;
			fprintf(stderr, "poplar-crash: [d14g16] audio registers x0=%#llx x1=%#llx x2=%#llx x19=%#llx x20=%#llx x21=%#llx x23=%#llx\n",
			    (unsigned long long)x[0], (unsigned long long)x[1], (unsigned long long)x[2],
			    (unsigned long long)x[19], (unsigned long long)x[20], (unsigned long long)x[21], (unsigned long long)x[23]);
			fprintf(stderr, "poplar-crash: [d14g14] store x3=%#llx x7=%#llx x9=%#llx x10=%#llx x11=%#llx stride=%u dst=%#llx\n",
			    (unsigned long long)x[3], (unsigned long long)x[7], (unsigned long long)x[9],
			    (unsigned long long)x[10], (unsigned long long)x[11], (unsigned)x[19],
			    (unsigned long long)(x[10] + x[3]));
		}
		poplar_where("pc", (void *)uc->uc_mcontext->__ss.__pc);
		poplar_where("lr", (void *)uc->uc_mcontext->__ss.__lr);
	}
	n = backtrace(frames, 16);
	for (int i = 0; i < n; i++) {
		poplar_where("bt", frames[i]);
	}
	signal(sig, SIG_DFL);
	raise(sig);
}

static void
poplar_crash_handlers(void)
{
	struct sigaction sa;
	int sigs[] = { SIGSEGV, SIGBUS, SIGABRT, SIGILL, SIGTRAP, SIGFPE };

	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = poplar_crash;
	sa.sa_flags = SA_SIGINFO;
	for (unsigned i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++) {
		sigaction(sigs[i], &sa, NULL);
	}
}

static BOOL
personas_are_supported(__unused id self, __unused SEL selector)
{
	return NO;
}

static void
container_manager_fixes(void)
{
	size_t length = 0;
	const void *cache = get_shared_cache_range(&length);
	Class cls = objc_getClass("MCMUserIdentityCache");
	Method method = cls ? class_getClassMethod(cls, sel_registerName("personasAreSupported")) : NULL;
	IMP original = method ? method_getImplementation(method) : NULL;

	if (cache == NULL || original == NULL ||
	    (uintptr_t)original != FN_PERSONAS_SUPPORTED + ((uintptr_t)cache - CACHE_BASE)) {
		fprintf(stderr, "poplar-inject: +[MCMUserIdentityCache personasAreSupported] unexpected: left alone\n");
		return;
	}
	method_setImplementation(method, (IMP)personas_are_supported);
	fprintf(stderr, "poplar-inject: containermanagerd: personas disabled\n");
}

/*
 * PosterBoard MercuryPoster -> CollectionsPoster safeguard (pure ObjC runtime,
 * zero hardcoded shared-cache addresses; safe no-op if selectors differ).
 */
#define POSTER_MERCURY      CFSTR("com.apple.MercuryPoster")
#define POSTER_COLLECTIONS  CFSTR("com.apple.WallpaperKit.CollectionsPoster")

typedef id (*poster_initial_fn)(id, SEL, id, id);
typedef id (*poster_incoming_fn)(id, SEL, id, id, id);
typedef id (*poster_coord_fn)(id, SEL, id, id *);
typedef id (*poster_desc_fn)(id, SEL, id);
typedef id (*poster_create_desc_fn)(id, SEL, id, id, id *);

static poster_initial_fn poster_orig_initial;
static poster_incoming_fn poster_orig_incoming;
static poster_coord_fn poster_orig_coord;
static poster_desc_fn poster_orig_static_desc;
static poster_desc_fn poster_orig_dynamic_desc;
static poster_create_desc_fn poster_orig_create_desc;

static bool poster_setting_up;
static bool poster_replacing;
static id poster_mercury_desc;
static id poster_default_wp;

static bool
poster_same(id object, CFTypeRef value)
{
	return object != nil && value != NULL && CFEqual((CFTypeRef)object, value);
}

static id
poster_send0(id receiver, const char *selector)
{
	SEL sel = sel_registerName(selector);

	if (receiver == nil || !class_respondsToSelector(object_getClass(receiver), sel)) {
		return nil;
	}
	return ((id (*)(id, SEL))objc_msgSend)(receiver, sel);
}

static id
poster_initial_hook(id self, SEL selector, id provider, id role)
{
	id result;

	poster_setting_up = true;
	result = poster_orig_initial(self, selector, provider, role);
	poster_setting_up = false;
	poster_replacing = false;
	return result;
}

static id
poster_coord_hook(id self, SEL selector, id extension, id *error)
{
	if (poster_setting_up && poster_same(extension, POSTER_MERCURY)) {
		id bridge = poster_send0((id)objc_getClass("PBFWallpaperKitBridge"), "defaultBridge");
		id wallpaper = bridge != nil ? poster_send0(bridge, "defaultWallpaperIdentifier") : nil;

		if (wallpaper != nil) {
			if (poster_default_wp == nil) {
				poster_default_wp = (id)CFRetain((CFTypeRef)wallpaper);
			}
			poster_replacing = true;
			extension = (id)POSTER_COLLECTIONS;
			fprintf(stderr, "poplar-inject: PosterBoard: switching MercuryPoster to CollectionsPoster\n");
		} else {
			fprintf(stderr, "poplar-inject: PosterBoard: no default wallpaper identifier; leaving MercuryPoster\n");
		}
	}
	return poster_orig_coord(self, selector, extension, error);
}

static id
poster_replace_desc(id descriptor)
{
	if (!poster_replacing || descriptor == nil || poster_same(descriptor, (CFTypeRef)poster_default_wp)) {
		return descriptor;
	}
	if (poster_mercury_desc == nil) {
		poster_mercury_desc = (id)CFRetain((CFTypeRef)descriptor);
	}
	return poster_same(descriptor, (CFTypeRef)poster_mercury_desc) ? poster_default_wp : descriptor;
}

static id
poster_static_desc_hook(id self, SEL selector, id descriptor)
{
	return poster_orig_static_desc(self, selector, poster_replace_desc(descriptor));
}

static id
poster_dynamic_desc_hook(id self, SEL selector, id descriptor)
{
	return poster_orig_dynamic_desc(self, selector, poster_replace_desc(descriptor));
}

static id
poster_create_desc_hook(id self, SEL selector, id descriptor, id role, id *error)
{
	return poster_orig_create_desc(self, selector, poster_replace_desc(descriptor), role, error);
}

static id
poster_incoming_hook(id self, SEL selector, id role, id template_path, id user_info)
{
	CFStringRef *key = (CFStringRef *)dlsym(RTLD_DEFAULT,
	    "PBFWallpaperKitBridgeWallpaperRepresentingIdentifierUserInfoKey");

	if (poster_mercury_desc != nil && poster_default_wp != nil &&
	    key != NULL && *key != NULL && user_info != nil &&
	    CFGetTypeID((CFTypeRef)user_info) == CFDictionaryGetTypeID() &&
	    poster_same((id)CFDictionaryGetValue((CFDictionaryRef)user_info, *key),
	        (CFTypeRef)poster_mercury_desc)) {
		CFMutableDictionaryRef info = CFDictionaryCreateMutableCopy(NULL, 0, (CFDictionaryRef)user_info);
		id result;

		CFDictionarySetValue(info, *key, (CFTypeRef)poster_default_wp);
		result = poster_orig_incoming(self, selector, role, template_path, (id)info);
		CFRelease(info);
		return result;
	}
	return poster_orig_incoming(self, selector, role, template_path, user_info);
}

static bool
poster_types_of(Method m, char *out, size_t size)
{
	const char *t = m != NULL ? method_getTypeEncoding(m) : NULL;
	size_t n = 0;

	if (t == NULL) {
		return false;
	}
	for (; *t != '\0' && n + 1 < size; t++) {
		if ((*t < '0' || *t > '9') && strchr("rnNoORV", *t) == NULL) {
			out[n++] = *t;
		}
	}
	out[n] = '\0';
	return true;
}

static Method
objc_method_of(const char *domain, const char *class_name, bool class_method,
    const char *selector, const char *types)
{
	Class cls = objc_getClass(class_name);
	SEL sel = sel_registerName(selector);
	Method m = cls == NULL ? NULL :
	    (class_method ? class_getClassMethod(cls, sel) : class_getInstanceMethod(cls, sel));
	char found[48] = "?";

	if (!poster_types_of(m, found, sizeof(found)) || strcmp(found, types) != 0) {
		fprintf(stderr, "poplar-inject: %s: %c[%s %s] is %s, not %s\n",
		    domain, class_method ? '+' : '-', class_name, selector, found, types);
		return NULL;
	}
	return m;
}

static Method
poster_method_of(const char *class_name, bool class_method, const char *selector, const char *types)
{
	return objc_method_of("PosterBoard", class_name, class_method, selector, types);
}

static void
posterboard_fixes(const char *args)
{
	if (bootarg_has(args, "poster_collections=0")) {
		fprintf(stderr, "poplar-inject: PosterBoard: poster_collections=0 set, leaving initial poster alone\n");
		return;
	}

	Method initial = poster_method_of("PBFInitialPosterHelper", true,
	    "initialPosterConfigurationsWithModelCoordinatorProvider:role:", "@@:@@");
	Method incoming = poster_method_of("PBFInitialPosterHelper", true,
	    "incomingPosterConfigurationForRole:templatePath:userInfo:", "@@:@@@");
	Method coord = poster_method_of("PBFPosterExtensionDataStore", false,
	    "pbf_posterExtensionStoreCoordinatorForProviderIdentifier:error:", "@@:@^@");
	Method static_d = poster_method_of("PBFPosterExtensionStoreCoordinator", false,
	    "staticDescriptorStoreCoordinatorForIdentifier:", "@@:@");
	Method dynamic_d = poster_method_of("PBFPosterExtensionStoreCoordinator", false,
	    "dynamicDescriptorStoreCoordinatorForIdentifier:", "@@:@");
	Method create_d = poster_method_of("PBFPosterExtensionStoreCoordinator", false,
	    "createDynamicDescriptorStoreCoordinatorForIdentifier:role:error:", "@@:@@^@");

	if (initial == NULL || incoming == NULL || coord == NULL ||
	    static_d == NULL || dynamic_d == NULL || create_d == NULL) {
		fprintf(stderr, "poplar-inject: PosterBoard: selectors differ on this iOS build, left alone\n");
		return;
	}
	poster_orig_initial = (poster_initial_fn)method_setImplementation(initial, (IMP)poster_initial_hook);
	poster_orig_incoming = (poster_incoming_fn)method_setImplementation(incoming, (IMP)poster_incoming_hook);
	poster_orig_coord = (poster_coord_fn)method_setImplementation(coord, (IMP)poster_coord_hook);
	poster_orig_static_desc = (poster_desc_fn)method_setImplementation(static_d, (IMP)poster_static_desc_hook);
	poster_orig_dynamic_desc = (poster_desc_fn)method_setImplementation(dynamic_d, (IMP)poster_dynamic_desc_hook);
	poster_orig_create_desc = (poster_create_desc_fn)method_setImplementation(create_d, (IMP)poster_create_desc_hook);
	fprintf(stderr, "poplar-inject: PosterBoard: [d14g14] MercuryPoster -> CollectionsPoster hook armed\n");
}

/*
 * backboardd libEDR + CoreBrightness startup fix (d14g14):
 * 1. Publishing AppleARMBacklight ("backlight-control": true) flips QuartzCore's
 *    CADeviceHasBacklight() to 1, making CA::EDRClient::client() send a 5,000 ms
 *    blocking Mach RPC to "com.apple.libEDR.Notification" on every render wake
 *    until EDRServerStartService() runs inside backboardd. Starting the idempotent
 *    EDRServerStartService() up front guarantees 0 ms stall before frame 1.
 * 2. -[BLControl start] runs before CAWindowServer brings up CADisplay or sets
 *    currentMode (sel 50). Hooking useSyncBrightnessTransactionForDisplay: -> NO
 *    routes to handleCADisplay:, hooking handleCADisplay: calls [caDisplay update]
 *    and defers until [[caDisplay currentMode] width] > 0 (falling back to
 *    [CADisplay mainDisplay]), and hooking findBacklight -> findDisplays stays
 *    armed as fallback.
 */
#define LIBEDR_DYLIB            "/System/Library/PrivateFrameworks/libEDR.framework/libEDR"
#define COREBRIGHTNESS_DYLIB    "/System/Library/PrivateFrameworks/CoreBrightness.framework/CoreBrightness"

/*
 * Stage 10C.74: no extended brightness (EDR). For an HDR video (Facebook's Reels) iOS draws the whole screen in half
 * floats, three times the work, and wants a brighter backlight than there is: it asked for 0 nits, and the light went out;
 * later the picture was only darker. iOS has a switch for it on each display, and CoreBrightness says how much brighter
 * the panel can get than white: once, that is not at all. An HDR video is then shown as any other. sweetedr=1: as before.
 */
static void (*orig_edr_allow)(id, SEL, signed char);
static id (*orig_edr_init)(id, SEL, unsigned long, float, float);

static void
edr_allow_hook(id self, SEL sel, signed char allow)
{
	static unsigned said;

	if (allow && __atomic_fetch_add(&said, 1u, __ATOMIC_RELAXED) < 4u) {
		fprintf(stderr, "poplar-inject: [10C.74] EDR is asked for on a display: no\n");
	}
	orig_edr_allow(self, sel, 0);
}

static id
edr_init_hook(id self, SEL sel, unsigned long policy, float potential, float reference)
{
	fprintf(stderr, "poplar-inject: [10C.74] EDR: a panel said to be %.2f times as bright as white (%.2f): 1\n",
	    (double)potential, (double)reference);
	return orig_edr_init(self, sel, policy, 1.0f, 1.0f);
}

static void
edr_displays_off(void *tries)
{
	Class class = objc_getClass("CAWindowServer");
	id server = class != Nil ? ((id (*)(id, SEL))objc_msgSend)((id)class, sel_registerName("serverIfRunning")) : nil;
	id all = server != nil ? ((id (*)(id, SEL))objc_msgSend)(server, sel_registerName("displays")) : nil;
	const unsigned long count = all != nil ? ((unsigned long (*)(id, SEL))objc_msgSend)(all, sel_registerName("count")) : 0;

	for (unsigned long i = 0; i < count && i < 6; i++) {
		id display = ((id (*)(id, SEL, unsigned long))objc_msgSend)(all, sel_registerName("objectAtIndex:"), i);
		SEL get = sel_registerName("allowsExtendedDynamicRange"), set = sel_registerName("setAllowsExtendedDynamicRange:");
		const int was = ((signed char (*)(id, SEL))objc_msgSend)(display, get) != 0;

		((void (*)(id, SEL, signed char))objc_msgSend)(display, set, 0);
		fprintf(stderr, "poplar-inject: [10C.74] EDR of display %lu: was %s, is %s\n", i + 1, was ? "ON" : "off",
		    ((signed char (*)(id, SEL))objc_msgSend)(display, get) ? "STILL ON" : "off");
	}
	if (count == 0 && (uintptr_t)tries < 60) {
		dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, (int64_t)NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0),
		    (void *)((uintptr_t)tries + 1), edr_displays_off);
	}
}

static void
edr_guard(void)
{
	if (objc_getClass("CBEDR") == Nil) {
		(void)dlopen(COREBRIGHTNESS_DYLIB, RTLD_LAZY | RTLD_GLOBAL);
	}
	Method init = objc_method_of("CoreBrightness", "CBEDR", false, "initWithRampPolicy:potentialHeadroom:andReferenceHeadroom:", "@@:Qff");
	Method allow = objc_method_of("QuartzCore", "CAWindowServerDisplay", false, "setAllowsExtendedDynamicRange:", "v@:B");

	if (init != NULL) {
		orig_edr_init = (id (*)(id, SEL, unsigned long, float, float))method_setImplementation(init, (IMP)edr_init_hook);
	}
	if (allow != NULL) {
		orig_edr_allow = (void (*)(id, SEL, signed char))method_setImplementation(allow, (IMP)edr_allow_hook);
		dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, (int64_t)NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0),
		    NULL, edr_displays_off);
	}
}

struct bl_retry_ctx {
	id bl;
	unsigned tries;
};

struct bl_ca_retry_ctx {
	id bl;
	id display;
	unsigned tries;
};

static Ivar bl_queue_ivar;
static SEL bl_find_displays_sel;
static int bl_retry_armed;
static SEL bl_handle_ca_display_sel;
static void (*orig_bl_handle_ca_display)(id, SEL, id);
static int bl_ca_retry_armed;

static void
start_libedr_service(void)
{
	typedef void (*edr_start_fn)(void);
	void *edr = dlopen(LIBEDR_DYLIB, RTLD_LAZY | RTLD_GLOBAL);
	edr_start_fn start = edr != NULL ? (edr_start_fn)dlsym(edr, "EDRServerStartService") : NULL;

	if (start == NULL) {
		fprintf(stderr, "poplar-inject: [d14g14] EDRServerStartService unavailable (%s)\n",
		    edr == NULL ? dlerror() : "missing symbol");
		return;
	}
	start();
	fprintf(stderr, "poplar-inject: [d14g14] EDRServerStartService started\n");
	syslog(LOG_NOTICE, "poplar-inject: [d14g14] EDRServerStartService started");
}

static bool
bl_ca_display_mode_ready(id ca_display)
{
	SEL upd_sel;
	id mode;
	unsigned long w, h;

	if (ca_display == nil) {
		return false;
	}
	upd_sel = sel_registerName("update");
	if (class_respondsToSelector(object_getClass(ca_display), upd_sel)) {
		((void (*)(id, SEL))objc_msgSend)(ca_display, upd_sel);
	}
	mode = ((id (*)(id, SEL))objc_msgSend)(ca_display, sel_registerName("currentMode"));
	if (mode == nil) {
		return false;
	}
	w = ((unsigned long (*)(id, SEL))objc_msgSend)(mode, sel_registerName("width"));
	h = ((unsigned long (*)(id, SEL))objc_msgSend)(mode, sel_registerName("height"));
	return w != 0ul && h != 0ul;
}

static void
bl_retry_handle_ca_display(void *arg)
{
	struct bl_ca_retry_ctx *ctx = (struct bl_ca_retry_ctx *)arg;
	bool ready;

	ctx->tries++;
	ready = bl_ca_display_mode_ready(ctx->display);
	if (!ready) {
		Class cad = objc_getClass("CADisplay");
		SEL main_sel = sel_registerName("mainDisplay");
		if (cad != NULL && class_respondsToSelector(object_getClass((id)cad), main_sel)) {
			id main_disp = ((id (*)(id, SEL))objc_msgSend)((id)cad, main_sel);
			if (main_disp != nil && main_disp != ctx->display &&
			    bl_ca_display_mode_ready(main_disp)) {
				CFRetain((CFTypeRef)main_disp);
				CFRelease((CFTypeRef)ctx->display);
				ctx->display = main_disp;
				ready = true;
			}
		}
	}
	if (ready) {
		fprintf(stderr, "poplar-inject: [d14g14] BLControl handleCADisplay: ready on retry %u\n",
		    ctx->tries);
		syslog(LOG_NOTICE, "poplar-inject: [d14g14] BLControl handleCADisplay: ready on retry %u",
		    ctx->tries);
		orig_bl_handle_ca_display(ctx->bl, bl_handle_ca_display_sel, ctx->display);
		CFRelease((CFTypeRef)ctx->display);
		CFRelease((CFTypeRef)ctx->bl);
		free(ctx);
		return;
	}
	if (ctx->tries < 50u) {
		dispatch_queue_t q = (dispatch_queue_t)(void *)object_getIvar(ctx->bl, bl_queue_ivar);
		if (q != NULL) {
			dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, 200LL * (int64_t)NSEC_PER_MSEC),
			    q, ctx, bl_retry_handle_ca_display);
			return;
		}
	}
	fprintf(stderr, "poplar-inject: [d14g14] BLControl handleCADisplay: gave up after %u retries\n",
	    ctx->tries);
	orig_bl_handle_ca_display(ctx->bl, bl_handle_ca_display_sel, ctx->display);
	CFRelease((CFTypeRef)ctx->display);
	CFRelease((CFTypeRef)ctx->bl);
	free(ctx);
}

static void
bl_handle_ca_display_hook(id self, SEL selector, id ca_display)
{
	dispatch_queue_t q;

	if (ca_display == nil || bl_ca_display_mode_ready(ca_display)) {
		orig_bl_handle_ca_display(self, selector, ca_display);
		return;
	}
	q = (self != nil && bl_queue_ivar != NULL) ?
	    (dispatch_queue_t)(void *)object_getIvar(self, bl_queue_ivar) : NULL;
	if (q == NULL) {
		orig_bl_handle_ca_display(self, selector, ca_display);
		return;
	}
	if (__atomic_exchange_n(&bl_ca_retry_armed, 1, __ATOMIC_ACQ_REL) == 0) {
		struct bl_ca_retry_ctx *ctx = (struct bl_ca_retry_ctx *)calloc(1, sizeof(*ctx));
		if (ctx != NULL) {
			ctx->bl = (id)CFRetain((CFTypeRef)self);
			ctx->display = (id)CFRetain((CFTypeRef)ca_display);
			ctx->tries = 0;
			fprintf(stderr, "poplar-inject: [d14g14] BLControl handleCADisplay: currentMode not ready; deferring\n");
			dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, 200LL * (int64_t)NSEC_PER_MSEC),
			    q, ctx, bl_retry_handle_ca_display);
		}
	}
}

static void
bl_retry_find_displays(void *arg)
{
	struct bl_retry_ctx *ctx = (struct bl_retry_ctx *)arg;
	BOOL ok;

	ctx->tries++;
	ok = ((BOOL (*)(id, SEL))objc_msgSend)(ctx->bl, bl_find_displays_sel);
	if (ok) {
		fprintf(stderr, "poplar-inject: [d14g14] BLControl findDisplays succeeded on retry %u\n",
		    ctx->tries);
		syslog(LOG_NOTICE, "poplar-inject: [d14g14] BLControl findDisplays retry %u ok",
		    ctx->tries);
		CFRelease((CFTypeRef)ctx->bl);
		free(ctx);
		return;
	}
	if (ctx->tries < 50u) {
		dispatch_queue_t q = (dispatch_queue_t)(void *)object_getIvar(ctx->bl, bl_queue_ivar);
		if (q != NULL) {
			dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, 200LL * (int64_t)NSEC_PER_MSEC),
			    q, ctx, bl_retry_find_displays);
			return;
		}
	}
	fprintf(stderr, "poplar-inject: [d14g14] BLControl findDisplays gave up after %u retries\n",
	    ctx->tries);
	CFRelease((CFTypeRef)ctx->bl);
	free(ctx);
}

static BOOL
bl_find_backlight_hook(id self, __unused SEL selector)
{
	dispatch_queue_t q = (self != nil && bl_queue_ivar != NULL) ?
	    (dispatch_queue_t)(void *)object_getIvar(self, bl_queue_ivar) : NULL;

	if (q == NULL) {
		fprintf(stderr, "poplar-inject: [d14g14] BLControl _queue nil, skipping retry\n");
		return NO;
	}
	if (__atomic_exchange_n(&bl_retry_armed, 1, __ATOMIC_ACQ_REL) == 0) {
		struct bl_retry_ctx *ctx = (struct bl_retry_ctx *)calloc(1, sizeof(*ctx));
		if (ctx != NULL) {
			ctx->bl = (id)CFRetain((CFTypeRef)self);
			ctx->tries = 0;
			fprintf(stderr, "poplar-inject: [d14g14] BLControl findBacklight deferred; retrying findDisplays\n");
			dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, 200LL * (int64_t)NSEC_PER_MSEC),
			    q, ctx, bl_retry_find_displays);
		}
	}
	return YES;
}

static BOOL
bl_use_sync_brightness_hook(__unused id self, __unused SEL selector, __unused id display)
{
	static int logged;

	if (__atomic_exchange_n(&logged, 1, __ATOMIC_ACQ_REL) == 0) {
		fprintf(stderr, "poplar-inject: [d14g14] BLControl useSyncBrightnessTransactionForDisplay: -> NO\n");
		syslog(LOG_NOTICE, "poplar-inject: [d14g14] BLControl useSyncBrightnessTransactionForDisplay: -> NO");
	}
	return NO;
}

static struct {
	Class cls;
	SEL sel;
	IMP original;
	unsigned calls;
} bl_traces[32];
static unsigned bl_trace_count;

static IMP
bl_trace_call(id self, SEL sel, const char *unit, double value)
{
	for (Class cls = object_getClass(self); cls != NULL; cls = class_getSuperclass(cls)) {
		for (unsigned i = 0; i < __atomic_load_n(&bl_trace_count, __ATOMIC_ACQUIRE); i++) {
			if (bl_traces[i].cls == cls && bl_traces[i].sel == sel) {
				if (__atomic_fetch_add(&bl_traces[i].calls, 1u, __ATOMIC_RELAXED) < 12u) {
					fprintf(stderr, "poplar-inject: [d14g14] BL trace %s %s %s=%.5f\n",
					    class_getName(cls), sel_getName(sel), unit, value);
				}
				return bl_traces[i].original;
			}
		}
	}
	return NULL;
}

static void
bl_trace_float(id self, SEL sel, float value)
{
	((void (*)(id, SEL, float))bl_trace_call(self, sel, "value", value))(self, sel, value);
}

static void
bl_trace_double(id self, SEL sel, double value)
{
	((void (*)(id, SEL, double))bl_trace_call(self, sel, "value", value))(self, sel, value);
}

static void
bl_trace_object(id self, SEL sel, id value)
{
	((void (*)(id, SEL, id))bl_trace_call(self, sel, "non_nil", value != nil))(self, sel, value);
}

static void
bl_trace_setters(Class cls)
{
	unsigned count = 0, logged = 0;
	if (cls == NULL) {
		return;
	}
	Method *methods = class_copyMethodList(cls, &count);
	for (unsigned i = 0; i < count && bl_trace_count < 32u; i++) {
		Method m = methods[i];
		SEL sel = method_getName(m);
		const char *name = sel_getName(sel);
		char sig[48];
		if ((strstr(name, "Brightness") == NULL && strstr(name, "Backlight") == NULL &&
		    strstr(name, "Nits") == NULL) || !poster_types_of(m, sig, sizeof(sig))) {
			continue;
		}
		IMP hook = NULL;
		if (strncmp(name, "set", 3) == 0 || strncmp(name, "_set", 4) == 0) {
			if (strcmp(sig, "v@:f") == 0) {
				hook = (IMP)bl_trace_float;
			} else if (strcmp(sig, "v@:d") == 0) {
				hook = (IMP)bl_trace_double;
			} else if (strcmp(sig, "v@:@") == 0) {
				hook = (IMP)bl_trace_object;
			}
		}
		for (unsigned j = 0; j < bl_trace_count; j++) {
			if (bl_traces[j].sel == sel && (class_getSuperclass(cls) == bl_traces[j].cls ||
			    class_getSuperclass(bl_traces[j].cls) == cls)) {
				hook = NULL;
			}
		}
		if (hook != NULL) {
			unsigned j = bl_trace_count;
			bl_traces[j].cls = cls;
			bl_traces[j].sel = sel;
			bl_traces[j].original = method_getImplementation(m);
			__atomic_store_n(&bl_trace_count, j + 1u, __ATOMIC_RELEASE);
			method_setImplementation(m, hook);
		}
		if (hook != NULL || logged++ < 16u) {
			fprintf(stderr, "poplar-inject: [d14g14] BL trace %s %s types=%s setter=%d\n",
			    class_getName(cls), name, sig, hook != NULL);
		}
	}
	free(methods);
}

typedef id (*bl_init_fn)(id, SEL, unsigned, id, id);
static bl_init_fn orig_bl_init_ctl, orig_bl_init_display;
static void (*orig_bl_update)(id, SEL, id);

static ptrdiff_t bl_display_offset;
struct bl_attempt {
	id module;
	int ref;
};
static __thread struct bl_attempt *bl_current;
static void (*orig_bl_dealloc)(id, SEL);

static void
bl_trace_dealloc(id self, SEL sel)
{
	void *display = NULL;
	memcpy(&display, (const char *)self + bl_display_offset, sizeof(display));
	if (bl_current && bl_current->module == self) {
		bl_current->ref = display != NULL;
	}
	fprintf(stderr, "poplar-inject: [d14g14] BL dispose module=%p DisplayRef=%d\n",
	    (void *)self, display != NULL);
	orig_bl_dealloc(self, sel);
}

static id
bl_trace_init(id self, SEL sel, unsigned service, id queue, id arg)
{
	bl_init_fn original = sel == sel_registerName("initWithBacklight:queue:display:") ?
	    orig_bl_init_display : orig_bl_init_ctl;
	fprintf(stderr, "poplar-inject: [d14g14] BL begin module=%p service=%u\n", (void *)self, service);
	struct bl_attempt attempt = { self, -1 };
	struct bl_attempt *outer = bl_current;
	bool display_init = original == orig_bl_init_display;
	int64_t display_id = -1;
	if (display_init && arg) {
		SEL get_id = sel_registerName("displayId");
		Method getter = class_getInstanceMethod(object_getClass(arg), get_id);
		char types[32];
		if (getter && poster_types_of(getter, types, sizeof(types)) &&
		    (!strcmp(types, "I@:") || !strcmp(types, "i@:"))) {
			display_id = ((unsigned (*)(id, SEL))objc_msgSend)(arg, get_id);
		}
	}
	const char *arg_class = arg ? object_getClassName(arg) : "nil";
	bl_current = &attempt;
	id result = original(self, sel, service, queue, arg);
	bl_current = outer;
	if (display_init) {
		/* iOS 16 releases self on failure without clearing _displayInternal. */
		fprintf(stderr, "poplar-inject: [d14g14] BL path service=%u displayId=%lld refAtRelease=%d inferredCreate=%s inferredOpen=%s\n",
		    service, (long long)display_id, attempt.ref,
		    result || attempt.ref == 1 ? "ok" : attempt.ref == 0 ? "nil-or-skipped" : "unknown",
		    result ? "ok" : attempt.ref == 1 ? "failed" : attempt.ref == 0 ? "skipped" : "unknown");
	}
	static unsigned count;
	if (__atomic_fetch_add(&count, 1u, __ATOMIC_RELAXED) < 16u) {
		fprintf(stderr, "poplar-inject: [d14g14] BL init %s service=%u queue=%d arg=%s result=%s\n",
		    sel_getName(sel), service, queue != nil, arg_class,
		    result ? object_getClassName(result) : "nil");
	}
	return result;
}

static void
bl_trace_update(id self, SEL sel, id update)
{
	static unsigned count;
	unsigned n = __atomic_add_fetch(&count, 1u, __ATOMIC_RELAXED);
	if (n <= 32u || n % 120u == 0u) {
		fprintf(stderr, "poplar-inject: [d14g14] BL update #%u %s payload=%s\n",
		    n, sel_getName(sel), update ? object_getClassName(update) : "nil");
	}
	orig_bl_update(self, sel, update);
}

static void
bl_trace_callbacks(void)
{
	const char *cls = "CBDisplayModuleiOS";
	Class module = objc_getClass(cls);
	Ivar field = module != NULL ? class_getInstanceVariable(module, "_displayInternal") : NULL;
	Method destroy = objc_method_of("CoreBrightness", cls, false, "dealloc", "v@:");
	if (field != NULL && destroy != NULL && ivar_getTypeEncoding(field)[0] == '^') {
		bl_display_offset = ivar_getOffset(field);
		if (bl_display_offset > 0 && (size_t)bl_display_offset + sizeof(void *) <= class_getInstanceSize(module)) {
			orig_bl_dealloc = (void (*)(id, SEL))method_getImplementation(destroy);
			/* Override only the module, even when dealloc is inherited. */
			class_replaceMethod(module, method_getName(destroy), (IMP)bl_trace_dealloc,
			    method_getTypeEncoding(destroy));
			fprintf(stderr, "poplar-inject: [d14g14] BL DisplayRef probe offset=%ld\n", (long)bl_display_offset);
		}
	}
	Method update = objc_method_of("CoreBrightness", cls, false,
	    "handleDisplayBrightnessUpdate:", "v@:@");
	Method ctl = objc_method_of("CoreBrightness", cls, false,
	    "initWithBacklight:queue:brtCtl:", "@@:I@@");
	Method display = objc_method_of("CoreBrightness", cls, false,
	    "initWithBacklight:queue:display:", "@@:I@@");
	if (update != NULL) {
		orig_bl_update = (void (*)(id, SEL, id))method_getImplementation(update);
		method_setImplementation(update, (IMP)bl_trace_update);
	}
	if (ctl != NULL) {
		orig_bl_init_ctl = (bl_init_fn)method_getImplementation(ctl);
		method_setImplementation(ctl, (IMP)bl_trace_init);
	}
	if (display != NULL) {
		orig_bl_init_display = (bl_init_fn)method_getImplementation(display);
		method_setImplementation(display, (IMP)bl_trace_init);
	}
	fprintf(stderr, "poplar-inject: [d14g14] BL callbacks update=%d brtCtl=%d display=%d\n",
	    update != NULL, ctl != NULL, display != NULL);
}

static void
backboardd_brightness_fixes(const char *args)
{
	Class cls;
	Method use_sync;
	Method handle_ca;
	Method find_bl;
	Method find_disp;
	Ivar q_ivar;

	start_libedr_service();
	if (!bootarg_has(args, "sweetedr=1")) {
		edr_guard();
	}
	if (bootarg_has(args, "sweetbl=0")) {
		fprintf(stderr, "poplar-inject: [d14g14] sweetbl=0, leaving BLControl alone\n");
		return;
	}
	cls = objc_getClass("BLControl");
	if (cls == NULL) {
		(void)dlopen(COREBRIGHTNESS_DYLIB, RTLD_LAZY | RTLD_GLOBAL);
		cls = objc_getClass("BLControl");
	}
	bl_trace_callbacks();
	bl_trace_setters(cls);
	bl_trace_setters(objc_getClass("CBDisplayModuleiOS"));
	use_sync = objc_method_of("CoreBrightness", "BLControl", false,
	    "useSyncBrightnessTransactionForDisplay:", "B@:@");
	if (use_sync != NULL) {
		(void)method_setImplementation(use_sync, (IMP)bl_use_sync_brightness_hook);
		fprintf(stderr, "poplar-inject: [d14g14] BLControl useSyncBrightnessTransactionForDisplay: hook armed\n");
	}
	find_bl = objc_method_of("CoreBrightness", "BLControl", false, "findBacklight", "B@:");
	find_disp = objc_method_of("CoreBrightness", "BLControl", false, "findDisplays", "B@:");
	q_ivar = cls != NULL ? class_getInstanceVariable(cls, "_queue") : NULL;
	if (find_bl == NULL || find_disp == NULL || q_ivar == NULL) {
		fprintf(stderr, "poplar-inject: [d14g14] CoreBrightness: BLControl layout differs, left alone\n");
		return;
	}
	bl_queue_ivar = q_ivar;
	bl_find_displays_sel = sel_registerName("findDisplays");
	handle_ca = objc_method_of("CoreBrightness", "BLControl", false, "handleCADisplay:", "v@:@");
	if (handle_ca != NULL) {
		bl_handle_ca_display_sel = sel_registerName("handleCADisplay:");
		orig_bl_handle_ca_display = (void (*)(id, SEL, id))method_setImplementation(handle_ca,
		    (IMP)bl_handle_ca_display_hook);
		fprintf(stderr, "poplar-inject: [d14g14] BLControl handleCADisplay: mode-wait hook armed\n");
	}
	(void)method_setImplementation(find_bl, (IMP)bl_find_backlight_hook);
	fprintf(stderr, "poplar-inject: [d14g14] BLControl findBacklight -> findDisplays retry hook armed\n");
}

/*
 * mediaserverd exception diagnostics + nil-safe NSDictionary/NSArray guards (d14g14):
 * Record exception reasons and test whether nil collection entries cause
 * the playback abort
 * (disable nil compaction with boot-arg poplar_ms_guard=0).
 */
typedef id (*poplar_exc_preproc_fn)(id);
typedef poplar_exc_preproc_fn (*set_exc_preproc_fn)(poplar_exc_preproc_fn);
typedef id (*nsdict_init_fn)(id, SEL, const id *, const id *, unsigned long);
typedef id (*nsarr_init_fn)(id, SEL, const id *, unsigned long);

static poplar_exc_preproc_fn orig_exc_preproc;
static nsdict_init_fn orig_nsdict_init;
static nsarr_init_fn orig_nsarr_init;
static unsigned ms_exc_logged;
static unsigned ms_nil_dict_logged;
static unsigned ms_nil_arr_logged;

static const char *
ms_obj_utf8(id obj)
{
	SEL utf8_sel = sel_registerName("UTF8String");
	const char *s;

	if (obj == nil || !class_respondsToSelector(object_getClass(obj), utf8_sel)) {
		return "?";
	}
	s = ((const char *(*)(id, SEL))objc_msgSend)(obj, utf8_sel);
	return s != NULL ? s : "?";
}

static id
poplar_exc_preproc(id exc)
{
	unsigned idx = __atomic_add_fetch(&ms_exc_logged, 1u, __ATOMIC_RELAXED);

	if (idx <= 16u) {
		const char *ename = "?";
		const char *ereason = "?";
		void *frames[12];
		int n;

		if (exc != nil && class_respondsToSelector(object_getClass(exc), sel_registerName("name")) &&
		    class_respondsToSelector(object_getClass(exc), sel_registerName("reason"))) {
			id name_obj = poster_send0(exc, "name");
			id reason_obj = poster_send0(exc, "reason");
			ename = ms_obj_utf8(name_obj);
			ereason = ms_obj_utf8(reason_obj);
		}
		fprintf(stderr, "poplar-inject: [d14g14] mediaserverd NSException #%u %s: %s\n",
		    idx, ename, ereason);
		syslog(LOG_NOTICE, "poplar-inject: [d14g14] mediaserverd NSException #%u %s: %s",
		    idx, ename, ereason);
		n = backtrace(frames, 12);
		for (int i = 0; i < n; i++) {
			poplar_where("exc-bt", frames[i]);
		}
	}
	return orig_exc_preproc != NULL ? orig_exc_preproc(exc) : exc;
}

static id
ms_nsdict_init_hook(id self, SEL selector, const id *objs, const id *keys, unsigned long cnt)
{
	unsigned long first_nil = cnt;

	if (cnt == 0ul) {
		return orig_nsdict_init(self, selector, objs, keys, cnt);
	}
	if (objs == NULL || keys == NULL) {
		unsigned idx = __atomic_add_fetch(&ms_nil_dict_logged, 1u, __ATOMIC_RELAXED);
		if (idx <= 16u) {
			fprintf(stderr, "poplar-inject: [d14g14] mediaserverd nil buffer in NSDictionary(count=%lu)\n",
			    cnt);
			syslog(LOG_NOTICE, "poplar-inject: [d14g14] mediaserverd nil buffer in NSDictionary(count=%lu)",
			    cnt);
			poplar_where("nsdict-caller", __builtin_return_address(0));
		}
		return orig_nsdict_init(self, selector, NULL, NULL, 0ul);
	}
	for (unsigned long i = 0; i < cnt; i++) {
		if (objs[i] == nil || keys[i] == nil) {
			first_nil = i;
			break;
		}
	}
	if (first_nil == cnt) {
		return orig_nsdict_init(self, selector, objs, keys, cnt);
	}
	{
		unsigned idx = __atomic_add_fetch(&ms_nil_dict_logged, 1u, __ATOMIC_RELAXED);
		id sobjs[64];
		id skeys[64];
		id *cobjs = sobjs;
		id *ckeys = skeys;
		id *heap_buf = NULL;
		unsigned long out_cnt = 0;
		id res;

		if (idx <= 16u) {
			fprintf(stderr, "poplar-inject: [d14g14] mediaserverd dropped nil entry at %lu/%lu in NSDictionary\n",
			    first_nil, cnt);
			syslog(LOG_NOTICE, "poplar-inject: [d14g14] mediaserverd dropped nil entry at %lu/%lu in NSDictionary",
			    first_nil, cnt);
			poplar_where("nsdict-caller", __builtin_return_address(0));
		}
		if (cnt > 64ul) {
			heap_buf = (id *)calloc(cnt * 2ul, sizeof(id));
			if (heap_buf == NULL) {
				return orig_nsdict_init(self, selector, NULL, NULL, 0ul);
			}
			cobjs = heap_buf;
			ckeys = heap_buf + cnt;
		}
		for (unsigned long i = 0; i < cnt; i++) {
			if (objs[i] != nil && keys[i] != nil) {
				cobjs[out_cnt] = objs[i];
				ckeys[out_cnt] = keys[i];
				out_cnt++;
			}
		}
		res = orig_nsdict_init(self, selector, cobjs, ckeys, out_cnt);
		free(heap_buf);
		return res;
	}
}

static id
ms_nsarr_init_hook(id self, SEL selector, const id *objs, unsigned long cnt)
{
	unsigned long first_nil = cnt;

	if (cnt == 0ul) {
		return orig_nsarr_init(self, selector, objs, cnt);
	}
	if (objs == NULL) {
		unsigned idx = __atomic_add_fetch(&ms_nil_arr_logged, 1u, __ATOMIC_RELAXED);
		if (idx <= 16u) {
			fprintf(stderr, "poplar-inject: [d14g14] mediaserverd nil buffer in NSArray(count=%lu)\n",
			    cnt);
			syslog(LOG_NOTICE, "poplar-inject: [d14g14] mediaserverd nil buffer in NSArray(count=%lu)",
			    cnt);
			poplar_where("nsarr-caller", __builtin_return_address(0));
		}
		return orig_nsarr_init(self, selector, NULL, 0ul);
	}
	for (unsigned long i = 0; i < cnt; i++) {
		if (objs[i] == nil) {
			first_nil = i;
			break;
		}
	}
	if (first_nil == cnt) {
		return orig_nsarr_init(self, selector, objs, cnt);
	}
	{
		unsigned idx = __atomic_add_fetch(&ms_nil_arr_logged, 1u, __ATOMIC_RELAXED);
		id sobjs[64];
		id *cobjs = sobjs;
		id *heap_buf = NULL;
		unsigned long out_cnt = 0;
		id res;

		if (idx <= 16u) {
			fprintf(stderr, "poplar-inject: [d14g14] mediaserverd dropped nil entry at %lu/%lu in NSArray\n",
			    first_nil, cnt);
			syslog(LOG_NOTICE, "poplar-inject: [d14g14] mediaserverd dropped nil entry at %lu/%lu in NSArray",
			    first_nil, cnt);
			poplar_where("nsarr-caller", __builtin_return_address(0));
		}
		if (cnt > 64ul) {
			heap_buf = (id *)calloc(cnt, sizeof(id));
			if (heap_buf == NULL) {
				return orig_nsarr_init(self, selector, NULL, 0ul);
			}
			cobjs = heap_buf;
		}
		for (unsigned long i = 0; i < cnt; i++) {
			if (objs[i] != nil) {
				cobjs[out_cnt++] = objs[i];
			}
		}
		res = orig_nsarr_init(self, selector, cobjs, out_cnt);
		free(heap_buf);
		return res;
	}
}

static void
mediaserverd_fixes(const char *args)
{
	set_exc_preproc_fn set_preproc;
	int preproc_ok = 0;
	int dict_ok = 0;
	int arr_ok = 0;

	poplar_crash_handlers();
	set_preproc = (set_exc_preproc_fn)dlsym(RTLD_DEFAULT, "objc_setExceptionPreprocessor");
	if (set_preproc != NULL) {
		orig_exc_preproc = set_preproc(poplar_exc_preproc);
		preproc_ok = 1;
	}
	if (!bootarg_has(args, "poplar_ms_guard=0")) {
		Method dm = objc_method_of("mediaserverd", "__NSPlaceholderDictionary", false,
		    "initWithObjects:forKeys:count:", "@@:^@^@Q");
		Method am = objc_method_of("mediaserverd", "__NSPlaceholderArray", false,
		    "initWithObjects:count:", "@@:^@Q");
		if (dm != NULL) {
			orig_nsdict_init = (nsdict_init_fn)method_getImplementation(dm);
			method_setImplementation(dm, (IMP)ms_nsdict_init_hook);
			dict_ok = 1;
		}
		if (am != NULL) {
			orig_nsarr_init = (nsarr_init_fn)method_getImplementation(am);
			method_setImplementation(am, (IMP)ms_nsarr_init_hook);
			arr_ok = 1;
		}
	}
	fprintf(stderr, "poplar-inject: [d14g14] mediaserverd hook status (dict=%d arr=%d preproc=%d)\n",
	    dict_ok, arr_ok, preproc_ok);
	syslog(LOG_NOTICE, "poplar-inject: [d14g14] mediaserverd hook status (dict=%d arr=%d preproc=%d)",
	    dict_ok, arr_ok, preproc_ok);
}

/*
 * Tweak stage 3: starts the program that installs the package manager and does what it wants done at a start
 * (userland/tweaks/poplar_jb.c), in a session of its own, as launchd ends what is left of backboardd's.
 */
#define POPLAR_JB               "/poplar/bin/poplar-jb"
#define POPLAR_JB_AFTER         25      /* seconds: the home screen comes first */
static void *
jb_thread(void *arg)
{
	char *const arguments[] = { (char *)POPLAR_JB, NULL };
	char *const environment[] = { (char *)"PATH=/usr/bin:/bin:/usr/sbin:/sbin", NULL };
	posix_spawnattr_t how;
	sigset_t none;
	pid_t pid = 0;
	int err, status;

	(void)arg;
	sleep(POPLAR_JB_AFTER);
	if (access(POPLAR_JB, X_OK) != 0) {
		return NULL;
	}
	sigemptyset(&none);
	posix_spawnattr_init(&how);
	posix_spawnattr_setsigmask(&how, &none);
	posix_spawnattr_setflags(&how, POSIX_SPAWN_SETSID | POSIX_SPAWN_SETSIGMASK);
	err = posix_spawn(&pid, POPLAR_JB, NULL, &how, arguments, environment);
	posix_spawnattr_destroy(&how);
	if (err != 0) {
		fprintf(stderr, "poplar-tweaks: jb: %s cannot be started: %s\n", POPLAR_JB, strerror(err));
		return NULL;
	}
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
	}
	return NULL;
}

static void *
gltest_thread(void *arg)
{
	const bool metal = arg != NULL;
	const char *tests[] = { "--metal-render", "--metal-compute", "--metal-surface", "--metal-bundle", "--metal-device" };
	fprintf(stderr, "poplar-inject: test thread metal=%d starting\n", metal);
	sleep(2);
	if (access(POPLAR_GLTEST, X_OK) != 0) {
		fprintf(stderr, "poplar-inject: %s not executable (errno=%d)\n", POPLAR_GLTEST, errno);
		return NULL;
	}
	for (unsigned i = 0; i < (metal ? sizeof(tests) / sizeof(tests[0]) : 1u); i++) {
		const char *test = metal ? tests[i] : "4";
		char *argv[] = { (char *)POPLAR_GLTEST, (char *)test, NULL };
		pid_t pid = 0;
		fprintf(stderr, "poplar-inject: launching gl_test %s\n", test);
		int err = posix_spawn(&pid, POPLAR_GLTEST, NULL, NULL, argv, environ);
		if (err != 0) {
			fprintf(stderr, "poplar-inject: posix_spawn %s failed (%d)\n", POPLAR_GLTEST, err);
			continue;
		}
		fprintf(stderr, "poplar-inject: spawned %s (pid=%d)\n", POPLAR_GLTEST, (int)pid);
		int status = 0;
		pid_t waited;
		do {
			waited = waitpid(pid, &status, 0);
		} while (waited < 0 && errno == EINTR);
		if (waited < 0) {
			fprintf(stderr, "poplar-inject: waitpid(%d) failed (errno=%d)\n", (int)pid, errno);
		} else {
			fprintf(stderr, "poplar-inject: gl_test %s finished (pid=%d status=0x%x)\n", test, (int)pid, status);
		}
	}
	return NULL;
}

/* The name of a file that belongs to this boot alone. */
static bool
this_boot(const char *begins, char *path, size_t length)
{
	char boot_uuid[37] = {0};
	size_t size = sizeof(boot_uuid);

	if (sysctlbyname("kern.bootsessionuuid", boot_uuid, &size, NULL, 0) != 0 || size != sizeof(boot_uuid) ||
	    boot_uuid[36] != '\0' || strspn(boot_uuid, "0123456789abcdefABCDEF-") != 36 ||
	    strpbrk(boot_uuid, "123456789abcdefABCDEF") == NULL) {
		return false;
	}
	return snprintf(path, length, "%s%s", begins, boot_uuid) < (int)length;
}

/* gl_test with one way to run it; one that does not come to an end within `most` seconds is ended. */
static void
test_run(const char *way, const char *which, unsigned most)
{
	char *argv[] = { (char *)POPLAR_GLTEST, (char *)way, (char *)which, NULL };
	pid_t pid = 0, ended = 0;
	int status = 0, err = posix_spawn(&pid, POPLAR_GLTEST, NULL, NULL, argv, environ);
	unsigned tenths = 0;

	if (err != 0) {
		fprintf(stderr, "poplar-why: [10C.58] %s: not started (%d)\n", way, err);
		return;
	}
	while (((ended = waitpid(pid, &status, WNOHANG)) == 0 || (ended < 0 && errno == EINTR)) && tenths++ < most * 10) {
		usleep(100000);
	}
	if (ended == 0) {
		kill(pid, SIGKILL);
		(void)waitpid(pid, &status, 0);
	}
	fprintf(stderr, "poplar-why: [10C.58] %s %s: pid %d %s after %u.%u s, status %#x\n", way, which != NULL ? which : "", (int)pid,
	    ended == 0 ? "WAS ENDED" : "ended", tenths / 10, tenths % 10, status);
}

/*
 * Tests that run once a boot, when the boot's own work is over, in processes of their own. Boot argument "vidtest=1"
 * (with "-vid"): the video chip decodes two clips (video/video_test.c). "cart" (Stage 10C.49): the same layers drawn by
 * CoreAnimation with OpenGL ES and then with Metal, off the screen (ca_compare.m).
 */
enum { TEST_VIDEO = 1, TEST_CART = 2 };

static void *
late_tests_thread(void *arg)
{
	uintptr_t wanted = (uintptr_t)arg;
	char marker[64];
	int fd;

	if (!this_boot("/tmp/.poplar_ca_test.", marker, sizeof(marker)) ||
	    (fd = open(marker, O_CREAT | O_EXCL | O_WRONLY, 0644)) < 0) {
		fprintf(stderr, "poplar-why: [10C.51] not run: it has been in this boot, or no marker (errno %d)\n", errno);
		return NULL;
	}
	close(fd);
	sleep(90);
	if (wanted & TEST_VIDEO) {
		test_run("--video", NULL, 90);
	}
	if (wanted & TEST_CART) {
		test_run("--ca", "gl", 120);
		test_run("--ca", "metal", 120);
	}
	return NULL;
}

static void
maybe_run_gltest(bool metal)
{
	static int started[2];
	if (started[metal]) {
		return;
	}
	char boot_marker[64];
	const char *marker = POPLAR_GLTEST_MARKER;
	if (metal) {
		marker = this_boot("/tmp/.poplar_metal_test.", boot_marker, sizeof(boot_marker)) ? boot_marker : NULL;
		if (marker == NULL) {
			fprintf(stderr, "poplar-inject: Metal boot UUID unavailable, using process guard\n");
		}
	}
	fprintf(stderr, "poplar-inject: test requested metal=%d marker=%s\n",
	    metal, marker ? marker : "(process only)");
	int fd = marker ? open(marker, O_CREAT | O_EXCL | O_WRONLY, 0644) : -1;
	if (marker && fd < 0) {
		int error = errno;
		fprintf(stderr, "poplar-inject: test marker open failed errno=%d\n", error);
		if (error == EEXIST) {
			return;
		}
	}
	if (fd >= 0) {
		close(fd);
	}
	started[metal] = 1;
	pthread_t th;
	int err = pthread_create(&th, NULL, gltest_thread, metal ? &started[metal] : NULL);
	if (err == 0) {
		fprintf(stderr, "poplar-inject: test thread created metal=%d\n", metal);
		pthread_detach(th);
	} else {
		fprintf(stderr, "poplar-inject: failed to start gl_test thread error=%d\n", err);
		started[metal] = 0;
		if (fd >= 0 && unlink(marker) != 0) {
			fprintf(stderr, "poplar-inject: failed to release test marker errno=%d\n", errno);
		}
	}
}

static io_service_t
wait_for_gpu_service(void)
{
	io_service_t gpu = 0;

	for (int i = 0; i < 120; i++) {
		gpu = IOServiceGetMatchingService(0, IOServiceMatching("PoplarGPU"));
		if (gpu == 0) {
			gpu = IOServiceGetMatchingService(0, IOServiceMatching("RedwoodGPU"));
		}
		if (gpu != 0) {
			break;
		}
		usleep(100000);
	}
	return gpu;
}

/* CoverSheetBackgroundView force-unwraps MetalContext.shared. Its controller
 * also force-casts the view in lifecycle and ArtworkContainer callbacks. */
static void
media_load_view(id self, SEL cmd)
{
	(void)cmd;
	id artwork = poster_send0(poster_send0((id)objc_getClass("MRUArtworkView"), "alloc"), "init");
	if (!artwork) {
		fprintf(stderr, "poplar-inject: [d14g14] UIKit artwork init failed\n");
		artwork = poster_send0(poster_send0((id)objc_getClass("UIView"), "alloc"), "init");
	}
	((void (*)(id, SEL, id))objc_msgSend)(self, sel_registerName("setView:"), artwork);
	fprintf(stderr, "poplar-inject: [d14g14] UIKit artwork loaded=%s\n",
	    artwork ? object_getClassName(artwork) : "nil");
	((void (*)(id, SEL))objc_msgSend)(artwork, sel_registerName("release"));
}

static id
media_artwork(id self, SEL cmd)
{
	(void)cmd;
	id view = poster_send0(self, "view");
	return ((BOOL (*)(id, SEL, Class))objc_msgSend)(view, sel_registerName("isKindOfClass:"),
	    objc_getClass("MRUArtworkView")) ? view : nil;
}

static void
media_visibility(id self, SEL cmd, BOOL visible)
{
	(void)cmd;
	((void (*)(id, SEL, BOOL))objc_msgSend)(media_artwork(self, cmd), sel_registerName("setHidden:"), !visible);
}

static void
media_remote_fallback(const char *args)
{
	if (bootarg_has(args, "mrufallback=0")) return;
	const char *name = "_TtC13MediaRemoteUI34CoverSheetBackgroundViewController";
	Class cls = objc_getClass(name), base = objc_getClass("UIViewController");
	Class artwork = objc_getClass("MRUArtworkView"), view = objc_getClass("UIView");
	Class ancestor = artwork;
	while (ancestor && ancestor != view) ancestor = class_getSuperclass(ancestor);
	if (!cls || !base || !view || ancestor != view || class_getSuperclass(cls) != base) {
		fprintf(stderr, "poplar-inject: [d14g14] UIKit artwork classes differ controller=%d artwork=%d base=%s\n",
		    cls != NULL, artwork != NULL, cls ? class_getName(class_getSuperclass(cls)) : "nil");
		return;
	}
	struct {
		const char *sel, *types;
		IMP imp;
		Method method;
	} hooks[] = {
		{ "loadView", "v@:", (IMP)media_load_view, NULL },
		{ "artworkView", "@@:", (IMP)media_artwork, NULL },
		{ "setArtworkVisible:", "v@:B", (IMP)media_visibility, NULL },
		{ "viewDidLoad", "v@:", NULL, NULL },
		{ "viewWillAppear:", "v@:B", NULL, NULL },
		{ "viewDidDisappear:", "v@:B", NULL, NULL },
		{ "traitCollectionDidChange:", "v@:@", NULL, NULL },
	};
	for (size_t i = 0; i < sizeof(hooks)/sizeof(hooks[0]); i++) {
		hooks[i].method = objc_method_of("MediaRemoteUI", name, false, hooks[i].sel, hooks[i].types);
		if (!hooks[i].method) return;
		if (!hooks[i].imp) {
			Method inherited = objc_method_of("MediaRemoteUI", "UIViewController", false, hooks[i].sel, hooks[i].types);
			if (!inherited) return;
			hooks[i].imp = method_getImplementation(inherited);
		}
	}
	for (size_t i = 0; i < sizeof(hooks)/sizeof(hooks[0]); i++) {
		class_replaceMethod(cls, method_getName(hooks[i].method), hooks[i].imp, method_getTypeEncoding(hooks[i].method));
	}
	fprintf(stderr, "poplar-inject: [d14g14] UIKit artwork fallback armed\n");
}

static void (*original_enqueue)(id, SEL, CMSampleBufferRef);
static void (*original_rate)(id, SEL, float);
static BOOL (*original_active)(id, SEL, BOOL, id *);

static void
media_enqueue(id layer, SEL cmd, CMSampleBufferRef sample)
{
	static unsigned calls;
	unsigned n = __atomic_fetch_add(&calls, 1, __ATOMIC_RELAXED);
	if (sample && (n < 16 || (n < 3600 && n % 120 == 0))) {
		CMTime pts = CMSampleBufferGetPresentationTimeStamp(sample);
		CMTimebaseRef tb = ((CMTimebaseRef (*)(id,SEL))objc_msgSend)(layer,sel_registerName("controlTimebase"));
		CMTime now = tb ? CMTimebaseGetTime(tb) : kCMTimeInvalid;
		fprintf(stderr,"poplar-inject: [d14g15] enqueue n=%u pts=%lld/%d clock=%lld/%d rate=%.3f ready=%d ticks=%llu\n",
		    n,(long long)pts.value,pts.timescale,(long long)now.value,now.timescale,
		    tb ? CMTimebaseGetRate(tb) : 0.,CMSampleBufferDataIsReady(sample),(unsigned long long)mach_absolute_time());
	}
	original_enqueue(layer,cmd,sample);
}

struct player_probe {
	id       player;        /* retained until the last look */
	unsigned number, looks;
};

/* Is a player that was told to play playing? Six looks in 20 s: its clock, and what it waits for. */
static void
player_look(void *arg)
{
	static const unsigned next_ms[] = { 1000, 1500, 2500, 5000, 10000 };
	struct player_probe *probe = arg;
	id player = probe->player;
	id item = ((id (*)(id, SEL))objc_msgSend)(player, sel_registerName("currentItem"));
	id error = item ? ((id (*)(id, SEL))objc_msgSend)(item, sel_registerName("error")) : NULL;
	CFStringRef reason = (CFStringRef)(void *)((id (*)(id, SEL))objc_msgSend)(player,
	    sel_registerName("reasonForWaitingToPlay"));
	CMTime now = ((CMTime (*)(id, SEL))objc_msgSend)(player, sel_registerName("currentTime"));
	char why[64] = "-";

	if (reason) {
		(void)CFStringGetCString(reason, why, sizeof(why), kCFStringEncodingUTF8);
	}
	fprintf(stderr, "poplar-inject: [10C.7] player %u look %u time=%.2f rate=%.2f control=%ld wait=%s item=%ld keepup=%d empty=%d error=%ld ticks=%llu\n",
	    probe->number, probe->looks, CMTimeGetSeconds(now),
	    ((float (*)(id, SEL))objc_msgSend)(player, sel_registerName("rate")),
	    ((long (*)(id, SEL))objc_msgSend)(player, sel_registerName("timeControlStatus")), why,
	    item ? ((long (*)(id, SEL))objc_msgSend)(item, sel_registerName("status")) : -1l,
	    item ? ((BOOL (*)(id, SEL))objc_msgSend)(item, sel_registerName("isPlaybackLikelyToKeepUp")) : 0,
	    item ? ((BOOL (*)(id, SEL))objc_msgSend)(item, sel_registerName("isPlaybackBufferEmpty")) : 0,
	    error ? ((long (*)(id, SEL))objc_msgSend)(error, sel_registerName("code")) : 0l,
	    (unsigned long long)mach_absolute_time());
	if (probe->looks < sizeof(next_ms) / sizeof(next_ms[0])) {
		dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, (int64_t)next_ms[probe->looks++] * NSEC_PER_MSEC),
		    dispatch_get_main_queue(), probe, player_look);
		return;
	}
	CFRelease((CFTypeRef)(void *)player);
	free(probe);
}

static void
media_rate(id player, SEL cmd, float rate)
{
	static unsigned calls;
	if (__atomic_fetch_add(&calls,1,__ATOMIC_RELAXED)<32) {
		CMTime now = ((CMTime (*)(id,SEL))objc_msgSend)(player,sel_registerName("currentTime"));
		fprintf(stderr,"poplar-inject: [d14g15] player rate=%.3f time=%lld/%d ticks=%llu\n",
		    rate,(long long)now.value,now.timescale,(unsigned long long)mach_absolute_time());
	}
	original_rate(player,cmd,rate);
	static unsigned players;
	if (rate > 0 && class_getInstanceMethod(object_getClass(player), sel_registerName("reasonForWaitingToPlay"))) {
		unsigned number = __atomic_fetch_add(&players, 1, __ATOMIC_RELAXED);
		struct player_probe *probe = number < 8 ? calloc(1, sizeof(*probe)) : NULL;
		if (probe) {
			probe->player = (id)(void *)CFRetain((CFTypeRef)(void *)player);
			probe->number = number;
			dispatch_async_f(dispatch_get_main_queue(), probe, player_look);
		}
	}
}

static BOOL
media_active(id session, SEL cmd, BOOL active, id *error)
{
	BOOL ok = original_active(session,cmd,active,error);
	static unsigned calls;
	if (__atomic_fetch_add(&calls,1,__ATOMIC_RELAXED)<32)
		fprintf(stderr,"poplar-inject: [d14g17] audio process=%s pid=%d active=%d ok=%d ticks=%llu\n",
		    getprogname(),getpid(),active,ok,(unsigned long long)mach_absolute_time());
	return ok;
}

static BOOL (*original_options)(id, SEL, BOOL, unsigned long, id *);

static BOOL
media_options(id session, SEL cmd, BOOL active, unsigned long options, id *error)
{
	static unsigned calls;
	unsigned n = __atomic_fetch_add(&calls, 1u, __ATOMIC_RELAXED);
	if (n < 48) fprintf(stderr, "poplar-inject: [d14g17] activation process=%s pid=%d begin=%u active=%d options=%lu ticks=%llu\n",
	    getprogname(), getpid(), n, active, options, (unsigned long long)mach_absolute_time());
	BOOL ok = original_options(session, cmd, active, options, error);
	if (n < 48) fprintf(stderr, "poplar-inject: [d14g17] activation process=%s pid=%d end=%u ok=%d ticks=%llu\n",
	    getprogname(), getpid(), n, ok, (unsigned long long)mach_absolute_time());
	return ok;
}

static void
media_trace(void *unused)
{
	(void)unused;
	static unsigned tries;
	Class layer = objc_getClass("AVSampleBufferDisplayLayer"), player = objc_getClass("AVPlayer");
	Method m = class_getInstanceMethod(layer,sel_registerName("enqueueSampleBuffer:"));
	if (!original_enqueue && m && class_getInstanceMethod(layer,sel_registerName("controlTimebase"))) {
		original_enqueue = (void (*)(id,SEL,CMSampleBufferRef))method_getImplementation(m);
		method_setImplementation(m,(IMP)media_enqueue);
	}
	m = class_getInstanceMethod(player,sel_registerName("setRate:"));
	if (!original_rate && m && class_getInstanceMethod(player,sel_registerName("currentTime"))) {
		original_rate = (void (*)(id,SEL,float))method_getImplementation(m);
		method_setImplementation(m,(IMP)media_rate);
	}
	m = class_getInstanceMethod(objc_getClass("AVAudioSession"),sel_registerName("setActive:error:"));
	if (!original_active && m) {
		original_active = (BOOL (*)(id,SEL,BOOL,id *))method_getImplementation(m);
		method_setImplementation(m,(IMP)media_active);
	}
	m = class_getInstanceMethod(objc_getClass("AVAudioSession"),sel_registerName("setActive:withOptions:error:"));
	if (!original_options && m && method_getNumberOfArguments(m) == 5) {
		original_options = (BOOL (*)(id,SEL,BOOL,unsigned long,id *))method_getImplementation(m);
		method_setImplementation(m,(IMP)media_options);
		fprintf(stderr,"poplar-inject: [d14g16] activation options armed\n");
	}
	if (++tries == 1 || tries == 12)
		fprintf(stderr,"poplar-inject: [d14g15] media hooks enqueue=%d rate=%d audio=%d\n",
		    !!original_enqueue,!!original_rate,!!original_active);
	if (tries < 12 && (!original_enqueue || !original_rate || !original_active || !original_options))
		dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW,5LL*NSEC_PER_SEC),dispatch_get_main_queue(),NULL,media_trace);
}

static void
console_say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* launchd gives daemons no stderr worth reading; the kernel log keeps this. */
static void
console_say(const char *fmt, ...)
{
	char line[256];
	va_list ap;
	int fd;

	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	syslog(LOG_NOTICE, "%s", line);
	fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);
	if (fd >= 0) {
		(void)write(fd, line, strlen(line));
		close(fd);
	}
}

static Method
checked_method(const char *cls, const char *sel, const char *types)
{
	Class c = objc_getClass(cls);
	Method m = c != Nil ? class_getInstanceMethod(c, sel_registerName(sel)) : NULL;
	const char *have = m != NULL ? method_getTypeEncoding(m) : NULL;

	if (have == NULL || strcmp(have, types) != 0) {
		console_say("poplar-inject: [10B.8] -[%s %s] types=%s, left alone\n", cls, sel,
		    have != NULL ? have : "missing");
		return NULL;
	}
	return m;
}

/*
 * -[CLMescalSigner initInSilo:] sets up FairPlay SAP with fairplayd, which never
 * answers on this phone, and locationd then answers nobody: Maps waits for its
 * authorization status on the main thread. Without a signer locationd goes on and
 * sends its data unsigned. Idea from frxncyyy/ios-denniz (MIT) via HakiOS.
 */
static id
mescal_init_in_silo(id self, SEL sel, id silo)
{
	static int told;

	(void)sel;
	(void)silo;
	if (!told) {
		told = 1;
		console_say("poplar-inject: [10B.8] locationd Mescal signer refused\n");
	}
	((void (*)(id, SEL))objc_msgSend)(self, sel_registerName("release"));
	return nil;
}

static void
locationd_fixes(void)
{
	Method m = checked_method("CLMescalSigner", "initInSilo:", "@24@0:8@16");

	if (m != NULL) {
		method_setImplementation(m, (IMP)mescal_init_in_silo);
		console_say("poplar-inject: [10B.8] locationd starts without fairplayd\n");
	}
}

/*
 * dasd walks its widget budgets from the stored date to now in 15 minute slots
 * and asks coreduetd as it goes. A date from a boot that started in 1970 is about
 * two million slots. With no date it takes one slot and stores the present, so
 * report a date more than 30 days old as none. The file itself is not touched.
 */
#define DASD_MAX_AGE    (30.0 * 86400.0)

static id (*original_last_modulation)(id, SEL);

static id
dasd_last_modulation(id self, SEL sel)
{
	id date = original_last_modulation(self, sel);
	double age;

	if (date == nil) {
		return nil;
	}
	age = -((double (*)(id, SEL))objc_msgSend)(date, sel_registerName("timeIntervalSinceNow"));
	if (age <= DASD_MAX_AGE) {
		return date;
	}
	console_say("poplar-inject: [10B.8] dasd budget date %.0f days old ignored\n", age / 86400.0);
	return nil;
}

static void
dasd_fixes(void)
{
	Method m = checked_method("_DASDefaultsBudgetPersistence", "lastModulationDate", "@16@0:8");

	if (m != NULL) {
		original_last_modulation = (id (*)(id, SEL))method_getImplementation(m);
		method_setImplementation(m, (IMP)dasd_last_modulation);
		console_say("poplar-inject: [10B.8] dasd budget date check armed\n");
	}
}

/*
 * vmd (Visual Voicemail) asks CommCenter for the lines in use. This root has no
 * CommCenter, so the answer is always nil and is never kept. -contexts tells its
 * listeners "changed" after every such question, each listener asks -contexts
 * again, and this goes round without end: over half a core. Nothing that was
 * asked and not answered has changed, so the listeners are not told of it.
 */
static id (*original_fetch_contexts)(id, SEL);
static void (*original_tell_listeners)(id, SEL, SEL);
static __thread bool vmd_unanswered;

static id
vmd_fetch_contexts(id self, SEL sel)
{
	id contexts = original_fetch_contexts(self, sel);

	vmd_unanswered = contexts == nil;
	return contexts;
}

static void
vmd_tell_listeners(id self, SEL sel, SEL what)
{
	static int told;
	bool unanswered = vmd_unanswered;

	vmd_unanswered = false;
	if (unanswered && what == sel_registerName("activeSubscriptionsDidChange")) {
		if (!told) {
			told = 1;
			console_say("poplar-inject: [10C.9] vmd has no lines, listeners not told\n");
		}
		return;
	}
	original_tell_listeners(self, sel, what);
}

static void
vmd_fixes(void)
{
	Method fetch = checked_method("VMTelephonyClient", "fetchContexts", "@16@0:8");
	Method tell = checked_method("VMTelephonyClient", "performSelectorOnDelegates:", "v24@0:8:16");

	if (fetch != NULL && tell != NULL) {
		original_fetch_contexts = (id (*)(id, SEL))method_getImplementation(fetch);
		original_tell_listeners = (void (*)(id, SEL, SEL))method_getImplementation(tell);
		method_setImplementation(tell, (IMP)vmd_tell_listeners);
		method_setImplementation(fetch, (IMP)vmd_fetch_contexts);
		console_say("poplar-inject: [10C.9] vmd question loop check armed\n");
	}
}

/*
 * accessoryupdaterd fetches Apple's list of every Smart Home (CHIP) accessory after each start and has
 * trustd check the signature of each: most of a core for minutes. Answered as its own code answers when
 * there are no certificates to check with: no records. Only firmware for such accessories needs them.
 */
static void
accessory_no_metadata(id self, SEL sel, id group)
{
	(void)sel;
	console_say("poplar-inject: [10C.10] accessory list not fetched\n");
	((void (*)(id, SEL, id, id))objc_msgSend)(self,
	    sel_registerName("processCHIPAccessoriesRecords:productGroup:"), NULL, group);
}

static void
accessoryupdaterd_fixes(void)
{
	(void)dlopen("/System/Library/PrivateFrameworks/UARPiCloud.framework/UARPiCloud", RTLD_LAZY);
	Method fetch = checked_method("UARPiCloudManager", "handleRemoteFetchRequestForCHIPAccessoriesMetadata:",
	    "v24@0:8@16");
	Method process = checked_method("UARPiCloudManager", "processCHIPAccessoriesRecords:productGroup:",
	    "v32@0:8@16@24");

	if (fetch != NULL && process != NULL) {
		method_setImplementation(fetch, (IMP)accessory_no_metadata);
		console_say("poplar-inject: [10C.10] accessory list check armed\n");
	}
}

/*
 * The lock screen places the date and the time by the kind of screen, and knows none of 375x667 without
 * a home button: the date then starts 5 points above the time and runs into it. 2 is 375x667 with one.
 */
static long
cover_sheet_category(id self, SEL sel)
{
	(void)self;
	(void)sel;
	return 2;
}

static void
cover_sheet_fixes(void)
{
	(void)dlopen("/System/Library/PrivateFrameworks/CoverSheetKit.framework/CoverSheetKit", RTLD_LAZY);
	Class c = objc_getClass("CSDeviceDetermination");
	Method m = c != Nil ? class_getClassMethod(c, sel_registerName("effectiveCategory")) : NULL;
	const char *types = m != NULL ? method_getTypeEncoding(m) : NULL;

	if (types == NULL || (strcmp(types, "q16@0:8") != 0 && strcmp(types, "Q16@0:8") != 0)) {
		console_say("poplar-inject: [10C.11] lock screen category types=%s, left alone\n",
		    types != NULL ? types : "missing");
		return;
	}
	method_setImplementation(m, (IMP)cover_sheet_category);
	console_say("poplar-inject: [10C.11] lock screen layout for 375x667\n");
}

/*
 * The screen is 375x667 points with an iPhone X's gestures, which no iPhone was, so SpringBoard takes it
 * for a zoomed iPhone X (320x693). By that it lays out the home screen, sizes the widgets, and tells
 * every app its safe area and its notch: a notch no status bar is made for, hence the red one. The answer
 * is found once and kept (dispatch_once), so 1, the iPhone 6 (375x667, no notch), is put there before
 * anybody asks. Only layouts go by it, the gestures do not.
 */
static void
springboard_screen_kind(void)
{
	const uint32_t *code = dlsym(RTLD_DEFAULT, "SBHScreenTypeForCurrentDevice");
	uintptr_t at[2];

	/* adrp x8; ldr x8, [x8, #once]; cmn x8, #1; b.ne; adrp x8; ldr x0, [x8, #kept] */
	if (code == NULL || (code[3] & 0xffc003ff) != 0xf9400108 || code[4] != 0xb100051f ||
	    (code[5] & 0xff00001f) != 0x54000001 || (code[7] & 0xffc003ff) != 0xf9400100) {
		console_say("poplar-inject: [10C.11] screen kind code differs, left alone\n");
		return;
	}
	for (int i = 0; i < 2; i++) {
		uint32_t page = code[2 + 4 * i], load = code[3 + 4 * i];
		int64_t pages = (int64_t)((page >> 5 & 0x7ffff) << 2 | (page >> 29 & 3));

		if ((page & 0x9f00001f) != 0x90000008) {
			console_say("poplar-inject: [10C.11] screen kind code differs, left alone\n");
			return;
		}
		pages -= pages >> 20 << 21;
		at[i] = ((uintptr_t)&code[2 + 4 * i] & ~(uintptr_t)0xfff) + (uintptr_t)(pages * 4096) +
		    (load >> 10 & 0xfff) * 8;
	}
	if (*(volatile long *)at[0] != 0) {
		console_say("poplar-inject: [10C.11] screen kind already found: %ld\n", *(volatile long *)at[1]);
		return;
	}
	*(volatile long *)at[1] = 1;
	__sync_synchronize();
	*(volatile long *)at[0] = -1;
	console_say("poplar-inject: [10C.11] screen kind for 375x667: %ld\n",
	    ((long (*)(void))(uintptr_t)code)());
}

typedef struct { double top, left, bottom, right; } screen_insets;
typedef struct { double x, y, width, height; } screen_rect;

/*
 * The iPhone 6 has a home button, so its safe area ends at the screen's end and the home bar lies over
 * the apps' toolbars. Apps are given the room for the bar, as much as an iPhone with one has when it is
 * held sideways: 21 points. The top stays at the status bar's 20.
 */
#define HOME_BAR_ROOM   21.0

static id (*original_edge_info)(id, SEL);

static id
springboard_edge_info(id self, SEL sel)
{
	static id with_bar;
	static dispatch_once_t once;
	id info = original_edge_info(self, sel);

	if (info == nil) {
		return nil;
	}
	dispatch_once(&once, ^{
		double room = HOME_BAR_ROOM;
		id made = ((id (*)(id, SEL))objc_msgSend)(info, sel_registerName("copy"));
		id insets = ((id (*)(Class, SEL))objc_msgSend)(
		    objc_getClass("UISApplicationSupportDisplayEdgeInsetsWrapper"), sel_registerName("alloc"));
		CFNumberRef allowance = CFNumberCreate(NULL, kCFNumberDoubleType, &room);

		insets = ((id (*)(id, SEL, double, double, double, double))objc_msgSend)(insets,
		    sel_registerName("initWithTop:left:bottom:right:"), 20.0, 0.0, room, 0.0);
		((void (*)(id, SEL, id))objc_msgSend)(made, sel_registerName("setSafeAreaInsetsPortrait:"), insets);
		((void (*)(id, SEL, id))objc_msgSend)(made, sel_registerName("setHomeAffordanceOverlayAllowance:"),
		    (id)allowance);
		CFRelease(allowance);
		with_bar = made;
		console_say("poplar-inject: [10C.12] apps keep %.0f points clear for the home bar\n", room);
	});
	return with_bar;
}

static void
home_bar_fixes(void)
{
	Class c = objc_getClass("UISApplicationSupportDisplayEdgeInfo");
	Method m = c != Nil ? class_getClassMethod(c, sel_registerName("sb_thisDeviceDisplayEdgeInfo")) : NULL;

	if (m == NULL || strcmp(method_getTypeEncoding(m), "@16@0:8") != 0 ||
	    checked_method("UISApplicationSupportDisplayEdgeInfo", "setSafeAreaInsetsPortrait:", "v24@0:8@16") == NULL ||
	    checked_method("UISApplicationSupportDisplayEdgeInfo", "setHomeAffordanceOverlayAllowance:",
	    "v24@0:8@16") == NULL ||
	    checked_method("UISApplicationSupportDisplayEdgeInsetsWrapper", "initWithTop:left:bottom:right:",
	    "@48@0:8d16d24d32d40") == NULL) {
		console_say("poplar-inject: [10C.12] room for the home bar left alone\n");
		return;
	}
	original_edge_info = (id (*)(id, SEL))method_getImplementation(m);
	method_setImplementation(m, (IMP)springboard_edge_info);
}

/*
 * On the iPhone 6's home screen the last row's names end 34 points above the dock and the Search button,
 * 30 high, starts 7 points inside them. The six rows are moved up and a point and a half closer together.
 */
static void (*original_layout_insets)(id, SEL, screen_insets);

static void
home_screen_insets(id self, SEL sel, screen_insets in)
{
	if (in.top == 30 && in.left == 27 && in.bottom == 137 && in.right == 27) {
		static int told;

		in.top = 24;
		in.bottom = 150;
		if (!told) {
			told = 1;
			console_say("poplar-inject: [10C.12] home screen rows moved clear of Search\n");
		}
	}
	original_layout_insets(self, sel, in);
}

/*
 * The lock screen has no size and no place for the flashlight and camera buttons on a 375x667 screen,
 * as the iPhones with one had none: both are 0, a button of no size in the corner. They get the size an
 * iPhone X gives them, and its distance from the sides.
 */
static void (*original_quick_actions)(id, SEL);

static void
quick_actions_layout(id self, SEL sel)
{
	static const char *const buttons[] = { "flashlightButton", "cameraButton" };
	const double size = 50, from_side = 46, from_bottom = 40;
	double (*inset)(id, SEL) = (double (*)(id, SEL))objc_msgSend;
	static int told;

	original_quick_actions(self, sel);
	if (inset(self, sel_registerName("_insetX")) != 0 || inset(self, sel_registerName("_insetY")) != 0) {
		return;
	}
	screen_rect whole = ((screen_rect (*)(id, SEL))objc_msgSend)(self, sel_registerName("bounds"));
	for (int i = 0; i < 2; i++) {
		id button = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName(buttons[i]));

		if (button == nil) {
			continue;
		}
		screen_rect at = ((screen_rect (*)(id, SEL))objc_msgSend)(button, sel_registerName("frame"));
		bool left = at.x + at.width / 2 < whole.x + whole.width / 2;

		at.x += left ? from_side : -(from_side + size);
		at.y -= from_bottom + size;
		at.width += size;
		at.height += size;
		((void (*)(id, SEL, screen_rect))objc_msgSend)(button, sel_registerName("setFrame:"), at);
		if (told < 2) {
			told++;
			console_say("poplar-inject: [10C.12] %s at %.0f,%.0f %.0fx%.0f of %.0fx%.0f\n", buttons[i], at.x,
			    at.y, at.width, at.height, whole.width, whole.height);
		}
	}
}

static void
springboard_layout_fixes(void)
{
	(void)dlopen("/System/Library/PrivateFrameworks/CoverSheet.framework/CoverSheet", RTLD_LAZY);
	Method rows = checked_method("SBIconListGridLayoutConfiguration", "setPortraitLayoutInsets:",
	    "v48@0:8{UIEdgeInsets=dddd}16");
	Method quick = checked_method("CSQuickActionsView", "_layoutQuickActionButtons", "v16@0:8");

	home_bar_fixes();
	if (rows != NULL) {
		original_layout_insets = (void (*)(id, SEL, screen_insets))method_getImplementation(rows);
		method_setImplementation(rows, (IMP)home_screen_insets);
	}
	if (quick != NULL && checked_method("CSQuickActionsView", "_insetX", "d16@0:8") != NULL &&
	    checked_method("CSQuickActionsView", "_insetY", "d16@0:8") != NULL &&
	    checked_method("CSQuickActionsView", "flashlightButton", "@16@0:8") != NULL &&
	    checked_method("CSQuickActionsView", "cameraButton", "@16@0:8") != NULL) {
		original_quick_actions = (void (*)(id, SEL))method_getImplementation(quick);
		method_setImplementation(quick, (IMP)quick_actions_layout);
	}
	console_say("poplar-inject: [10C.12] layouts for 375x667 without a home button armed\n");
}

/* The home screen's own override of the same, left from before the above was found. */
static CFStringRef
springboard_screen_type(id self, SEL sel)
{
	(void)self;
	(void)sel;
	return CFSTR("N61");
}

static void
springboard_fixes(void)
{
	Class defaults = objc_getClass("SBHomeScreenDefaults");

	springboard_screen_kind();
	cover_sheet_fixes();
	springboard_layout_fixes();
	/* its +initialize gives the class its getters: let that go first */
	if (defaults != Nil) {
		(void)((Class (*)(Class, SEL))objc_msgSend)(defaults, sel_registerName("class"));
	}
	Method get = checked_method("SBHomeScreenDefaults", "overriddenScreenType", "@@:");
	if (get != NULL) {
		method_setImplementation(get, (IMP)springboard_screen_type);
		console_say("poplar-inject: [10C.10] home screen layout for 375x667\n");
	}
}

extern void poplar_downloads_fixes(void);               /* poplar_downloads.m */

/*
 * sharingd (Stage 10C.42) asks before all else whether Bluetooth is on, and waits for the answer. There is no Bluetooth
 * here, bluetoothd ends again and again and never answers, so sharingd never began, and every app whose share button
 * was touched waited for sharingd. No controller, and no error, is what it takes for "off".
 */
static id
no_bluetooth_controller(id self, SEL name, id endpoint, id *error)
{
	static bool said;

	(void)self; (void)name; (void)endpoint;
	if (error != NULL) {
		*error = NULL;
	}
	if (!said) {
		said = true;
		fprintf(stderr, "poplar-why: [10C.42] sharingd is told that there is no Bluetooth\n");
	}
	return NULL;
}

static void
sharingd_fixes(void)
{
	Method method = class_getClassMethod(objc_getClass("CBController"), sel_registerName("controllerInfoWithEndpoint:error:"));

	if (method == NULL) {
		fprintf(stderr, "poplar-why: [10C.42] sharingd: +[CBController controllerInfoWithEndpoint:error:] NOT FOUND\n");
		return;
	}
	method_setImplementation(method, (IMP)no_bluetooth_controller);
}

/* userland/video/poplar_decoder.c */
extern void poplar_decoder_register(void);
extern void poplar_encoder_list(void);        /* poplar_encoder.c */
extern void (*poplar_encoder_began)(void);     /* poplar_encoder.c */

/*
 * Stage 10C.63, screen recording: the video's encoder is there, and no picture comes to it. Its pictures are to come by a display
 * that is none: mediaserverd has up to three of them ("virtual framebuffers", MediaToolbox) and starts one, tells backboardd over
 * XPC that a display was plugged in, CoreAnimation there mirrors the screen onto it, and gives each picture back to mediaserverd.
 * Which of these steps fails is written down on both sides. The addresses are those of 20H392; each is looked at before it is used.
 */
#define VFB_FRAMEBUFS           0x1dd2e0928UL   /* mediaserverd, _vfblocal_getFramebufs.framebufs, and their count */
#define VFB_COUNT               0x1dd2e0930UL
#define VFB_REMOTE_COUNT        0x1dd2de690UL   /* backboardd, _FigVirtualFramebufferGetRemoteFramebufs.framebufCount */
#define VFB_PROCESS             0x1dd2e0948UL   /* 1 mediaserverd, 2 a client of it */
#define IOMFB_VIRT_FUNCS        0x1e20eeb60UL   /* IOMobileFramebuffer's copy of the functions of MediaToolbox */
#define IOMFB_VIRT_COUNT        0x1e20eeaf0UL
#define IOMFB_INFOS             0x1e20eec38UL   /* 0xa0 bytes for each display: at 8 its kind (2 wireless), at 0x98 the main one */
#define IOMFB_INFO_COUNT        0x1e20ef638UL

static bool
cache_slide_find(void)
{
	size_t length = 0;
	const void *cache = get_shared_cache_range(&length);

	if (cache == NULL) {
		return false;
	}
	cache_slide = (uintptr_t)cache - CACHE_BASE;
	return true;
}

/*
 * Stage 10C.65, screen recording: pictures come, and nothing is saved. In replayd every AVAssetWriter fails before its first
 * picture, and a new one is made for the next; the alert says no more than that. So its error is written down with those under
 * it, and with them what CoreMedia signals inside meanwhile, in replayd and in mediaserverd: it keeps the last one of each
 * process with their count (_figRecordLastSignaledErrorInfo), which is only read here.
 */
#define FN_FIG_SIGNAL_ERROR     0x1915c2638UL   /* FigSignalErrorAt: says whether the two below are where they should be */
#define FIG_LAST_ERROR          0x1e1ddd7c8UL   /* int32_t */
#define FIG_ERROR_COUNT         0x1e1ddd928UL
#define SIGNALS                 24

static bool
signals_there(void)
{
	return cache_slide_find() && (uintptr_t)dlsym(RTLD_DEFAULT, "FigSignalErrorAt") == FN_FIG_SIGNAL_ERROR + cache_slide;
}

static void *
signals_watch(void *who)
{
	const volatile int32_t *last = (const volatile int32_t *)(FIG_LAST_ERROR + cache_slide);
	const volatile uint32_t *count = (const volatile uint32_t *)(FIG_ERROR_COUNT + cache_slide);
	struct { int32_t error; unsigned times; } seen[SIGNALS];
	const uint32_t first = *count;
	uint32_t before = first;
	unsigned kinds = 0, more = 0;

	for (unsigned turn = 0; turn < 24000; turn++) {
		const uint32_t now = *count;
		if (now != before) {
			const int32_t error = *last;
			unsigned i = 0;

			before = now;
			while (i < kinds && seen[i].error != error) {
				i++;
			}
			if (i == kinds && kinds < SIGNALS) {
				seen[kinds].error = error;
				seen[kinds++].times = 0;
			}
			if (i < SIGNALS) {
				seen[i].times++;
			} else {
				more++;
			}
		}
		usleep(250);
	}
	fprintf(stderr, "poplar-why: [10C.65] recorder: %s: CoreMedia signalled %u errors, %u kinds seen, %u more\n", (const char *)who,
	    before - first, kinds, more);
	for (unsigned i = 0; i < kinds; i++) {
		fprintf(stderr, "poplar-why: [10C.65] recorder: %s: ERROR %d, seen %u times\n", (const char *)who, seen[i].error, seen[i].times);
	}
	return NULL;
}

/* Four times in a process: the test of the encoder at the start is one, and more than one try is written down. */
static void
signals_begin(const char *who)
{
	static uint64_t ends;
	static unsigned times;
	pthread_t thread;
	const uint64_t now = clock_gettime_nsec_np(CLOCK_MONOTONIC);
	uint64_t was = __atomic_load_n(&ends, __ATOMIC_RELAXED);

	if (now < was || times >= 4 || !__atomic_compare_exchange_n(&ends, &was, now + 15000000000ull, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
		return;
	}
	times++;
	if (!signals_there()) {
		fprintf(stderr, "poplar-why: [10C.65] recorder: %s: CoreMedia's errors are NOT where they should be\n", who);
	} else if (pthread_create(&thread, NULL, signals_watch, (void *)(uintptr_t)who) == 0) {
		pthread_detach(thread);
	}
}

static unsigned recorder_lines;

/* What an object says of itself, in lines the kernel does not cut. */
static void
recorder_say(const char *what, id object)
{
	id text = object != nil ? ((id (*)(id, SEL))objc_msgSend)(object, sel_registerName("description")) : nil;
	const char *all = text != nil ? ((const char *(*)(id, SEL))objc_msgSend)(text, sel_registerName("UTF8String")) : NULL;
	char line[161];

	if (all == NULL) {
		all = "nothing";
	}
	for (unsigned part = 0; part < 6 && (*all != '\0' || part == 0); part++) {
		size_t n = 0;
		for (; n < sizeof(line) - 1 && all[n] != '\0'; n++) {
			line[n] = all[n] >= ' ' && all[n] < 127 ? all[n] : ' ';
		}
		line[n] = '\0';
		all += n;
		if (__atomic_fetch_add(&recorder_lines, 1, __ATOMIC_RELAXED) < 120) {
			fprintf(stderr, "poplar-why: [10C.65] recorder: %s%s: %s\n", what, part != 0 ? " ..." : "", line);
		}
	}
}

/* An error and what is under it. */
static void
recorder_error(const char *what, id error)
{
	for (unsigned depth = 0; depth < 5 && error != nil; depth++) {
		id domain = ((id (*)(id, SEL))objc_msgSend)(error, sel_registerName("domain"));
		id info = ((id (*)(id, SEL))objc_msgSend)(error, sel_registerName("userInfo"));
		const char *name = domain != nil ? ((const char *(*)(id, SEL))objc_msgSend)(domain, sel_registerName("UTF8String")) : NULL;
		CFStringRef key = CFStringCreateWithCString(NULL, "NSUnderlyingError", kCFStringEncodingUTF8);

		if (__atomic_fetch_add(&recorder_lines, 1, __ATOMIC_RELAXED) < 120) {
			fprintf(stderr, "poplar-why: [10C.65] recorder: %s: ERROR, %u deep: %s %ld\n", what, depth, name != NULL ? name : "?",
			    ((long (*)(id, SEL))objc_msgSend)(error, sel_registerName("code")));
		}
		if (depth == 0) {
			recorder_say(what, info);
		}
		error = info != nil && key != NULL ? ((id (*)(id, SEL, id))objc_msgSend)(info, sel_registerName("objectForKey:"), (id)key) : nil;
		if (key != NULL) {
			CFRelease(key);
		}
	}
}

static id (*writer_init_was)(id, SEL, id, id, id *);
static BOOL (*writer_start_was)(id, SEL);
static id (*input_init_was)(id, SEL, id, id, CFTypeRef);
static void (*recorder_setup_was)(id, SEL, id);
static unsigned writer_inits, writer_starts, input_inits, recorder_setups;

static long
writer_status(id writer)
{
	return writer != nil ? ((long (*)(id, SEL))objc_msgSend)(writer, sel_registerName("status")) : -1;
}

static bool
recorder_few(unsigned *times)
{
	const unsigned n = __atomic_fetch_add(times, 1, __ATOMIC_RELAXED);

	return n < 3 || n == 100;
}

static id
writer_init(id self, SEL _cmd, id url, id type, id *error)
{
	id own = nil, *to = error != NULL ? error : &own;
	id made = writer_init_was(self, _cmd, url, type, to);

	if (recorder_few(&writer_inits) || made == nil) {
		recorder_say(made != nil ? "a writer is made for" : "NO WRITER IS MADE for", url);
		if (made == nil) {
			recorder_error("making the writer", *to);
		}
	}
	return made;
}

static BOOL
writer_start(id self, SEL _cmd)
{
	static pthread_once_t listed = PTHREAD_ONCE_INIT;
	const bool few = recorder_few(&writer_starts);

	pthread_once(&listed, poplar_encoder_list);
	signals_begin("replayd");
	const BOOL good = writer_start_was(self, _cmd);
	if (few) {
		fprintf(stderr, "poplar-why: [10C.65] recorder: startWriting, the %u. time: %s, status %ld (1 writes, 3 FAILED)\n", writer_starts,
		    good ? "yes" : "NO", writer_status(self));
		if (!good || writer_status(self) == 3) {
			recorder_error("startWriting", ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("error")));
		}
	}
	return good;
}

static id
input_init(id self, SEL _cmd, id type, id settings, CFTypeRef hint)
{
	if (__atomic_fetch_add(&input_inits, 1, __ATOMIC_RELAXED) < 3) {
		recorder_say("an input of the kind", type);
		recorder_say("its settings", settings);
	}
	return input_init_was(self, _cmd, type, settings, hint);
}

/* Called again for each picture while the writer before has failed: that one says why here, whenever it failed. */
static void
recorder_setup(id self, SEL _cmd, id handler)
{
	id writer = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("assetWriter"));

	if (recorder_few(&recorder_setups) && writer != nil) {
		fprintf(stderr, "poplar-why: [10C.65] recorder: a new writer is wanted, the one before has status %ld\n", writer_status(writer));
		recorder_error("the writer before", ((id (*)(id, SEL))objc_msgSend)(writer, sel_registerName("error")));
	}
	recorder_setup_was(self, _cmd, handler);
}

static void
replayd_fixes(void)
{
	const struct { const char *class, *method; IMP ours; void *was; } all[] = {
		{ "AVAssetWriter", "initWithURL:fileType:error:", (IMP)writer_init, &writer_init_was },
		{ "AVAssetWriter", "startWriting", (IMP)writer_start, &writer_start_was },
		{ "AVAssetWriterInput", "initWithMediaType:outputSettings:sourceFormatHint:", (IMP)input_init, &input_init_was },
		{ "RPMovieWriter", "setUpAssetWriterWithHandler:", (IMP)recorder_setup, &recorder_setup_was },
	};
	unsigned there = 0;

	for (unsigned i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
		Class class = objc_getClass(all[i].class);
		Method method = class != Nil ? class_getInstanceMethod(class, sel_registerName(all[i].method)) : NULL;

		if (method == NULL) {
			fprintf(stderr, "poplar-why: [10C.65] recorder: -[%s %s] NOT FOUND\n", all[i].class, all[i].method);
			continue;
		}
		*(IMP *)all[i].was = method_getImplementation(method);
		method_setImplementation(method, all[i].ours);
		there++;
	}
	fprintf(stderr, "poplar-why: [10C.65] recorder: replayd is watched, %u of 4\n", there);
}

struct vfb_state { uint32_t state, frames; bool processor, plug; };

static void *
capture_watch(void *running)
{
	void *(*storage)(void *) = (void *(*)(void *))dlsym(RTLD_DEFAULT, "CMBaseObjectGetDerivedStorage");
	struct vfb_state had[4];

	memset(had, 0xff, sizeof(had));
	for (unsigned turn = 0; turn < 60; turn++) {
		void **all = *(void ***)(VFB_FRAMEBUFS + cache_slide);
		const uint64_t count = *(uint64_t *)(VFB_COUNT + cache_slide);

		if (storage == NULL || all == NULL || count == 0 || count > 4) {
			fprintf(stderr, "poplar-why: [10C.63] capture: mediaserverd has NO VIRTUAL FRAMEBUFFERS (%p, %llu, process kind %u)\n", (void *)all,
			    (unsigned long long)count, *(uint32_t *)(VFB_PROCESS + cache_slide));
			break;
		}
		for (uint64_t i = 0; i < count; i++) {
			const uint8_t *s = all[i] != NULL ? storage(all[i]) : NULL;
			if (s == NULL) {
				continue;
			}
			struct vfb_state is;
			memset(&is, 0, sizeof(is));
			is.state = *(const uint32_t *)(const void *)s;
			is.frames = *(const uint32_t *)(const void *)(s + 0x5c);
			is.processor = *(void *const *)(const void *)(s + 8) != NULL;
			is.plug = *(void *const *)(const void *)(s + 0x30) != NULL;
			const bool frames = (is.frames == 0) != (had[i].frames == 0) || turn == 59 || turn % 10 == 9;
			if (is.state == had[i].state && is.processor == had[i].processor && is.plug == had[i].plug && (!frames || is.frames == had[i].frames)) {
				continue;
			}
			had[i] = is;
			fprintf(stderr, "poplar-why: [10C.63] capture: %u ms: virtual framebuffer %llu is %s, %s to take its pictures, backboardd %s, %u PICTURES\n",
			    turn * 500, (unsigned long long)i, is.state == 0 ? "off" : is.state == 1 ? "HELD UP" : is.state == 2 ? "started" : "?",
			    is.processor ? "somebody" : "nobody", is.plug ? "listens for it" : "DOES NOT LISTEN", is.frames);
		}
		usleep(500000);
	}
	__atomic_clear((bool *)running, __ATOMIC_RELEASE);
	return NULL;
}

static void
capture_begins(void)
{
	static bool running;
	static unsigned times;
	pthread_t thread;

	signals_begin("mediaserverd");
	if (__atomic_test_and_set(&running, __ATOMIC_ACQUIRE)) {
		return;
	}
	if (__atomic_fetch_add(&times, 1, __ATOMIC_RELAXED) >= 6 || !cache_slide_find() ||
	    pthread_create(&thread, NULL, capture_watch, &running) != 0) {
		__atomic_clear(&running, __ATOMIC_RELEASE);
		return;
	}
	pthread_detach(thread);
}

/* backboardd: the functions by which CoreAnimation uses such a display, with what they answer. */
enum { VIRT_MODES, VIRT_SET_MODE, VIRT_SUBMIT, VIRT_VSYNC, VIRT_PLUG, VIRT_MIRROR, VIRTS };
static const struct { const char *name; unsigned at; uintptr_t is; } virts[VIRTS] = {
	{ "its modes asked for", 0x08, 0x1954fee0cUL }, { "a mode set", 0x10, 0x1954fee68UL }, { "A PICTURE GIVEN", 0x18, 0x1954feec4UL },
	{ "beats asked for", 0x38, 0x1954ff0d4UL }, { "plugging listened for", 0x50, 0x1954ff1b0UL }, { "mirroring", 0x70, 0x1954ff354UL },
};
static uintptr_t virt_original[VIRTS];
static unsigned virt_calls[VIRTS];

static void
displays_say(const char *when)
{
	Class class = objc_getClass("CAWindowServer");
	id server = class != Nil ? ((id (*)(id, SEL))objc_msgSend)((id)class, sel_registerName("serverIfRunning")) : nil;
	id all = server != nil ? ((id (*)(id, SEL))objc_msgSend)(server, sel_registerName("displays")) : nil;
	const unsigned long count = all != nil ? ((unsigned long (*)(id, SEL))objc_msgSend)(all, sel_registerName("count")) : 0;

	for (unsigned long i = 0; i < count && i < 6; i++) {
		id display = ((id (*)(id, SEL, unsigned long))objc_msgSend)(all, sel_registerName("objectAtIndex:"), i);
		id name = ((id (*)(id, SEL))objc_msgSend)(display, sel_registerName("name"));
		const char *text = name != nil ? ((const char *(*)(id, SEL))objc_msgSend)(name, sel_registerName("UTF8String")) : NULL;
		id master = ((id (*)(id, SEL))objc_msgSend)(display, sel_registerName("cloneMaster"));
		fprintf(stderr, "poplar-why: [10C.63] capture: %s: display %lu of %lu is %s, %u%s\n", when, i + 1, count, text != NULL ? text : "?",
		    ((unsigned (*)(id, SEL))objc_msgSend)(display, sel_registerName("displayId")), master != nil ? ", a mirror" : "");
	}
	if (count == 0) {
		fprintf(stderr, "poplar-why: [10C.63] capture: %s: the window server names no displays\n", when);
	}
}

static void
displays_later(void *when)
{
	displays_say((const char *)when);
}

static void
virt_said(unsigned which, uint64_t a, uint64_t b, uint64_t answer)
{
	const unsigned n = __atomic_add_fetch(&virt_calls[which], 1, __ATOMIC_RELAXED);

	if (n <= 6 || n % 1000 == 0) {
		fprintf(stderr, "poplar-why: [10C.63] capture: %s (%u), %#llx %#llx: %d\n", virts[which].name, n, (unsigned long long)a,
		    (unsigned long long)b, (int)answer);
	}
	if (which == VIRT_MODES && n == 4) {
		dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, 3 * (int64_t)NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0),
		    (void *)(uintptr_t)"3 s after its modes", displays_later);
	}
}

#define VIRT(which, name) \
static uint64_t \
name(uint64_t a, uint64_t b, uint64_t c, uint64_t d) \
{ \
	uint64_t answer = ((uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t))virt_original[which])(a, b, c, d); \
	virt_said(which, a, b, answer); \
	return answer; \
}
VIRT(VIRT_MODES, virt_modes)
VIRT(VIRT_SET_MODE, virt_set_mode)
VIRT(VIRT_VSYNC, virt_vsync)
VIRT(VIRT_PLUG, virt_plug)
VIRT(VIRT_MIRROR, virt_mirror)

/* (two rectangles in the eight registers of numbers) */
static uint64_t
virt_submit(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f, double g, double h, double i, double j, double k,
    double l, double m, double n)
{
	uint64_t answer = ((uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, double, double, double, double, double, double,
	    double, double))virt_original[VIRT_SUBMIT])(a, b, c, d, e, f, g, h, i, j, k, l, m, n);
	virt_said(VIRT_SUBMIT, b, c, answer);
	return answer;
}

static void *
capture_display_thread(void *unused)
{
	void *const with[VIRTS] = { (void *)virt_modes, (void *)virt_set_mode, (void *)virt_submit, (void *)virt_vsync, (void *)virt_plug,
		(void *)virt_mirror };
	unsigned waited = 0, count = 0, wrapped = 0;

	(void)unused;
	if (!cache_slide_find()) {
		return NULL;
	}
	while (waited < 60 && (count = *(volatile uint32_t *)(IOMFB_VIRT_COUNT + cache_slide)) == 0) {
		sleep(1);
		waited++;
	}
	for (unsigned i = 0; i < VIRTS && count != 0; i++) {
		uintptr_t *entry = (uintptr_t *)(IOMFB_VIRT_FUNCS + virts[i].at + cache_slide);
		if (*entry == virts[i].is + cache_slide) {
			virt_original[i] = *entry;
			__atomic_store_n(entry, (uintptr_t)with[i], __ATOMIC_RELEASE);
			wrapped++;
		}
	}
	fprintf(stderr, "poplar-why: [10C.63] capture: after %u s backboardd has %u virtual displays (%llu by MediaToolbox, process kind %u), %u of %u "
	    "functions watched\n", waited, count, (unsigned long long)*(uint64_t *)(VFB_REMOTE_COUNT + cache_slide), *(uint32_t *)(VFB_PROCESS + cache_slide), wrapped, VIRTS);
	sleep(60);
	const uint32_t infos = *(uint32_t *)(IOMFB_INFO_COUNT + cache_slide);
	for (uint32_t i = 0; i < infos && i < 16; i++) {
		const uint8_t *info = (const uint8_t *)(IOMFB_INFOS + cache_slide) + i * 0xa0;
		fprintf(stderr, "poplar-why: [10C.63] capture: IOMobileFramebuffer's display %u of %u: kind %u%s\n", i + 1, infos,
		    *(const uint32_t *)(const void *)(info + 8), info[0x98] ? ", the main one" : "");
	}
	displays_say("a minute later");
	return NULL;
}

static void
video_decoder_start(void *unused)
{
	(void)unused;
	poplar_encoder_began = capture_begins;
	poplar_decoder_register();
}

__attribute__((constructor))
static void
poplar_inject_init(void)
{
	const char *name = getprogname();
	char args[4096] = "";
	size_t size = sizeof(args) - 1;
	io_service_t gpu;
	void *lib;

	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0) {
		args[size] = '\0';
	}
	if (name != NULL && strncmp(name, "containermanagerd", 17) == 0) {
		container_manager_fixes();
		return;
	}
	if (name != NULL && strcmp(name, "com.apple.DocumentManagerCore.Downloads") == 0) {
		poplar_downloads_fixes();
		return;
	}
	if (name != NULL && strcmp(name, "sharingd") == 0) {
		sharingd_fixes();
		return;
	}
	if (name != NULL && strcmp(name, "replayd") == 0) {
		replayd_fixes();
		return;
	}
	if (name != NULL && strcmp(name, "locationd") == 0) {
		locationd_fixes();
		return;
	}
	if (name != NULL && strcmp(name, "dasd") == 0) {
		dasd_fixes();
		return;
	}
	if (name != NULL && strcmp(name, "vmd") == 0) {
		vmd_fixes();
		return;
	}
	if (name != NULL && strcmp(name, "SpringBoard") == 0) {
		springboard_fixes();
		return;
	}
	if (name != NULL && strcmp(name, "accessoryupdaterd") == 0) {
		accessoryupdaterd_fixes();
		return;
	}
	if (name != NULL && strcmp(name, "PosterBoard") == 0) {
		posterboard_fixes(args);
		cover_sheet_fixes();
		return;
	}
	if (name != NULL && strcmp(name, "MediaRemoteUI") == 0) {
		media_remote_fallback(args);
		return;
	}
	if (name != NULL && strcmp(name, "mediaserverd") == 0) {
		mediaserverd_fixes(args);
		if (bootarg_has(args, "-vid")) {
			dispatch_async_f(dispatch_get_main_queue(), NULL, video_decoder_start);
		}
		dispatch_async_f(dispatch_get_main_queue(),NULL,media_trace);
		return;
	}
	if (name != NULL && (strstr(name, "WebKit.GPU") != NULL ||
	    strstr(name, "WebContent") != NULL)) {
		fprintf(stderr, "poplar-inject: [d14g17] WebKit audio hooks process=%s\n", name);
		dispatch_async_f(dispatch_get_main_queue(), NULL, media_trace);
		return;
	}
	if (name == NULL || strcmp(name, "backboardd") != 0) {
		return;
	}
	poplar_crash_handlers();
	backboardd_brightness_fixes(args);
	if (!bootarg_has(args, "notweaks=1")) {
		pthread_t thread;

		if (pthread_create(&thread, NULL, jb_thread, NULL) == 0) {
			pthread_detach(thread);
		}
	}
	if (bootarg_has(args, "-vid")) {
		pthread_t thread;

		if (pthread_create(&thread, NULL, capture_display_thread, NULL) == 0) {
			pthread_detach(thread);
		}
	}
	gpu = wait_for_gpu_service();
	if (gpu == 0) {
		fprintf(stderr, "poplar-inject: no PoplarGPU service after 12 s: keeping AppleSoftwareRenderer\n");
		syslog(LOG_NOTICE, "poplar-inject: no PoplarGPU service: software renderer");
		return;
	}
	IOObjectRelease(gpu);

	bool metal_test = bootarg_has(args, "metal_test=1");
	if (metal_test) {
		fprintf(stderr, "poplar-inject: Metal test build %s\n", POPLAR_METAL_BUILD);
	}
	fprintf(stderr, "poplar-inject: test bootargs metal=%d gl=%d\n", metal_test, bootarg_has(args, "poplar_gltest=1"));
	if (metal_test || bootarg_has(args, "poplar_gltest=1")) {
		maybe_run_gltest(metal_test);
	}
	uintptr_t late = (bootarg_has(args, "vidtest=1") ? TEST_VIDEO : 0) | (bootarg_has(args, "cart") ? TEST_CART : 0);
	if (late != 0) {
		pthread_t thread;

		if (pthread_create(&thread, NULL, late_tests_thread, (void *)late) == 0) {
			pthread_detach(thread);
		}
	}
	if (bootarg_has(args, "gl=0")) {
		fprintf(stderr, "poplar-inject: gl=0: keeping AppleSoftwareRenderer\n");
		syslog(LOG_NOTICE, "poplar-inject: gl=0: keeping AppleSoftwareRenderer");
		return;
	}
	if (access(POPLAR_GL, R_OK) != 0) {
		fprintf(stderr, "poplar-inject: %s not readable (errno=%d): keeping AppleSoftwareRenderer\n",
		    POPLAR_GL, errno);
		return;
	}
	lib = dlopen(POPLAR_GL, RTLD_NOW | RTLD_GLOBAL);
	if (lib == NULL) {
		fprintf(stderr, "poplar-inject: dlopen %s failed: %s\n", POPLAR_GL, dlerror());
		syslog(LOG_NOTICE, "poplar-inject: dlopen %s failed: %s", POPLAR_GL, dlerror());
		return;
	}
	quartz_core_gles_fixes(lib);
	metal_turn(args);
	fprintf(stderr, "poplar-inject: [d14g14] handlers set, %s loaded\n", POPLAR_GL);
	syslog(LOG_NOTICE, "poplar-inject: [d14g14] %s loaded", POPLAR_GL);
}
