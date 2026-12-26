/*
 * poplar-jb: puts the package manager on the volume (tweak stage 3).
 *
 *   poplar-jb                  what backboardd starts once per boot, as root (poplar_inject.c): installs PACK as
 *                              /var/jb if there is none, then what the packages want done at a start
 *   poplar-jb unpack PACK DIR  only unpacks, into a directory that is made for it
 *
 * tools/mk-jb.py makes the pack, and says what is in it. It is unpacked beside its place, its sum is compared,
 * and only then is it given its name; a /var/jb that is there already is never touched. What it says goes to
 * stderr, from which the kernel takes lines that begin "poplar-tweaks:" into its log (bsd/dev/mem.c).
 */
#include <CommonCrypto/CommonDigest.h>
#include <compression.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <removefile.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <unistd.h>

#define PACK            "/poplar/jb.pack"
#define PLACE           "/private/var/jb"
#define UNFINISHED      "/private/var/jb.unfinished"
#define SETTLED         PLACE "/.poplar_settled2"       /* (the first time no script could run) */
#define KNOWN           PLACE "/.installed_dopamine"
#define LOCK            "/private/var/tmp/.poplar_jb.%s"
#define MAGIC           "POPLARJB"
#define HEADER          (8 + 8 + CC_SHA256_DIGEST_LENGTH)
#define CHUNK           (256u * 1024u)
#define SPARE_BYTES     (200ull << 20)          /* to be free beyond what is unpacked */
#define REGISTER_TRIES  24                      /* five seconds apart */

struct record {
	uint32_t mode, uid, gid, path_length, link_length;
	uint64_t size;
} __attribute__((packed));

struct reader {
	int file;
	compression_stream stream;
	bool started, ended;
	uint8_t *in, *out;
	size_t have, used;
	uint64_t total;
	CC_SHA256_CTX sum;
};

static void say(const char *format, ...) __attribute__((format(printf, 1, 2)));

static void
say(const char *format, ...)
{
	char line[240] = "poplar-tweaks: jb: ";
	size_t used = strlen(line);
	va_list ap;

	va_start(ap, format);
	(void)vsnprintf(line + used, sizeof(line) - used, format, ap);
	va_end(ap);
	(void)write(STDERR_FILENO, line, strlen(line));
}

/* Decompresses the next piece. False: there is none, or the file is damaged. */
static bool
more(struct reader *r)
{
	r->have = r->used = 0;
	r->stream.dst_ptr = r->out;
	r->stream.dst_size = CHUNK;
	while (!r->ended && r->stream.dst_size == CHUNK) {
		int flags = 0;

		if (r->stream.src_size == 0) {
			ssize_t got = read(r->file, r->in, CHUNK);

			if (got < 0) {
				return false;
			}
			flags = got == 0 ? COMPRESSION_STREAM_FINALIZE : 0;
			r->stream.src_ptr = r->in;
			r->stream.src_size = (size_t)got;
		}
		compression_status status = compression_stream_process(&r->stream, flags);

		if (status == COMPRESSION_STATUS_ERROR || (flags != 0 && status != COMPRESSION_STATUS_END &&
		    r->stream.dst_size == CHUNK)) {
			return false;
		}
		r->ended = status == COMPRESSION_STATUS_END;
	}
	r->have = CHUNK - r->stream.dst_size;
	r->total += r->have;
	CC_SHA256_Update(&r->sum, r->out, (CC_LONG)r->have);
	return r->have != 0;
}

static bool
take(struct reader *r, void *to, size_t length)
{
	for (uint8_t *at = to; length != 0;) {
		if (r->used == r->have && !more(r)) {
			return false;
		}
		size_t now = r->have - r->used < length ? r->have - r->used : length;

		memcpy(at, r->out + r->used, now);
		r->used += now;
		at += now;
		length -= now;
	}
	return true;
}

static bool
path_good(const char *path, size_t length)
{
	if (length == 0 || path[0] == '/' || strlen(path) != length) {
		return false;
	}
	for (const char *part = path; part != NULL; part = strchr(part, '/')) {
		part += *part == '/';
		if (strncmp(part, "..", 2) == 0 && (part[2] == '/' || part[2] == '\0')) {
			return false;
		}
	}
	return true;
}

static bool
take_file(struct reader *r, int directory, const char *path, const struct record *entry)
{
	int file = openat(directory, path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
	uint64_t left = entry->size;
	bool good = file >= 0;

	while (good && left != 0) {
		if (r->used == r->have && !more(r)) {
			errno = EFTYPE;
			good = false;
			break;
		}
		size_t now = r->have - r->used < left ? r->have - r->used : (size_t)left;
		ssize_t wrote = write(file, r->out + r->used, now);

		if (wrote <= 0) {
			good = false;
			break;
		}
		r->used += (size_t)wrote;
		left -= (uint64_t)wrote;
	}
	/* (the owner first: a change of owner takes the set-user-ID bit away) */
	good = good && (geteuid() != 0 || fchown(file, entry->uid, entry->gid) == 0) &&
	    fchmod(file, (mode_t)(entry->mode & 07777)) == 0;
	if (file >= 0) {
		int error = errno;

		good = close(file) == 0 && good;
		errno = error;
	}
	return good;
}

static bool
take_entries(struct reader *r, int directory, unsigned *count)
{
	for (struct record entry; take(r, &entry, sizeof(entry)); (*count)++) {
		char path[PATH_MAX] = "", link[PATH_MAX] = "";
		bool good;

		if (entry.mode == 0) {
			return true;
		}
		if (entry.path_length >= sizeof(path) || entry.link_length >= sizeof(link) ||
		    !take(r, path, entry.path_length) || !take(r, link, entry.link_length) ||
		    !path_good(path, entry.path_length)) {
			say("entry %u is damaged\n", *count);
			return false;
		}
		if (S_ISDIR(entry.mode)) {
			good = mkdirat(directory, path, 0755) == 0 &&
			    (geteuid() != 0 || fchownat(directory, path, entry.uid, entry.gid, AT_SYMLINK_NOFOLLOW) == 0) &&
			    fchmodat(directory, path, (mode_t)(entry.mode & 07777), 0) == 0;
		} else if (S_ISLNK(entry.mode)) {
			good = symlinkat(link, directory, path) == 0 &&
			    (geteuid() != 0 || fchownat(directory, path, entry.uid, entry.gid, AT_SYMLINK_NOFOLLOW) == 0);
		} else {
			good = S_ISREG(entry.mode) && take_file(r, directory, path, &entry);
		}
		if (!good) {
			say("%s: %s\n", path, strerror(errno));
			return false;
		}
	}
	say("the pack ends early, after %u entries\n", *count);
	return false;
}

static bool
unpack(const char *pack, const char *place)
{
	uint8_t header[HEADER], sum[CC_SHA256_DIGEST_LENGTH];
	struct reader r = { .file = open(pack, O_RDONLY | O_CLOEXEC) };
	struct statfs volume;
	unsigned count = 0;
	uint64_t length;
	int directory = -1;
	bool good = false;

	r.in = malloc(CHUNK);
	r.out = malloc(CHUNK);
	if (r.file < 0 || r.in == NULL || r.out == NULL || read(r.file, header, HEADER) != HEADER ||
	    memcmp(header, MAGIC, 8) != 0) {
		say("%s cannot be read, or is no pack\n", pack);
		goto out;
	}
	memcpy(&length, header + 8, sizeof(length));
	if (mkdir(place, 0755) != 0 || (directory = open(place, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0 ||
	    fstatfs(directory, &volume) != 0) {
		say("%s: %s\n", place, strerror(errno));
		goto out;
	}
	if ((uint64_t)volume.f_bavail * volume.f_bsize < length + SPARE_BYTES) {
		say("not enough room: %llu MB are free\n", (uint64_t)volume.f_bavail * volume.f_bsize >> 20);
		goto out;
	}
	r.started = compression_stream_init(&r.stream, COMPRESSION_STREAM_DECODE, COMPRESSION_LZMA) == COMPRESSION_STATUS_OK;
	if (!r.started) {
		say("no decompressor\n");
		goto out;
	}
	r.stream.src_size = 0;
	CC_SHA256_Init(&r.sum);
	good = take_entries(&r, directory, &count);
	if (good) {
		while (more(&r)) {
		}
		CC_SHA256_Final(sum, &r.sum);
		good = r.ended && r.total == length && memcmp(sum, header + 16, sizeof(sum)) == 0;
		say("%u entries, %llu of %llu bytes, the sum is %s\n", count, r.total, length, good ? "right" : "WRONG");
	}
out:
	if (r.started) {
		compression_stream_destroy(&r.stream);
	}
	if (directory >= 0) {
		close(directory);
	}
	if (r.file >= 0) {
		close(r.file);
	}
	free(r.in);
	free(r.out);
	return good;
}

static bool
install(void)
{
	struct stat there;
	bool good;

	if (lstat(PLACE, &there) == 0) {
		return true;
	}
	if (errno != ENOENT || access(PACK, R_OK) != 0) {
		say("nothing installed, and no pack\n");
		return false;
	}
	/* (one that was broken off, by this program: nobody else uses the name) */
	if (removefile(UNFINISHED, NULL, REMOVEFILE_RECURSIVE) != 0 && errno != ENOENT) {
		say("%s: %s\n", UNFINISHED, strerror(errno));
		return false;
	}
	say("installing\n");
	good = unpack(PACK, UNFINISHED);
	if (good) {
		sync();
		good = renamex_np(UNFINISHED, PLACE, RENAME_EXCL) == 0;
		if (!good) {
			say("%s: %s\n", PLACE, strerror(errno));
		}
	}
	if (!good) {
		(void)removefile(UNFINISHED, NULL, REMOVEFILE_RECURSIVE);
	}
	say("%s\n", good ? "INSTALLED as /var/jb" : "NOT installed");
	return good;
}

/* Runs a program to its end; its last words go to the log if it failed. True: it ended well. */
static bool
run(const char *const arguments[])
{
	static const char *const environment[] = {
		"PATH=/var/jb/usr/local/sbin:/var/jb/usr/local/bin:/var/jb/usr/sbin:/var/jb/usr/bin:/var/jb/sbin:/var/jb/bin:"
		"/usr/sbin:/usr/bin:/sbin:/bin", "HOME=/var/root", "USER=root", "LANG=en_US.UTF-8", NULL
	};
	char said[160] = "", piece[160];
	posix_spawn_file_actions_t files;
	int ends[2], status = -1, error;
	ssize_t got;
	pid_t child;

	if (pipe(ends) != 0) {
		return false;
	}
	posix_spawn_file_actions_init(&files);
	posix_spawn_file_actions_addopen(&files, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
	posix_spawn_file_actions_adddup2(&files, ends[1], STDOUT_FILENO);
	posix_spawn_file_actions_adddup2(&files, ends[1], STDERR_FILENO);
	posix_spawn_file_actions_addclose(&files, ends[0]);
	posix_spawn_file_actions_addclose(&files, ends[1]);
	error = posix_spawn(&child, arguments[0], &files, NULL, (char *const *)(uintptr_t)arguments,
	    (char *const *)(uintptr_t)environment);
	posix_spawn_file_actions_destroy(&files);
	close(ends[1]);
	if (error == 0) {
		while ((got = read(ends[0], piece, sizeof(piece) - 1)) > 0) {
			memcpy(said, piece, (size_t)got);
			said[got] = '\0';
		}
		while (waitpid(child, &status, 0) < 0 && errno == EINTR) {
		}
	}
	close(ends[0]);
	/* (uicache says "Error" and ends as if all were well) */
	bool good = error == 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0 && strstr(said, "rror") == NULL;
	if (!good) {
		for (char *c = said; *c != '\0'; c++) {
			*c = *c == '\n' || *c == '\r' ? ' ' : *c;
		}
		say("%s: %s, status %#x: %s\n", arguments[0], error != 0 ? strerror(error) : "ran", (unsigned)status, said);
	}
	return good;
}

/* What the bootstrap's own script does, less the terminal's password. */
static void
settle(void)
{
	static const char *const scripts[] = { "debianutils", "apt", "dash", "zsh", "bash", "vi" };
	int file;

	(void)run((const char *const[]){ "/var/jb/usr/sbin/pwd_mkdb", "-p", "/var/jb/etc/master.passwd", NULL });
	for (size_t i = 0; i < sizeof(scripts) / sizeof(scripts[0]); i++) {
		char script[128];

		snprintf(script, sizeof(script), "/var/jb/Library/dpkg/info/%s.postinst", scripts[i]);
		if (access(script, X_OK) == 0) {
			(void)run((const char *const[]){ script, "configure", "99999", NULL });
		}
	}
	file = open(SETTLED, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
	if (file >= 0) {
		close(file);
	}
}

/*
 * Sileo tells by files like this one that /var/jb is Procursus. Without one it looks for mkdir, mv and rm in /bin,
 * where iOS has none, and no source is ever loaded.
 */
static void
make_known(void)
{
	int file = open(KNOWN, O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0644);

	say("%s: %s\n", KNOWN, file >= 0 ? "there" : strerror(errno));
	if (file >= 0) {
		close(file);
	}
}

/* Tells LaunchServices of the applications in /var/jb; right after a start it may not listen yet. */
static void
register_applications(void)
{
	DIR *directory = opendir("/var/jb/Applications");
	struct dirent *entry;

	while (directory != NULL && (entry = readdir(directory)) != NULL) {
		size_t length = strlen(entry->d_name);
		char path[PATH_MAX];
		int tries = 1;

		if (length <= 4 || strcmp(entry->d_name + length - 4, ".app") != 0) {
			continue;
		}
		snprintf(path, sizeof(path), "/var/jb/Applications/%s", entry->d_name);
		while (!run((const char *const[]){ "/var/jb/usr/bin/uicache", "-p", path, NULL }) && tries < REGISTER_TRIES) {
			tries++;
			sleep(5);
		}
		say("%s: registered or given up after %d tries of %d\n", entry->d_name, tries, REGISTER_TRIES);
	}
	if (directory != NULL) {
		closedir(directory);
	}
}

/* Once per boot, also when backboardd starts again. */
static bool
first_this_boot(void)
{
	char boot[64] = "", path[128];
	size_t size = sizeof(boot) - 1;
	int file;

	if (sysctlbyname("kern.bootsessionuuid", boot, &size, NULL, 0) != 0 || strchr(boot, '/') != NULL) {
		return false;
	}
	snprintf(path, sizeof(path), LOCK, boot);
	file = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	if (file < 0) {
		return false;
	}
	close(file);
	return true;
}

int
main(int argc, char *argv[])
{
	if (argc == 4 && strcmp(argv[1], "unpack") == 0) {
		return unpack(argv[2], argv[3]) ? 0 : 1;
	}
	/* backboardd, which starts this, is user 501; the kernel makes this program root (xnu/patches/0140) */
	if (argc != 1 || geteuid() != 0 || setgid(0) != 0 || setuid(0) != 0 || getuid() != 0 || getgid() != 0) {
		say("to be started without arguments, as root: user %d, %d, group %d\n", (int)getuid(), (int)geteuid(), (int)getgid());
		return 2;
	}
	say("started\n");
	if (!first_this_boot()) {
		return 0;
	}
	(void)nice(10);
	if (!install()) {
		return 1;
	}
	make_known();
	/* writes the package "firmware", which others depend on, into the database */
	(void)run((const char *const[]){ "/var/jb/usr/libexec/firmware", NULL });
	if (access(SETTLED, F_OK) != 0) {
		settle();
	}
	register_applications();
	say("ready\n");
	return 0;
}
