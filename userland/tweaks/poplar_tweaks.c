/*
 * libpoplar-tweaks.dylib: opens tweaks in the program it is in (Stage 10C.27).
 *
 * The kernel inserts it into the programs exec_inject_env() (kern_exec.c) names: every application, and with
 * them SpringBoard and Settings (tweak stage 3; Settings alone before). A tweak is NAME.dylib beside NAME.plist, whose Filter says which programs it is for:
 *   Bundles       identifiers: the program's own, or that of a framework it has loaded
 *   Executables   the program's file name
 *   Classes       an Objective-C class it has
 * All that are given must fit, or any one with Mode "Any". A plist without a Filter, or whose Filter has none
 * of these, is for no program here: a tweak in everything is not wanted while this is new.
 *
 * Safe mode: a start is counted in STARTS before the first tweak is opened, and the count is taken away once
 * the program has run for a few seconds. A program no tweak is for is not counted, and nothing is said of it. The start after STARTS_BAD that did not get so far opens no tweak.
 * "notweaks=1" among the boot-args does the same for every program.
 *
 * Before the first tweak that is for this program ElleKit is opened (Stage 10C.28, /poplar/lib/libellekit.dylib,
 * built by mk-ellekit.sh): the hooking library tweaks call, whose names they then find. Without it they are
 * opened all the same; one that links to it says so itself.
 *
 * What it says goes to stderr, /dev/null for an app, from which the kernel takes lines that begin
 * "poplar-tweaks:" into its log (bsd/dev/mem.c).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dirent.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include "app_errors.h"

#define HOOKS           "/poplar/lib/libellekit.dylib"
#define STARTS          "/var/mobile/Library/Caches/poplar-tweaks-%s"
#define STARTS_BAD      3
#define RAN_SECONDS     5
#define TWEAKS_MOST     64

static const char *const places[] = {
	"/poplar/lib/TweakInject",              /* those of the boot image */
	"/var/jb/usr/lib/TweakInject",          /* those a package puts there */
};
static char starts[256];

static void say(const char *format, ...) __attribute__((format(printf, 1, 2)));

static void
say(const char *format, ...)
{
	char line[240] = "poplar-tweaks: ";
	size_t used = strlen(line);
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line + used, sizeof(line) - used, format, ap);
	va_end(ap);
	if (n > 0) {
		(void)write(STDERR_FILENO, line, strlen(line));
	}
}

static bool
turned_off(void)
{
	char arguments[1024] = "", *rest = arguments, *word;
	size_t size = sizeof(arguments) - 1;

	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) != 0) {
		return false;
	}
	while ((word = strsep(&rest, " ")) != NULL) {
		if (strcmp(word, "notweaks=1") == 0) {
			return true;
		}
	}
	return false;
}

/* The starts that did not get far, this one not among them; it is then counted too. */
static int
starts_count(const char *program)
{
	char text[8] = "";
	int file, before;

	snprintf(starts, sizeof(starts), STARTS, program);
	file = open(starts, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
	if (file < 0) {
		say("no safe mode in %s: %s: %s\n", program, starts, strerror(errno));
		starts[0] = '\0';
		return 0;
	}
	if (read(file, text, sizeof(text) - 1) < 0) {
		text[0] = '\0';
	}
	before = atoi(text);
	snprintf(text, sizeof(text), "%d", before < 99 ? before + 1 : before);
	if (pwrite(file, text, strlen(text), 0) < 0) {
		say("no safe mode in %s: %s\n", program, strerror(errno));
	}
	close(file);
	return before;
}

static void
ran(void *context)
{
	(void)context;
	if (starts[0] != '\0' && unlink(starts) != 0) {
		say("the count of starts stays: %s\n", strerror(errno));
	}
}

static void
running(void *context)
{
	(void)context;
	dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, RAN_SECONDS * (int64_t)NSEC_PER_SEC), dispatch_get_main_queue(), NULL, ran);
}

enum kind { BUNDLES, EXECUTABLES, CLASSES, KINDS };

static bool
is_here(enum kind kind, CFStringRef name, const char *program)
{
	char text[256];

	if (CFGetTypeID(name) != CFStringGetTypeID()) {
		return false;
	}
	if (kind == BUNDLES) {
		CFBundleRef own = CFBundleGetMainBundle();
		CFStringRef identifier = own != NULL ? CFBundleGetIdentifier(own) : NULL;

		return (identifier != NULL && CFEqual(identifier, name)) || CFBundleGetBundleWithIdentifier(name) != NULL;
	}
	if (!CFStringGetCString(name, text, sizeof(text), kCFStringEncodingUTF8)) {
		return false;
	}
	return kind == EXECUTABLES ? strcmp(text, program) == 0 : objc_getClass(text) != Nil;
}

static bool
filter_fits(CFDictionaryRef filter, const char *program)
{
	const CFStringRef keys[KINDS] = { CFSTR("Bundles"), CFSTR("Executables"), CFSTR("Classes") };
	CFTypeRef mode = CFDictionaryGetValue(filter, CFSTR("Mode"));
	bool any = mode != NULL && CFEqual(mode, CFSTR("Any"));
	int given = 0, fit = 0;

	for (int kind = 0; kind < KINDS; kind++) {
		CFArrayRef names = CFDictionaryGetValue(filter, keys[kind]);
		bool here = false;

		if (names == NULL) {
			continue;
		}
		given++;
		if (CFGetTypeID(names) == CFArrayGetTypeID()) {
			for (CFIndex i = 0; i < CFArrayGetCount(names) && !here; i++) {
				here = is_here((enum kind)kind, CFArrayGetValueAtIndex(names, i), program);
			}
		}
		fit += here;
	}
	return given != 0 && (any ? fit != 0 : fit == given);
}

static bool
list_fits(const char *path, const char *program)
{
	uint8_t *bytes = malloc(65536);
	int file = open(path, O_RDONLY | O_CLOEXEC);
	ssize_t length = file >= 0 && bytes != NULL ? read(file, bytes, 65536) : -1;
	CFPropertyListRef list = NULL;
	bool fits = false;

	if (length > 0) {
		CFDataRef data = CFDataCreate(NULL, bytes, length);

		if (data != NULL) {
			list = CFPropertyListCreateWithData(NULL, data, kCFPropertyListImmutable, NULL, NULL);
			CFRelease(data);
		}
	}
	if (list == NULL) {
		say("%s cannot be read as a property list\n", path);
	} else {
		CFTypeRef filter = CFGetTypeID(list) == CFDictionaryGetTypeID() ? CFDictionaryGetValue(list, CFSTR("Filter")) : NULL;

		fits = filter != NULL && CFGetTypeID(filter) == CFDictionaryGetTypeID() && filter_fits(filter, program);
		CFRelease(list);
	}
	if (file >= 0) {
		close(file);
	}
	free(bytes);
	return fits;
}

static int
by_name(const void *a, const void *b)
{
	return strcmp(*(char *const *)a, *(char *const *)b);
}

static void
open_hooks(void)
{
	static bool tried;

	if (!tried) {
		tried = true;
		say("ElleKit: %s\n", dlopen(HOOKS, RTLD_NOW | RTLD_GLOBAL) != NULL ? "opened" : dlerror());
	}
}

/* Asked before the first tweak that is for this program: whether it may have any. */
static bool
may_open(const char *program)
{
	static int answer = -1;

	if (answer < 0) {
		int bad = starts_count(program);

		dispatch_async_f(dispatch_get_main_queue(), NULL, running);
		answer = bad < STARTS_BAD;
		if (answer == 0) {
			say("SAFE MODE in %s: the last %d starts ended early, so no tweak is opened\n", program, bad);
		} else if (bad != 0) {
			say("%d starts of %s before this one ended early\n", bad, program);
		}
	}
	return answer != 0;
}

/* Opens those of one directory that are for this program, in the order of their names. */
static int
open_tweaks(const char *place, const char *program)
{
	char *names[TWEAKS_MOST];
	int count = 0, opened = 0;
	struct dirent *entry;
	DIR *directory = opendir(place);

	if (directory == NULL) {
		if (errno != ENOENT) {
			say("%s: %s\n", place, strerror(errno));
		}
		return 0;
	}
	while ((entry = readdir(directory)) != NULL && count < TWEAKS_MOST) {
		size_t length = strlen(entry->d_name);

		if (length > 6 && entry->d_name[0] != '.' && strcmp(entry->d_name + length - 6, ".dylib") == 0 &&
		    (names[count] = strndup(entry->d_name, length - 6)) != NULL) {
			count++;
		}
	}
	closedir(directory);
	qsort(names, (size_t)count, sizeof(names[0]), by_name);
	for (int i = 0; i < count; i++) {
		char path[1024];

		snprintf(path, sizeof(path), "%s/%s.plist", place, names[i]);
		if (list_fits(path, program) && may_open(program)) {
			open_hooks();
			snprintf(path, sizeof(path), "%s/%s.dylib", place, names[i]);
			bool good = dlopen(path, RTLD_NOW | RTLD_LOCAL) != NULL;

			say("%s in %s: %s\n", names[i], program, good ? "opened" : dlerror());
			opened += good;
		}
		free(names[i]);
	}
	return opened;
}

__attribute__((constructor))
static void
poplar_tweaks_init(void)
{
	const char *program = getprogname();
	int opened = 0;

	if (program == NULL || strchr(program, '/') != NULL) {
		return;
	}
	if (turned_off()) {
		return;
	}
	if (strcmp(program, "YouTube") == 0) {
		app_errors_start();
	}
	for (size_t i = 0; i < sizeof(places) / sizeof(places[0]); i++) {
		opened += open_tweaks(places[i], program);
	}
	if (opened != 0) {
		say("%d opened in %s\n", opened, program);
	}
}
