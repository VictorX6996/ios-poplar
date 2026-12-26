/*
 * com.apple.DocumentManagerCore.Downloads, the service that puts Safari's downloads where Files shows them (Stage
 * 10C.41). It moves the file with an FPMoveOperation, and before that operation is queued
 * -[FPMoveOperation _presendNotifications] makes up a stand-in for the file, for the lists that are on the screen.
 * On this phone that raised an exception and ended the service: the file stayed with Safari, and Downloads empty.
 * The stand-in is only for show, so without it the file is moved all the same. What was raised, and where the file
 * was to go, is said, for the cause: the kernel takes lines that begin "poplar-why:" into its log (bsd/dev/mem.c).
 */
#include <dlfcn.h>
#include <execinfo.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdio.h>

typedef id (*preprocessor)(id);
static preprocessor preprocessor_before;
static void (*presend_before)(id, SEL);
static id (*move_before)(id, SEL, id, id, id);
static unsigned raised;

static id
ask(id of, const char *what)
{
	SEL name = sel_registerName(what);

	return of != nil && class_respondsToSelector(object_getClass(of), name) ?
	       ((id (*)(id, SEL))objc_msgSend)(of, name) : nil;
}

static const char *
words(id string)
{
	SEL name = sel_registerName("UTF8String");
	const char *text = string != nil && class_respondsToSelector(object_getClass(string), name) ?
	    ((const char *(*)(id, SEL))objc_msgSend)(string, name) : NULL;

	return text != NULL ? text : "(none)";
}

/* Every exception as it is raised, also those somebody catches. */
static id
raising(id exception)
{
	if (__atomic_fetch_add(&raised, 1u, __ATOMIC_RELAXED) < 6u) {
		void *from[14];
		int count = backtrace(from, 14);

		fprintf(stderr, "poplar-why: raised %s: %.300s\n", words(ask(exception, "name")), words(ask(exception, "reason")));
		for (int i = 0; i < count; i++) {
			Dl_info in;

			if (dladdr(from[i], &in) != 0 && in.dli_fname != NULL) {
				fprintf(stderr, "poplar-why:   %s+0x%lx\n", in.dli_fname, (unsigned long)((char *)from[i] - (char *)in.dli_fbase));
			}
		}
	}
	return preprocessor_before != NULL ? preprocessor_before(exception) : exception;
}

static void
presend(id self, SEL name)
{
	@try {
		presend_before(self, name);
	} @catch (id exception) {
		fprintf(stderr, "poplar-why: no stand-in for the file (%s); it is moved without\n", words(ask(exception, "name")));
	}
}

static id
move(id self, SEL name, id what, id to, id done)
{
	fprintf(stderr, "poplar-why: a download goes to %s in %s\n", to == nil ? "NOWHERE: no folder was found" : object_getClassName(to),
	    words(ask(to, "providerDomainID")));
	return move_before(self, name, what, to, done);
}

void
poplar_downloads_fixes(void)
{
	preprocessor (*set)(preprocessor) = (preprocessor (*)(preprocessor))dlsym(RTLD_DEFAULT, "objc_setExceptionPreprocessor");
	Method first = class_getInstanceMethod(objc_getClass("FPMoveOperation"), sel_registerName("_presendNotifications"));
	Method second = class_getInstanceMethod(objc_getClass("DLDocumentDownloads"),
	    sel_registerName("createMoveOperation:destinationItem:completionHandler:"));

	if (set != NULL) {
		preprocessor_before = set(raising);
	}
	if (first != NULL) {
		presend_before = (void (*)(id, SEL))method_getImplementation(first);
		method_setImplementation(first, (IMP)presend);
	}
	if (second != NULL) {
		move_before = (id (*)(id, SEL, id, id, id))method_getImplementation(second);
		method_setImplementation(second, (IMP)move);
	}
	fprintf(stderr, "poplar-why: [10C.41] downloads: stand-in %s, move %s\n", first != NULL ? "watched" : "NOT FOUND",
	    second != NULL ? "watched" : "NOT FOUND");
}
