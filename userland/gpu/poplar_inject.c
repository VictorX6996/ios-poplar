/*
 * libpoplar-inject.dylib: injected into backboardd and containermanagerd on
 * Sony Xperia XZ1 (poplar / MSM8998 / Adreno 540, iOS 16.7.16 20H392 arm64).
 *
 * - containermanagerd: disables persona checks (+[MCMUserIdentityCache personasAreSupported]).
 * - backboardd: waits for PoplarGPU (or RedwoodGPU), optionally launches /poplar/bin/gl_test
 *   once per boot when poplar_gltest=1 is in kern.bootargs, keeps AppleSoftwareRenderer when
 *   gl=0 is in kern.bootargs, and otherwise loads /poplar/lib/libpoplar-gl.dylib and hooks
 *   CA::OGL::GLESContext function_supported / function_uniform vtable slots.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <errno.h>
#include <execinfo.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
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

/* iPhone X iOS 16.7.16 (20H392) arm64 dyld shared cache addresses. */
#define CACHE_BASE              0x180000000UL
#define VT_GLES_CONTEXT         0x1d5b2f6e8UL
#define VSLOT(vtable, offset)   ((vtable) + 0x10 + (offset))
#define FN_FUNCTION_SUPPORTED   0x1884b2164UL
#define FN_FUNCTION_UNIFORM     0x1884b21acUL
#define FN_PERSONAS_SUPPORTED   0x1c4c699f8UL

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
	fprintf(stderr, "poplar-inject: GLESContext hooks: function_supported %s, function_uniform %s\n",
	    orig_function_supported ? "on" : "OFF", orig_function_uniform ? "on" : "OFF");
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

static void *
gltest_thread(void *arg)
{
	(void)arg;
	sleep(2);
	if (access(POPLAR_GLTEST, X_OK) != 0) {
		fprintf(stderr, "poplar-inject: %s not executable (errno=%d)\n", POPLAR_GLTEST, errno);
		return NULL;
	}
	char *argv[] = { (char *)POPLAR_GLTEST, (char *)"4", NULL };
	pid_t pid = 0;
	int err = posix_spawn(&pid, POPLAR_GLTEST, NULL, NULL, argv, environ);
	if (err != 0) {
		fprintf(stderr, "poplar-inject: posix_spawn %s failed (%d)\n", POPLAR_GLTEST, err);
		return NULL;
	}
	fprintf(stderr, "poplar-inject: spawned %s (pid=%d)\n", POPLAR_GLTEST, (int)pid);
	int status = 0;
	if (waitpid(pid, &status, 0) < 0) {
		fprintf(stderr, "poplar-inject: waitpid(%d) failed (errno=%d)\n", (int)pid, errno);
	} else {
		fprintf(stderr, "poplar-inject: gl_test finished (pid=%d status=0x%x)\n", (int)pid, status);
	}
	return NULL;
}

static void
maybe_run_gltest(void)
{
	static int started;
	if (started) {
		return;
	}
	int fd = open(POPLAR_GLTEST_MARKER, O_CREAT | O_EXCL | O_WRONLY, 0644);
	if (fd < 0 && errno == EEXIST) {
		return;
	}
	if (fd >= 0) {
		close(fd);
	}
	started = 1;
	pthread_t th;
	if (pthread_create(&th, NULL, gltest_thread, NULL) == 0) {
		pthread_detach(th);
	} else {
		fprintf(stderr, "poplar-inject: failed to start gl_test thread\n");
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

__attribute__((constructor))
static void
poplar_inject_init(void)
{
	const char *name = getprogname();
	char args[1024] = "";
	size_t size = sizeof(args) - 1;
	io_service_t gpu;
	void *lib;

	if (name != NULL && strncmp(name, "containermanagerd", 17) == 0) {
		container_manager_fixes();
		return;
	}
	if (name == NULL || strcmp(name, "backboardd") != 0) {
		return;
	}
	poplar_crash_handlers();
	gpu = wait_for_gpu_service();
	if (gpu == 0) {
		fprintf(stderr, "poplar-inject: no PoplarGPU service after 12 s: keeping AppleSoftwareRenderer\n");
		syslog(LOG_NOTICE, "poplar-inject: no PoplarGPU service: software renderer");
		return;
	}
	IOObjectRelease(gpu);

	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0) {
		args[size] = '\0';
	}
	if (bootarg_has(args, "poplar_gltest=1")) {
		maybe_run_gltest();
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
	fprintf(stderr, "poplar-inject: [d14c] handlers set, %s loaded\n", POPLAR_GL);
	syslog(LOG_NOTICE, "poplar-inject: [d14c] %s loaded", POPLAR_GL);
}
