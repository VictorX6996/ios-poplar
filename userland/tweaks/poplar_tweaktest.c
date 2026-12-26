/*
 * poplar-tweaktest.dylib: a tweak that only shows that tweaks work. libpoplar-tweaks.dylib opens it in Settings.
 * It puts a word behind the title of the first page, and changes nothing on the disk:
 *   " ElleKit"    ElleKit's hooks work here: of a function of its own, of one in the shared cache, and of the
 *                 method that writes the title
 *   " Tweaked"    one of them does not; the method was then changed through the Objective-C runtime
 * What was tried is said before it is tried, so that the log tells which one ended the program, if one does.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef void (*hook_function)(void *symbol, void *replacement, void **original);
typedef void (*hook_message)(Class class, SEL selector, IMP replacement, IMP *original);

static void (*appear)(id, SEL, bool);
static const void *first_page;
static CFStringRef word;

static id
ask(id object, const char *selector)
{
	SEL name = sel_registerName(selector);

	return object != nil && class_respondsToSelector(object_getClass(object), name) ?
	       ((id (*)(id, SEL))objc_msgSend)(object, name) : nil;
}

static void
say(const char *what, const char *more)
{
	char line[200];

	snprintf(line, sizeof(line), "poplar-tweaks: tweaktest: %s%s\n", what, more);
	(void)write(STDERR_FILENO, line, strlen(line));
}

static void
page_appears(id self, SEL selector, bool animated)
{
	if (appear != NULL) {
		appear(self, selector, animated);
	}

	CFArrayRef pages = (CFArrayRef)(const void *)ask(ask(self, "navigationController"), "viewControllers");
	if (pages == NULL || CFArrayGetCount(pages) == 0 || CFArrayGetValueAtIndex(pages, 0) != (const void *)self ||
	    (first_page != NULL && first_page != (const void *)self)) {
		return;
	}
	id item = ask(self, "navigationItem");
	CFStringRef title = (CFStringRef)(const void *)ask(item, "title");
	if (title == NULL || CFStringGetLength(title) == 0 || CFStringHasSuffix(title, word)) {
		return;
	}
	CFStringRef longer = CFStringCreateWithFormat(NULL, NULL, CFSTR("%@%@"), title, word);
	if (longer != NULL) {
		((void (*)(id, SEL, id))objc_msgSend)(item, sel_registerName("setTitle:"), (id)(const void *)longer);
		CFRelease(longer);
		if (first_page == NULL) {
			first_page = (const void *)self;
			say("THE TITLE IS CHANGED, on ", object_getClassName(self));
		}
	}
}

/* A function of our own: long enough to be hooked, and never folded into its caller. */
static volatile int steps;
static int (*own_original)(int);

__attribute__((noinline)) static int
own(int value)
{
	for (int i = 0; i < 3; i++) {
		steps += value;
		value ^= steps;
	}
	return value;
}

__attribute__((noinline)) static int
own_replaced(int value)
{
	(void)value;
	return -28;
}

/* One of the system's, in the shared cache: called, counted, and passed on to what it was. */
static int (*load_original)(double *, int);
static volatile int load_calls;

static int
load_replaced(double *averages, int count)
{
	load_calls++;
	return load_original != NULL ? load_original(averages, count) : -1;
}

static bool
functions_hook(hook_function hook)
{
	int (*volatile call)(int) = own;
	int (*volatile load)(double *, int) = getloadavg;
	double averages[3] = { -1, -1, -1 };
	int expected, before, got;

	steps = 0;
	expected = call(5);
	say("hooks a function of its own", "");
	hook((void *)own, (void *)own_replaced, (void **)&own_original);
	steps = 0;
	if (call(5) != -28 || own_original == NULL || own_original(5) != expected) {
		say("A FUNCTION OF ITS OWN: ", call(5) != -28 ? "the hook is not met" : own_original == NULL ? "no way back" :
		    "the way back is wrong");
		return false;
	}
	say("hooks getloadavg in the shared cache", "");
	before = load(averages, 3);
	hook((void *)getloadavg, (void *)load_replaced, (void **)&load_original);
	averages[0] = -1;
	got = load(averages, 3);
	if (load_calls != 1 || got != before || averages[0] < 0) {
		say("GETLOADAVG: ", load_calls != 1 ? "the hook is not met" : load_original == NULL ? "no way back" :
		    "the way back is wrong");
		return false;
	}
	say("BOTH FUNCTION HOOKS WORK", "");
	return true;
}

__attribute__((constructor))
static void
tweaktest_init(void)
{
	hook_function function = (hook_function)dlsym(RTLD_DEFAULT, "MSHookFunction");
	hook_message message = (hook_message)dlsym(RTLD_DEFAULT, "MSHookMessageEx");
	Class page = objc_getClass("UIViewController");
	SEL selector = sel_registerName("viewDidAppear:");
	Method method = page != Nil ? class_getInstanceMethod(page, selector) : NULL;
	bool good;

	if (method == NULL) {
		say("no -[UIViewController viewDidAppear:]", "");
		return;
	}
	if (function == NULL || message == NULL) {
		say("ElleKit is not here", "");
	}
	good = function != NULL && message != NULL && functions_hook(function);
	word = CFSTR(" Tweaked");
	if (good) {
		IMP was = method_getImplementation(method);

		appear = (void (*)(id, SEL, bool))was;
		message(page, selector, (IMP)page_appears, (IMP *)&appear);
		good = method_getImplementation(class_getInstanceMethod(page, selector)) == (IMP)page_appears && (IMP)appear == was;
		say("MSHookMessageEx: ", good ? "works" : "DOES NOT WORK");
		if (good) {
			word = CFSTR(" ElleKit");
			return;
		}
		appear = (void (*)(id, SEL, bool))was;
	}
	appear = appear != NULL ? appear : (void (*)(id, SEL, bool))method_getImplementation(method);
	method_setImplementation(method, (IMP)page_appears);
	say("the hook is in, without ElleKit", "");
}
