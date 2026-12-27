/*
 * com.apple.DocumentManagerCore.Downloads, the service that puts Safari's downloads where Files shows them (Stage
 * 10C.41). It moves the file with an FPMoveOperation, and before that operation is queued
 * -[FPMoveOperation _presendNotifications] makes up a stand-in for the file, for the lists that are on the screen.
 * On this phone that raised an exception and ended the service: the file stayed with Safari, and Downloads empty.
 * The stand-in is only for show, so without it the file is moved all the same. What was raised, and where the file
 * was to go, is said, for the cause: the kernel takes lines that begin "poplar-why:" into its log (bsd/dev/mem.c).
 *
 * Stage 10C.42: the cause was one step earlier, no folder was found for the file. iOS takes iCloud Drive if somebody is
 * signed in and On My iPhone if not, and makes "Downloads" there; when that fails it hands on nothing, not even why.
 * Then the folder is looked for once more, straight in On My iPhone, and each step says what went wrong.
 *
 * Stage 10C.43: the reason was the kernel, which now answers for HFS what On My iPhone asks of each file
 * (sweet_apfs_answer() in bsd/vfs/vfs_syscalls.c). And who asks for the folder is handed the error too, the second
 * argument: without it the service ended on whatever was in that register.
 */
#include <CoreFoundation/CoreFoundation.h>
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
static void (*fetch_before)(id, SEL, void (^)(id, id));
static void (*finish_before)(id, SEL, id, id);
static id (*error_before)(id, SEL, long, id, id);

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

static const char *
why(id error)
{
	return error != nil ? words(ask(error, "description")) : "no error";
}

/* On My iPhone's Downloads; On My iPhone itself if that folder can't be made; nothing if there is neither. */
static void
on_my_iphone(id settings, id first, void (^done)(id, id))
{
	id domains = (id)objc_getClass("FPProviderDomain"), items = ask((id)objc_getClass("FPItemManager"), "defaultManager");
	SEL domain_of = sel_registerName("fetchProviderDomainWithID:completionHandler:");
	SEL root_of = sel_registerName("fetchRootItemForProviderDomain:completionHandler:");
	SEL folder_in = sel_registerName("_createDefaultDownloadsFolderInParent:completion:");

	if (domains == nil || items == nil || !class_respondsToSelector(object_getClass(domains), domain_of) ||
	    !class_respondsToSelector(object_getClass(items), root_of) ||
	    !class_respondsToSelector(object_getClass(settings), folder_in)) {
		fprintf(stderr, "poplar-why: On My iPhone can't be asked for\n");
		done(nil, first);
		return;
	}
	((void (*)(id, SEL, id, void (^)(id, id)))objc_msgSend)(domains, domain_of,
	    (id)CFSTR("com.apple.FileProvider.LocalStorage"), ^(id domain, id error) {
		if (domain == nil) {
			fprintf(stderr, "poplar-why: On My iPhone is not there: %.400s\n", why(error));
			done(nil, error != nil ? error : first);
			return;
		}
		((void (*)(id, SEL, id, void (^)(id, id)))objc_msgSend)(items, root_of, domain, ^(id root, id missing) {
			if (root == nil) {
				fprintf(stderr, "poplar-why: On My iPhone can't be opened: %.400s\n", why(missing));
				done(nil, missing != nil ? missing : first);
				return;
			}
			((void (*)(id, SEL, id, void (^)(id, id)))objc_msgSend)(settings, folder_in, root, ^(id folder, id refused) {
				fprintf(stderr, "poplar-why: On My iPhone %s: %.400s\n",
				    folder != nil ? "has a Downloads folder" : "takes the file itself, Downloads can't be made", why(refused));
				done(folder != nil ? folder : root, nil);
			});
		});
	});
}

static void
fetch(id self, SEL name, void (^done)(id, id))
{
	fetch_before(self, name, ^(id folder, id error) {
		if (folder != nil) {
			done(folder, error);
			return;
		}
		fprintf(stderr, "poplar-why: iOS found no folder for downloads; On My iPhone is asked\n");
		on_my_iphone(self, error, done);
	});
}

/* How the making of a folder and the move of a file end. */
static void
finish(id self, SEL name, id result, id error)
{
	fprintf(stderr, "poplar-why: %s ended: %.400s\n", object_getClassName(self), why(error));
	finish_before(self, name, result, error);
}

static id
make_error(id self, SEL name, long code, id text, id under)
{
	fprintf(stderr, "poplar-why: no downloads folder, error %ld: %.200s; under it %.400s\n", code, words(text), why(under));
	return error_before(self, name, code, text, under);
}

/* Puts `ours` in a method's place, and what was there into *was first: it may be called at once. */
static void
replace(const char *in, const char *what, void *was, IMP ours)
{
	Method method = class_getInstanceMethod(objc_getClass(in), sel_registerName(what));

	if (method == NULL) {
		fprintf(stderr, "poplar-why: -[%s %s] NOT FOUND\n", in, what);
		return;
	}
	*(IMP *)was = method_getImplementation(method);
	method_setImplementation(method, ours);
}

void
poplar_downloads_fixes(void)
{
	preprocessor (*set)(preprocessor) = (preprocessor (*)(preprocessor))dlsym(RTLD_DEFAULT, "objc_setExceptionPreprocessor");

	if (set != NULL) {
		preprocessor_before = set(raising);
	}
	replace("FPMoveOperation", "_presendNotifications", &presend_before, (IMP)presend);
	replace("DLDocumentDownloads", "createMoveOperation:destinationItem:completionHandler:", &move_before, (IMP)move);
	replace("DOCDownloadSettings", "fetchDefaultDownloadsLocationItem:", &fetch_before, (IMP)fetch);
	replace("DOCDownloadSettings", "_createErrorForCode:localizedDescription:underlyingError:", &error_before, (IMP)make_error);
	replace("FPActionOperation", "finishWithResult:error:", &finish_before, (IMP)finish);
	fprintf(stderr, "poplar-why: [10C.43] downloads are watched\n");
}
