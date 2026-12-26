/*
 * poplar-tweaktest.dylib: a tweak that only shows that tweaks work. libpoplar-tweaks.dylib opens it in Settings;
 * it puts "Tweaked" behind the title of the first page. It changes a method through the Objective-C runtime
 * alone, with no hooking library, and nothing on the disk.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void (*appear)(id, SEL, bool);
static const void *first_page;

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
	appear(self, selector, animated);

	CFArrayRef pages = (CFArrayRef)(const void *)ask(ask(self, "navigationController"), "viewControllers");
	if (pages == NULL || CFArrayGetCount(pages) == 0 || CFArrayGetValueAtIndex(pages, 0) != (const void *)self ||
	    (first_page != NULL && first_page != (const void *)self)) {
		return;
	}
	id item = ask(self, "navigationItem");
	CFStringRef title = (CFStringRef)(const void *)ask(item, "title");
	if (title == NULL || CFStringGetLength(title) == 0 || CFStringHasSuffix(title, CFSTR(" Tweaked"))) {
		return;
	}
	CFStringRef longer = CFStringCreateWithFormat(NULL, NULL, CFSTR("%@ Tweaked"), title);
	if (longer != NULL) {
		((void (*)(id, SEL, id))objc_msgSend)(item, sel_registerName("setTitle:"), (id)(const void *)longer);
		CFRelease(longer);
		if (first_page == NULL) {
			first_page = (const void *)self;
			say("THE TITLE IS CHANGED, on ", object_getClassName(self));
		}
	}
}

__attribute__((constructor))
static void
tweaktest_init(void)
{
	Class page = objc_getClass("UIViewController");
	Method method = page != Nil ? class_getInstanceMethod(page, sel_registerName("viewDidAppear:")) : NULL;

	if (method == NULL) {
		say("no -[UIViewController viewDidAppear:]", "");
		return;
	}
	appear = (void (*)(id, SEL, bool))method_getImplementation(method);
	method_setImplementation(method, (IMP)page_appears);
	say("the hook is in", "");
}
