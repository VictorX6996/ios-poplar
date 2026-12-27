/*
 * Why YouTube stops (Stage 10C.47). A video there plays for a while and then ends with "Something went wrong"; nothing
 * crashes, so nothing says why. In that program every error that is made is said: its domain and number, those of the
 * error under it, and the HTTP answers from 400 on, with the kind of server they came from. When a label is given such a
 * message, what came last before it is said again with how long before that was.
 *
 * No text of an error, no address and nothing of who is signed in is written down: a domain is a name out of the
 * program's own code, and what in it is not a plain letter is left out.
 *
 * Lines begin "poplar-why:", which the kernel takes from /dev/null into its log (bsd/dev/mem.c).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "app_errors.h"

#define KINDS_MOST      96
#define LAST            12
#define LINES_MOST      600

struct failure {
	char domain[48], under[48];
	long code, under_code;
};
static struct { struct failure what; unsigned count; } kinds[KINDS_MOST];
static struct { struct failure what; uint64_t at; } last[LAST];
static unsigned kind_count, last_count, lines, messages;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static id (*init_before)(id, SEL, id, long, id);
static long (*status_before)(id, SEL);
static void (*text_before)(id, SEL, id);
static void (*attributed_before)(id, SEL, id);

static uint64_t
now_ms(void)
{
	return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000;
}

/* (the lock is held) */
static void
line(const char *text)
{
	if (lines < LINES_MOST) {
		lines++;
		(void)write(STDERR_FILENO, text, strlen(text));
	}
}

static bool
is_string(const void *what)
{
	return what != NULL && CFGetTypeID(what) == CFStringGetTypeID();
}

/* A name in plain letters. */
static void
plain_name(const void *name, char text[48])
{
	char whole[256];
	size_t used = 0;

	strcpy(text, "?");
	if (!is_string(name) || !CFStringGetCString(name, whole, sizeof(whole), kCFStringEncodingUTF8)) {
		return;
	}
	for (const char *c = whole; *c != '\0' && used < 47; c++) {
		if ((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || *c == '.' || *c == '_' || *c == '-') {
			text[used++] = *c;
		}
	}
	text[used] = '\0';
}

static void
describe(const struct failure *f, char *text, size_t size)
{
	if (f->under[0] != '\0') {
		snprintf(text, size, "%s %ld (under it %s %ld)", f->domain, f->code, f->under, f->under_code);
	} else {
		snprintf(text, size, "%s %ld", f->domain, f->code);
	}
}

static void
failed(const struct failure *f)
{
	char what[160], text[240];
	unsigned count = 0;
	uint64_t at = now_ms();

	pthread_mutex_lock(&lock);
	last[last_count % LAST].what = *f;
	last[last_count++ % LAST].at = at;
	for (unsigned i = 0; i < kind_count && count == 0; i++) {
		if (memcmp(&kinds[i].what, f, sizeof(*f)) == 0) {
			count = ++kinds[i].count;
		}
	}
	if (count == 0 && kind_count < KINDS_MOST) {
		kinds[kind_count].what = *f;
		count = kinds[kind_count++].count = 1;
	}
	if (count != 0 && (count <= 3 || (count & (count - 1)) == 0)) {
		describe(f, what, sizeof(what));
		snprintf(text, sizeof(text), "poplar-why: YouTube error %s, time %u, at %llu ms\n", what, count, (unsigned long long)at);
		line(text);
	}
	pthread_mutex_unlock(&lock);
}

static id
error_init(id self, SEL name, id domain, long code, id info)
{
	struct failure f;
	const void *under = NULL;

	memset(&f, 0, sizeof(f));               /* (compared as bytes) */
	f.code = code;
	plain_name(domain, f.domain);
	if (info != NULL && CFGetTypeID(info) == CFDictionaryGetTypeID() &&
	    (under = CFDictionaryGetValue((CFDictionaryRef)info, CFSTR("NSUnderlyingError"))) != NULL &&
	    CFGetTypeID(under) == CFErrorGetTypeID()) {
		plain_name(CFErrorGetDomain((CFErrorRef)under), f.under);
		f.under_code = CFErrorGetCode((CFErrorRef)under);
	}
	failed(&f);
	return init_before(self, name, domain, code, info);
}

/* Asked by whoever reads an answer; an answer asked twice counts twice. */
static long
status(id self, SEL name)
{
	static __thread bool inside;
	long code = status_before(self, name);

	if (code >= 400 && !inside) {
		SEL url = sel_registerName("URL");
		struct failure f;
		CFStringRef host = NULL;

		inside = true;
		memset(&f, 0, sizeof(f));
		f.code = code;
		strcpy(f.domain, "HTTP-other");
		if (class_respondsToSelector(object_getClass(self), url)) {
			const void *address = ((id (*)(id, SEL))objc_msgSend)(self, url);

			host = address != NULL && CFGetTypeID(address) == CFURLGetTypeID() ? CFURLCopyHostName((CFURLRef)address) : NULL;
		}
		if (host != NULL) {
			if (CFStringHasSuffix(host, CFSTR("googlevideo.com"))) {
				strcpy(f.domain, "HTTP-video-server");
			} else if (CFStringHasSuffix(host, CFSTR("googleapis.com")) || CFStringHasSuffix(host, CFSTR("youtube.com"))) {
				strcpy(f.domain, "HTTP-youtube-server");
			}
			CFRelease(host);
		}
		failed(&f);
		inside = false;
	}
	return code;
}

/* A text for a label: is it the message? */
static void
shown(const void *string)
{
	static const char *const signs[] = { "went wrong", "rror occurred", "layback error", "ry again", "l\xe1\xbb\x97i" };
	char whole[512], what[160], text[260];
	bool found = false;
	uint64_t at;

	if (!is_string(string) || CFStringGetLength(string) > 160 ||
	    !CFStringGetCString(string, whole, sizeof(whole), kCFStringEncodingUTF8)) {
		return;
	}
	for (size_t i = 0; i < sizeof(signs) / sizeof(signs[0]) && !found; i++) {
		found = strstr(whole, signs[i]) != NULL;
	}
	if (!found) {
		return;
	}
	at = now_ms();
	pthread_mutex_lock(&lock);
	if (messages++ < 12) {
		unsigned count = last_count < LAST ? last_count : LAST;

		snprintf(text, sizeof(text), "poplar-why: YouTube SHOWS A MESSAGE that something failed, at %llu ms; the last %u errors:\n",
		    (unsigned long long)at, count);
		line(text);
		for (unsigned i = last_count - count; i != last_count; i++) {
			describe(&last[i % LAST].what, what, sizeof(what));
			snprintf(text, sizeof(text), "poplar-why:   %llu ms before: %s\n", (unsigned long long)(at - last[i % LAST].at), what);
			line(text);
		}
	}
	pthread_mutex_unlock(&lock);
}

static void
set_text(id self, SEL name, id text)
{
	shown(text);
	text_before(self, name, text);
}

static void
set_attributed(id self, SEL name, id text)
{
	SEL string = sel_registerName("string");

	if (text != NULL && class_respondsToSelector(object_getClass(text), string)) {
		shown(((id (*)(id, SEL))objc_msgSend)(text, string));
	}
	attributed_before(self, name, text);
}

static bool
replace(const char *class, const char *selector, void *before, IMP with)
{
	Class of = objc_getClass(class);
	Method method = of != Nil ? class_getInstanceMethod(of, sel_registerName(selector)) : NULL;

	if (method == NULL) {
		return false;
	}
	*(IMP *)before = method_getImplementation(method);
	/* (its own method, or one it has from above, which stays as it is for the others) */
	if (!class_addMethod(of, sel_registerName(selector), with, method_getTypeEncoding(method))) {
		method_setImplementation(method, with);
	}
	return true;
}

static void
labels(void *context)
{
	bool text = replace("UILabel", "setText:", &text_before, (IMP)set_text);
	bool attributed = replace("UILabel", "setAttributedText:", &attributed_before, (IMP)set_attributed);

	(void)context;
	pthread_mutex_lock(&lock);
	line(text && attributed ? "poplar-why: YouTube's labels are watched for its message\n" :
	    "poplar-why: YouTube's labels can't be watched\n");
	pthread_mutex_unlock(&lock);
}

void
app_errors_start(void)
{
	bool errors = replace("NSError", "initWithDomain:code:userInfo:", &init_before, (IMP)error_init);
	bool answers = replace("NSHTTPURLResponse", "statusCode", &status_before, (IMP)status);
	char text[120];

	snprintf(text, sizeof(text), "poplar-why: YouTube's errors are %s, its servers' answers are %s\n", errors ? "said" : "NOT said",
	    answers ? "said" : "NOT said");
	pthread_mutex_lock(&lock);
	line(text);
	pthread_mutex_unlock(&lock);
	dispatch_async_f(dispatch_get_main_queue(), NULL, labels);
}
